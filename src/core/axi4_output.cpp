#include "axi4_output.hpp"
#include "ahb_outlet.hpp"
#include "axi4_outlet.hpp"
#include "backends/clock_period_json.hpp"
#include "backends/optional_outputs.hpp"
#include "backends/output_license.hpp"
#include "backends/verify_manifest.hpp"
#include "capability.hpp"
#include "cone_walk.hpp"
#include "diagnostic.hpp"
#include "network_plan_profiles.hpp"
#include "read_refinement.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <iterator>
#include <nlohmann/json.hpp>
#include <ranges>
#include <span>

namespace nocloom::detail {
namespace {
using Json = nlohmann::json;
const char *path_label(PathMode mode) {
  return mode == PathMode::Shared ? "shared" : mode == PathMode::Separate ? "separate" : "mixed";
}
Json flow_indices(const std::map<std::string, unsigned> &first,
                  const std::map<std::string, unsigned> &counts) {
  Json out = Json::object();
  for (const auto &[name, start] : first) {
    auto row = Json::array();
    for (unsigned f = 0; f < counts.at(name); ++f)
      row.push_back(start + f);
    out[name] = std::move(row);
  }
  return out;
}
Json route_fields(const TargetIdNumbering &ids) {
  auto out = Json::array();
  for (const auto &field : ids.fields())
    if (field.bits)
      out.push_back({{"name", field.name}, {"lsb", field.lsb}, {"width", field.bits}});
  return out;
}
// A target's AxID port that holds its fields: their places from the lowest bit, and the
// route class behind every index.
Json target_id_port(const NetworkPlan &p, const TargetIdLayout &layout, unsigned width) {
  auto fields = Json::array();
  unsigned at = 0;
  for (const auto &[name, bits] :
       {std::pair{"flow", layout.flow_bits}, std::pair{"source_index", layout.index_bits},
        std::pair{"axid", layout.id_bits}}) {
    if (bits)
      fields.push_back({{"name", name}, {"lsb", at}, {"width", bits}});
    at += bits;
  }
  auto sources = Json::array();
  std::ranges::transform(layout.flows, std::back_inserter(sources), [&](const auto &flow) {
    return Json{{"source", p.sources[flow.source].name}, {"source_path", flow.flow}};
  });
  return {{"width", width}, {"fields", std::move(fields)}, {"sources", std::move(sources)}};
}
// The records with a value, as a JSON object by name.
template <class Records, class Value> Json by_name(const Records &records, const Value &value) {
  auto out = Json::object();
  for (const auto &r : records)
    if (const auto v = value(r))
      out[r.name] = *v;
  return out;
}
// The names of the records that keep, in name order.
template <class Records, class Keep>
std::vector<std::string> names_if(const Records &records, Keep keep) {
  std::vector<std::string> out;
  for (const auto &r : records)
    if (std::invoke(keep, r))
      out.push_back(r.name);
  return out;
}
template <class Records, class Field> Json field_by_name(const Records &records, Field field) {
  return by_name(records, [&](const auto &r) { return std::optional{std::invoke(field, r)}; });
}
template <class Records, class Keep> bool any(const Records &records, Keep keep) {
  return std::ranges::any_of(records, keep);
}
bool has_exclusive(const TargetPlan &t) { return t.exclusive.mode != ExclusiveAccess::None; }
std::string value_ref(ValueId id) { return "value/" + std::to_string(id.index); }
Json value_refs(std::span<const ValueId> values) {
  const auto refs = values | std::views::transform(value_ref);
  return Json(std::vector<std::string>(refs.begin(), refs.end()));
}
constexpr const char *serial_pieces =
    "tag_packet_contexts_single_piece_overlap_multi_piece_or_local_error_drains_prior_responses_"
    "and_excludes_later_packets_four_serial_pieces_in_flight";
constexpr const char *fixed_reject = "SLVERR_every_beat_no_target_access";
constexpr const char *lane_read =
    "word_aligned_AxSIZE_lane_mask_no_coalescing_error_data_zero_continue";
constexpr const char *direction_capacity =
    "independent_direction_burst_owners_shared_bus_completion_grant";
// The address contract of targets with sub-page windows or non-32-bit addresses.
Json address_contract() {
  return {{"decode", "local_address_plus_global_byte_address_minus_mapping_base"},
          {"window", "page_aligned_whole_pages_or_size_aligned_power_of_two_subpage"},
          {"subpage_remainder", "each_beat_DECERR_no_target_access_read_data_zero"},
          {"routing", "subpage_packet_boundaries_follow_reachable_mapping_edges"}};
}
template <class Bits> Json attribute_bits(const Bits &bits) {
  static const char *const text[] = {"0",      "1",          "bufferable", "modifiable", "allocate",
                                     "lookup", "privileged", "nonsecure",  "instruction"};
  Json out = Json::array();
  std::ranges::transform(bits, std::back_inserter(out), [](const auto &bit) {
    return (bit.invert ? "~" : "") + std::string(text[static_cast<int>(bit.source)]);
  });
  return out;
}
// Optional port and clock settings of a domain record.
void domain_gating(Json &record, const DomainPlan &domain) {
  if (!domain.test_port.empty())
    record["test_port"] = domain.test_port;
  if (!domain.gated)
    record["gated"] = false;
  if (domain.release_stages == 0)
    record["reset_synchronizer"] = false;
  if (domain.type == DomainEdges::Divided)
    record["ratio"] = domain.ratio;
  if (!domain.enable_port.empty())
    record["enable_port"] = domain.enable_port;
  if (!domain.ungate_port.empty())
    record["ungate_port"] = domain.ungate_port;
  if (!domain.clock_root.empty())
    record["clock_root"] = domain.clock_root;
  if (!domain.edge_parent.empty())
    record["edge_parent"] = domain.edge_parent;
  if (!domain.parity_error_port.empty())
    record["parity_error_port"] = domain.parity_error_port;
}
// Every DECERR text of a contract reads SLVERR.
void decerr_as_slverr(Json &node) {
  if (node.is_object() || node.is_array()) {
    for (auto &child : node)
      decerr_as_slverr(child);
  } else if (node.is_string()) {
    auto text = node.get<std::string>();
    for (auto at = text.find("DECERR"); at != std::string::npos; at = text.find("DECERR", at))
      text.replace(at, 6, "SLVERR");
    node = text;
  }
}
// Whether the map names a value the RTL does not contain (see canonicalize).
bool dangling(const Json &node, std::size_t emitted) {
  if (node.is_structured())
    return std::any_of(node.begin(), node.end(),
                       [&](const Json &child) { return dangling(child, emitted); });
  if (!node.is_string())
    return false;
  const auto &text = node.get_ref<const std::string &>();
  for (const std::string_view prefix : {"value/", "nl_internal_v"})
    if (text.starts_with(prefix) && text.size() > prefix.size() &&
        text.find_first_not_of("0123456789", prefix.size()) == std::string::npos)
      return std::stoull(text.substr(prefix.size())) >= emitted;
  return false;
}
// The arbitration contract: the default, the effective table when the default
// goes by candidate count, and every arbitrated physical output with its
// candidates in hardware index order, its policy and its service premise.
Json arbitration_output(const NetworkPlan &p, const std::string &key, const ArbiterPlan &a) {
  const auto n = static_cast<unsigned>(a.candidates.size());
  const auto service = treadle::service(a.spec.policy, n);
  const auto label = [&](const std::string &key) { return p.label(key); };
  Json candidates = Json::array();
  std::ranges::transform(a.candidates, std::back_inserter(candidates), label);
  Json entry = {{"graph", a.response ? "response" : "request"},
                {"node", label("node/" + a.node).substr(5)},
                {"output", label(a.output)},
                {"candidates", candidates},
                {"policy", treadle::policy_name(a.spec.policy)},
                {"set_by", a.overridden ? "output" : "default"}};
  // Separate read and write paths: the graph of the output carries one direction.
  if (p.exchange.separate())
    entry["carries"] = key.starts_with("r") ? "reads" : "writes";
  if (p.exchange.mixed) {
    const bool split = (a.response ? p.exchange.response : p.exchange.request)
                           .graph.separate_nodes.contains(a.node);
    entry["carries"] = !split ? "both" : key.ends_with("/read") ? "reads" : "writes";
  }
  if (a.spec.policy == treadle::Policy::FixedPriority) {
    Json order = Json::array();
    for (unsigned r = 0; r < n; ++r)
      for (unsigned i = 0; i < n; ++i)
        if (a.spec.rank[i] == r)
          order.push_back(label(a.candidates[i]));
    entry["priority"] = order;
  }
  entry["service"] =
      p.levels() ? "highest_level_candidates_only_lower_levels_may_starve_"
                   "same_level_uses_the_selected_policy"
      : service.structural
          ? "bounded_wait_at_most_" + std::to_string(service.bound) + "_releases"
          : std::string("lower_priority_served_when_higher_priority_candidates_yield");
  return entry;
}
Json arbitration_contract(const NetworkPlan &p, const Json &qos_ports) {
  Json contract = {{"granularity", "release_on_request_last_or_response_last_or_cut_transfer"},
                   {"channels", p.exchange.separate()
                                    ? "read_and_write_packets_take_separate_graphs_and_arbiters"
                                    : "read_and_write_packets_share_each_output_arbiter"}};
  contract["default"] = treadle::policy_name(p.arbitration.choose(0));
  if (p.exchange.mixed)
    contract["channels"] = "each_separate_switch_output_has_one_arbiter_per_direction";
  Json outputs = Json::array();
  bool environment = false;
  for (const auto &[key, a] : p.arbiters) {
    const auto n = static_cast<unsigned>(a.candidates.size());
    environment = environment || !treadle::service(a.spec.policy, n).structural;
    outputs.push_back(arbitration_output(p, key, a));
  }
  environment = environment || (p.levels() && !p.arbiters.empty());
  contract["outputs"] = std::move(outputs);
  contract["service"] = environment ? "fixed_priority_outputs_assume_higher_priority_candidates_"
                                      "eventually_yield"
                                    : "every_output_bounded_wait";
  const auto shaped = [](const SourcePlan &s) { return s.qos.holds(); };
  if (!p.levels() && qos_ports.empty() && std::ranges::none_of(p.sources, shaped))
    return contract;
  if (p.levels())
    contract["service"] = "lower_levels_require_higher_levels_to_yield_no_global_wait_bound";
  contract["qos"] = {{"selection", "highest_valid_inherited_level_before_unheld_choice"},
                     {"holding", "release_on_request_last_or_response_last_or_cut_transfer"},
                     {"fifo", "arrival_order_records_unfiltered_requests"},
                     {"physical_AxQOS", qos_ports}};
  if (p.inherited_level_bits())
    contract["qos"]["inherited_level"] = {
        {"source", "packet_head_level_and_marker_levels"},
        {"switch_output", "or_of_its_input_inherited_levels_while_valid"},
        {"pipe", "held_head_level_and_upstream_inherited_level_held_back"},
        {"width_adapter",
         "serializer_passes_input_inherited_level_deserializer_adds_output_head_level"},
        {"response_level", "context_level_when_first_offered_kept_until_taken"},
        {"target_response", "levels_of_contexts_in_use_and_requests_held_back_a_cycle_later"}};
  if (p.inherited_level_bits() && !p.cuts.empty()) {
    const auto async = [](const ClockCut &cut) {
      return std::holds_alternative<AsyncClockCut>(cut.options);
    };
    auto &level = contract["qos"]["inherited_level"];
    if (std::ranges::any_of(p.cuts, async))
      level[std::ranges::all_of(p.cuts, async) ? "crossing" : "async_crossing"] =
          "synchronized_inherited_level_and_head_levels_of_written_slots";
    if (!std::ranges::all_of(p.cuts, async))
      level["related_crossing"] =
          "related_and_edge_aligned_fragments_carry_input_inherited_level_or_valid_head_level";
  }
  if (p.mapped())
    contract["qos"]["mapped_levels"] = "request_packet_level_field";
  for (const auto &s : p.sources) {
    if (s.qos == InitiatorQos{})
      continue;
    auto &source = contract["qos"]["sources"][s.name];
    source = {{"levels", {{"read", s.qos.levels.read}, {"write", s.qos.levels.write}}}};
    if (!s.qos.axqos_map.empty())
      source["axqos_map"] = s.qos.axqos_map;
    if (const auto &l = s.qos.shaper) {
      auto &shaper = source["shaper"];
      shaper = {{"burst_bytes", l->burst_bytes},
                {"effect",
                 s.qos.picks() ? "picks_the_scheduling_level" : "holds_new_transfers_over_budget"}};
      if (l->bytes_per_32768_cycles)
        shaper["bytes_per_32768_cycles"] = *l->bytes_per_32768_cycles;
      else
        shaper["bytes_per_1024_cycles"] = l->bytes_per_1024_cycles.value_or(0);
    }
    if (const auto &g = s.qos.marker)
      source["marker"] = {{"under_level", g->under_level},
                          {"over_level", g->over_level},
                          {"threshold_percent", g->threshold_percent},
                          {"packet_level", "level_when_first_offered_kept_until_taken"}};
  }
  return contract;
}
// Formal observation anchors: map key and binding suffix under the endpoint.
using Anchor = std::pair<const char *, const char *>;
constexpr Anchor source_anchors[] = {{"write_miss", "wr.missing"},
                                     {"read_miss", "rr.missing"},
                                     {"write_state", "wr.state"},
                                     {"write_desc_addr", "wr.desc.addr"},
                                     {"read_state", "rr.state"},
                                     {"read_desc_addr", "rr.desc.addr"},
                                     {"write_staged_resp", "wr.bresp"},
                                     {"read_staged_full", "rr.rsp_full"},
                                     {"read_staged_last", "rr.rsp_last"},
                                     {"read_desc_id", "rr.desc.id"},
                                     {"read_staged_result", "rr.rsp_result"},
                                     {"read_staged_error", "rr.rsp_error"},
                                     {"write_return_valid", "write.return_valid"},
                                     {"write_return_result", "write.return_result"},
                                     {"write_return_error", "write.return_error"},
                                     {"read_return_valid", "read.return_valid"},
                                     {"read_return_result", "read.return_result"},
                                     {"read_return_error", "read.return_error"},
                                     {"request_valid", "request.packet_valid"},
                                     {"request_ready", "request.packet_ready"},
                                     {"request_write", "request.packet_write"},
                                     {"request_error", "request.packet_error"},
                                     {"request_pool", "request.pool"},
                                     {"request_upgrade", "request.packet_upgrade"},
                                     {"marker_counter", "marker.counter"},
                                     {"marker_charged", "marker.charged"},
                                     {"marker_keep", "marker.keep"},
                                     {"marker_held", "marker.held"},
                                     {"marker_valid", "marker.control_valid"},
                                     {"marker_level", "marker.control_level"},
                                     {"request_level", "request.packet_level"},
                                     {"pre_merge_write_valid", "request.pre_merge_write_valid"},
                                     {"pre_merge_write_error", "request.pre_merge_write_error"},
                                     {"pre_merge_read_valid", "request.pre_merge_read_valid"}};
constexpr Anchor target_anchors[] = {{"write_busy", "w.busy"},
                                     {"write_miss", "w.miss"},
                                     {"write_response", "w.response"},
                                     {"write_response_full", "w.response_full"},
                                     {"read_busy", "r.busy"},
                                     {"read_miss", "r.miss"},
                                     {"read_response", "r.response"},
                                     {"read_response_full", "r.full"},
                                     {"offer_valid", "offer_valid"},
                                     {"offer_write", "offer_write"},
                                     {"offer_error", "offer_error"},
                                     {"emit_valid", "emit_valid"},
                                     {"emit_result", "emit_result"},
                                     {"emit_route", "emit_route"},
                                     {"write_packet_user", "w.packet_user"},
                                     {"write_response_user", "w.response.user"}};
// The map and bundle of one composed network in named stages. Stage order matters: later
// stages refine contract texts (attributes, target_response, fixed) of earlier ones.
class MapWriter {
public:
  MapWriter(const NetworkPlan &network, const ExchangeHardware &hardware)
      : p(network), h(hardware), topology(Json::parse(network.topology_record)),
        generated_cells(cell_files(h.ir, p.cells)) {}
  Result<ArtifactSet> run(Json *output_map, bool netlist, bool observe_refinement,
                          bool verify_manifest) {
    auto map = checked_map();
    if (!map)
      return Result<ArtifactSet>::failure(map.diagnostics());
    std::optional<Json> refinement;
    if (observe_refinement) {
      auto mapped = read_refinement_map(h);
      if (!mapped)
        return Result<ArtifactSet>::failure(mapped.diagnostics());
      refinement = std::move(mapped).value();
    }
    auto out = artifacts(map.value(), netlist || observe_refinement || verify_manifest, refinement,
                         verify_manifest);
    if (output_map)
      *output_map = std::move(map).value();
    return Result<ArtifactSet>::success(std::move(out));
  }
  Result<Json> checked_map() {
    if (auto status = check_cell_names(); !status)
      return Result<Json>::failure(status.diagnostics());
    for (auto stage :
         {&MapWriter::network_record, &MapWriter::endpoint_transactions, &MapWriter::target_widths,
          &MapWriter::target_attributes, &MapWriter::user_flags, &MapWriter::packets,
          &MapWriter::error_responses, &MapWriter::routing, &MapWriter::width_conversion,
          &MapWriter::ingress, &MapWriter::target_contracts, &MapWriter::target_options,
          &MapWriter::exclusive_access, &MapWriter::atomic_transactions, &MapWriter::outstanding,
          &MapWriter::target_id_record, &MapWriter::error_encoding, &MapWriter::wishbone_fields,
          &MapWriter::tilelink})
      (this->*stage)();
    if (h.plan.clocked())
      clock_record();
    auto map = map_record();
    if (h.plan.clocked()) {
      for (const auto &domain : h.plan.domains)
        map["clock_period_sources"][domain.name] =
            domain.period_declared       ? (domain.qualified ? "promised" : "declared")
            : domain.effective_period_ps ? "derived"
                                         : "unknown";
      clocked_network(map["network"]);
    }
    clock_gates(map["network"], map["definition"]);
    if (p.cells.clock_gate || p.cells.synchronizer)
      cells(map);
    if (dangling(map, h.ir.emitted.value_or(h.ir.values.size())))
      return Result<Json>::failure(
          error("NCL_INTERNAL_MAP", "output.map", "The map names logic the RTL does not contain"));
    return Result<Json>::success(std::move(map));
  }

private:
  const NetworkPlan &p;
  const ExchangeHardware &h;
  const Json topology;
  const std::vector<CellFile> generated_cells;

  // Whether targets merge narrow bursts into their words (upsize_targets).
  bool merging() const {
    return std::ranges::any_of(
        p.targets, [](const TargetPlan &t) { return t.upsize.has_value() || t.fused_merge; });
  }

  // Each module has its own file <module>.v. A bound module cannot start with nocloom_, so only
  // the network module can take the name of a cell module. Names that differ in letter case are
  // distinct modules and files.
  Status check_cell_names() const {
    const auto same = [&](const CellFile &cell) { return cell.path == h.ir.name + ".v"; };
    if (std::ranges::none_of(generated_cells, same))
      return Status::success({});
    return Status::failure(error("NCL_NAME_OUTPUT_COLLISION", "name",
                                 "A generated cell module also has the name " + h.ir.name));
  }
  const bool multi_source = any(p.sources, [](const auto &s) { return s.outstanding > 1; });
  const bool multi_target = any(p.targets, [](const auto &t) { return t.outstanding > 1; });
  const Json apb_widths = by_name(p.targets, [](const auto &t) {
    return t.apb_bits < 32 ? std::optional{t.apb_bits} : std::nullopt;
  });
  // APB initiators travel as AXI4-Lite sources, AHB, AXI3, AXI5 and ACE5-Lite initiators as AXI4
  // sources; their own protocol names them.
  const Json source_protocols = by_name(p.sources, [](const auto &s) {
    return std::optional{s.apb ? *s.apb == Protocol::Apb3   ? "apb3"
                                 : *s.apb == Protocol::Apb5 ? "apb5"
                                                            : "apb4"
                         : s.external_protocol == Protocol::Wishbone ? "wishbone"
                         : s.external_protocol == Protocol::TlUl     ? "tl_ul"
                         : s.external_protocol == Protocol::TlUh     ? "tl_uh"
                         : s.ahb5                                    ? "ahb5"
                         : s.ahb                                     ? "ahb_lite"
                         : s.axi3                                    ? "axi3"
                         : s.external_protocol == Protocol::Ace5Lite ? "ace5_lite"
                         : s.axi5                                    ? "axi5"
                         : s.protocol == Protocol::Axi4Lite          ? "axi4_lite"
                                                                     : "axi4"};
  });
  Json definition;
  Json &contract() { return definition["contract"]; }
  bool uses(Protocol protocol) const {
    return any(p.targets, [&](const auto &t) {
      return t.external_protocol != Protocol::Wishbone && t.external_protocol != Protocol::TlUl &&
             t.protocol == protocol;
    });
  }
  // Sub-page windows and non-32-bit addresses extend the dedicated profiles;
  // configurations without them state the basic contract text.
  bool extended(Protocol protocol) const {
    return any(p.targets, [&](const auto &t) {
      return t.external_protocol != Protocol::Wishbone && t.protocol == protocol &&
             (any(t.mappings,
                  [](const MappingPlan &m) {
                    return m.window.base % 4096 != 0 || m.window.size % 4096 != 0;
                  }) ||
              t.local_bits != 32 || p.address_bits != 32);
    });
  }
  // What every target AxID port carries (docs/transactions.md#target-identifiers), and the
  // endpoint-path numbers of the folded form.
  void target_id_record() {
    if (!any(p.targets, [](const auto &t) { return t.id_bits.value_or(0) != 0; }))
      return;
    const auto &ids = p.route_index.target_ids;
    const bool flow_only =
        !any(p.targets, [](const auto &t) { return t.id_bits.value_or(0) > t.flow_bits(); });
    auto ports = Json::object();
    bool folded = false, fields = false, pooled = false;
    for (unsigned ti = 0; !flow_only && ti < p.targets.size(); ++ti)
      if (const auto width = p.targets[ti].id_bits.value_or(0)) {
        const auto &target = p.targets[ti];
        if (target.id_policy == TargetIdPolicy::Pooled) {
          pooled = true;
          auto &port = ports[target.name];
          port = {{"width", width}, {"policy", "pooled"}};
          if (target.capacity_split) {
            port["read_slots"] = axi4_target_id_slots(width, target.capacity_split->reads);
            port["write_slots"] = axi4_target_id_slots(width, target.capacity_split->writes);
          } else {
            port["slots_per_direction"] = axi4_target_id_slots(width, target.outstanding);
          }
          continue;
        }
        const bool folds = folds_target_id(p, ti);
        (folds ? folded : fields) = true;
        ports[p.targets[ti].name] =
            folds ? Json{{"width", width}, {"folded", true}}
                  : target_id_port(p, p.route_index.target_id_layouts[ti], width);
        const auto owners = exclusive_id_plan(p, ti);
        if (!owners.sources.empty()) {
          contract()["exclusive_access"]["target"] =
              "AxLOCK_passed_target_ID_flow_in_low_bits_use_port_exclusive_encoding_"
              "otherwise_owner_flags_from_top_checked_owner_flags_return_OKAY_locally_"
              "if_displaced_target_EXOKAY_preserved_for_exclusive_bursts";
          auto &key = ports[target.name]["exclusive"];
          if (owners.shared) {
            key["policy"] = "checked_owner_flags";
          } else {
            key["policy"] = "source_and_id";
            key["axid_bits"] =
                std::ranges::max(owners.sources, {}, &ExclusiveIdPlan::Source::axid_bits).axid_bits;
            for (unsigned k = 0; k < owners.sources.size(); ++k) {
              const auto &source = owners.sources[k];
              const auto &name = p.sources[source.index].name;
              key["sources"][name] = k;
              // Changing owner flags lie between the AxID and the initiator index.
              for (unsigned i = 0; i < source.flags.size(); ++i) {
                key["index_lsb"] = owners.owner_bits;
                key["flags"][name][p.user_flags.at(source.flags[i])] = source.axid_bits + i;
              }
            }
          }
        }
      }
    definition["target_ids"] = {{"source_paths", flow_indices(ids.initiators, ids.source_paths)},
                                {"target_paths", flow_indices(ids.targets, ids.target_paths)}};
    auto &numbers = definition["target_ids"];
    if (!flow_only)
      numbers["ports"] = std::move(ports);
    if (folded || flow_only) {
      numbers["route_bits"] = {{"source_path", ids.initiator_bits},
                               {"target_path", ids.target_bits},
                               {"sequence", ids.sequence_bits},
                               {"direction", ids.direction_bits}};
      numbers["route_fields"] = route_fields(ids);
    }
    auto &rule = contract()["target_id"];
    if (flow_only) {
      rule = "flow_number_in_the_lowest_bits_one_route_class_AxID_and_direction_"
             "keep_one_target_ID_requests_may_share_a_target_ID_any_change_of_"
             "names_endpoints_mappings_connectivity_or_source_ID_widths_may_"
             "change_all_of_them";
      return;
    }
    if (fields)
      rule["fields"] = "flow_number_in_the_lowest_bits_then_the_index_of_the_route_class_among_"
                       "those_that_reach_the_target_then_AxID_zeros_above_normal_keys_are_"
                       "target_flow_route_class_and_AxID_equal_keys_share_a_target_ID_distinct_"
                       "keys_have_distinct_target_IDs_a_target_ID_depends_only_on_the_sources_"
                       "connected_to_its_target";
    if (folded)
      rule["folded"] = "local_target_flow_in_the_lowest_bits_then_the_XOR_of_transaction_word_"
                       "slices_each_as_wide_as_the_remaining_bits_"
                       "one_route_class_AxID_and_direction_keep_one_target_ID_"
                       "requests_may_share_a_target_ID_any_change_of_names_endpoints_mappings_"
                       "connectivity_or_source_ID_widths_may_change_all_of_them";
    if (pooled)
      rule["pooled"] = "one_live_key_per_ID_reads_and_writes_have_independent_pools_"
                       "slot_reusable_when_all_response_credits_of_the_key_retire";
  }
  void network_record() {
    definition = {{"name", p.name},
                  {"address_width", p.address_bits},
                  {"domain", p.domain.name},
                  {"initiators", names(p.sources)},
                  {"targets", Json::array()},
                  {"transport",
                   {{"data_width", p.burst_data_bits},
                    {"id_bits", h.plan.burst_id_bits},
                    {"len_bits", h.plan.packet_len_bits},
                    {"max_outstanding", p.max_outstanding},
                    {"transport_word_bytes", p.transport_word_bytes}}}};
    Json qos_ports = Json::array(), region_ports = Json::array();
    for (const auto &port : h.ir.ports) {
      if (port.signal == "awqos" || port.signal == "arqos")
        qos_ports.push_back(port.name);
      if (port.signal == "awregion" || port.signal == "arregion")
        region_ports.push_back(port.name);
    }
    contract() = {
        {"profile", "axi4_burst_exchange_v1"},
        {"capacity", "source_bursts_in_flight_shared_by_reads_and_writes"},
        {"reset", "common_cancel_all_initiators_network_targets"},
        {"routing", !topology.contains("generated")
                        ? "explicit_independent_unique_route_graphs"
                        : "generated_one_switch_per_direction_connected_inputs_only"},
        {"arbitration", arbitration_contract(h.plan, qos_ports)},
        {"progress", p.exchange.mixed
                         ? "mixed_routes_need_E1_E2_E3_at_shared_paths_and_endpoint_premises"
                     : p.exchange.separate()
                         ? "separate_read_write_routes_need_endpoint_premises_at_shared_entries"
                         : "shared_read_write_routes_need_endpoint_premises_E1_E2_E3"},
        {"address_transform", "target_local_byte_offset_once"},
        {"start_address", "raw_AxADDR_page_offset_beside_aligned_occupancy"},
        {"transport_address",
         {{"address_bits", p.transport_address_bits},
          {"target_bits", p.target_bits},
          {"routing", "requests_by_target_index_decoded_at_source_target_restores_span"}}},
        {"attributes",
         "source_ID_restored_on_response_target_ID_follows_target_layout_"
         "burst_fields_follow_packet_and_target_shape_CACHE_PROT_follow_target_mapping"},
        {"omitted_attributes",
         {{"AxQOS_present_on", qos_ports}, {"AxREGION_present_on", region_ports}}},
        {"exclusive",
         "no_monitor_admitted_access_ordinary_OKAY_on_success_mapped_locked_INCR_requiring_cut_"
         "SLVERR_at_source_locked_WRAP_checked_as_INCR"},
        {"burst_admission",
         "size_within_bus_INCR_within_4KiB_FIXED_at_most_16_WRAP_aligned_2_4_8_16"},
        {"unmapped", "ordinary_miss_DECERR_no_target_access_read_data_zero"},
        {"target_response", "OKAY_SLVERR_DECERR_preserved_EXOKAY_rejected"},
        {"read_error", "zero_error_beat_data_continue_remaining_beats"},
        {"write_error", "complete_all_beats_no_rollback"},
        {"write_data_unstrobed_bytes", "zero_at_every_target_cleared_at_source_capture"},
        {"write_last_mismatch", "descriptor_driven_target_length_source_SLVERR"}};
    if (p.id_table_entries)
      definition["transport"]["id_table_entries"] = *p.id_table_entries;
    if (p.link_parity.enabled())
      definition["transport"]["link_parity"] = {{"header", p.link_parity.header},
                                                {"payload", p.link_parity.payload}};
    definition["reset_ports"] = Json::array();
    for (const auto &port : p.reset_ports)
      definition["reset_ports"].push_back({{"name", port.name}});
    definition["clock_port"] = p.domain.clock_port;
    definition["reset_port"] = p.domain.reset_port;
    domain_gating(definition, p.domain);
    for (const auto &port : p.test_ports)
      definition["test_ports"].push_back({{"name", port.name}});
    for (const auto &port : p.enable_ports)
      definition["enable_ports"].push_back({{"name", port.name}});
    for (const auto &port : p.ungate_ports)
      definition["ungate_ports"].push_back({{"name", port.name}});
    for (const auto &port : p.address_inputs)
      definition["address_inputs"].push_back(
          {{"name", port.name}, {"width", port.width}, {"clock_domain", port.clock_domain}});
    for (const auto &flag : p.address_selectors)
      definition["address_selectors"].push_back({{"name", flag.name}, {"equals", flag.equals}});
    for (const auto &[source, holes] : p.route_index.target_ids.source_holes)
      definition["address_selection_holes"][source] = {{"possible", holes.count != 0},
                                                       {"exact", holes.exact}};
    if (p.clock_gating)
      definition["clock_gating"] = true;
    if (h.ir.synchronous_reset)
      definition["register_reset"] = "synchronous";
  }
  void tilelink() {
    const auto record = [](const auto &endpoint) -> std::optional<Json> {
      if (endpoint.external_protocol != Protocol::TlUl)
        return std::nullopt;
      return Json{{"source_width", endpoint.tl_source_bits},
                  {"size_width", endpoint.tl_size_bits},
                  {"sink_width", endpoint.tl_sink_bits},
                  {"max_transfer_bytes", endpoint.tl_max_transfer_bytes},
                  {"max_outstanding", endpoint.outstanding}};
    };
    auto sources = by_name(p.sources, record);
    auto targets = by_name(p.targets, record);
    const bool has_ul = !sources.empty() || !targets.empty();
    for (const auto &t : p.targets)
      if (t.external_protocol == Protocol::TlUh)
        targets[t.name] = {{"source_width", t.tl_source_bits},
                           {"size_width", t.tl_size_bits},
                           {"sink_width", t.tl_sink_bits},
                           {"max_transfer_bytes", t.tl_max_transfer_bytes},
                           {"max_outstanding", t.outstanding}};
    for (const auto &s : p.sources)
      if (s.external_protocol == Protocol::TlUh)
        sources[s.name] = {{"source_width", s.tl_source_bits},
                           {"size_width", s.tl_size_bits},
                           {"sink_width", s.tl_sink_bits},
                           {"max_transfer_bytes", s.tl_max_transfer_bytes},
                           {"max_outstanding", s.tl_message_slots},
                           {"internal_transaction_capacity", s.outstanding}};
    if (sources.empty() && targets.empty())
      return;
    definition["tilelink"] = {{"initiators", sources}, {"targets", targets}};
    if (any(p.targets, [](const auto &t) { return t.external_protocol == Protocol::TlUh; }))
      contract()["tilelink_uh_target"] = {
          {"source", "packet_context_reserved_until_last_network_response"},
          {"messages",
           "at_most_one_message_in_flight_per_packet_concurrent_Gets_oldest_write_issues_Puts"},
          {"ordering", "same_read_key_serial_write_packet_tickets"},
          {"segments", "multiple_contexts_read_message_end_cut_except_packet_last"}};
    if (any(p.targets, [](const auto &t) {
          return t.external_protocol == Protocol::TlUh && t.atomic == AtomicAccess::Target;
        }))
      contract()["tilelink_uh_target"]["atomics"] =
          "one_ArithmeticData_or_LogicalData_message_per_atomic_transaction";

    if (has_ul)
      contract()["tilelink"] = {
          {"operations", "single_beat_Get_PutFullData_PutPartialData"},
          {"source", "initiator_source_is_network_transaction_id_target_source_zero_one_in_flight"},
          {"read_error", "local_rejection_denied_and_corrupt_network_error_corrupt_only_zero_data"},
          {"write_error", "denied_no_rollback_of_completed_target_accesses"},
          {"progress", "target_completes_and_master_accepts_D_in_finite_time"}};
    if (any(p.targets, [](const auto &t) {
          return t.external_protocol == Protocol::TlUl && t.tilelink_packet_outlet();
        }))
      contract()["tilelink"]["source"] =
          "initiator_source_is_network_transaction_id_single_context_targets_use_zero_multi_"
          "context_targets_use_context_index";
    if (any(p.sources, [](const auto &s) { return s.external_protocol == Protocol::TlUh; }))
      contract()["tilelink_uh"] = {
          {"operations", "multibeat_Get_PutFullData_PutPartialData_local_HintAck"},
          {"atomics", "local_denied_AccessAckData"},
          {"source", "message_slot_retired_on_last_D"},
          {"responses", "message_owner_and_independent_B_completion"}};
    if (any(p.sources,
            [](const auto &s) { return s.external_protocol == Protocol::TlUh && s.tl_atomic; }))
      contract()["tilelink_uh"]["atomics"] =
          "atomic_initiators_send_up_to_8_bytes_as_atomic_transactions_else_local_denied_"
          "AccessAckData";
  }
  void endpoint_transactions() {
    Json endpoints = Json::object(), targets = Json::object();
    for (const auto &s : p.sources) {
      Json entry = Json::object();
      if (s.id_bits && s.external_protocol != Protocol::TlUl &&
          s.external_protocol != Protocol::TlUh)
        entry = {{"id_width", *s.id_bits}, {"len_width", *s.axi_len_bits}};
      if (s.read_only || s.write_only)
        entry["access"] = s.read_only ? "read_only" : "write_only";
      if (!s.flows.empty()) {
        entry["route_classes"] = s.flows;
        entry["default_class"] = s.default_class;
        entry["id_ranges"] = Json::array();
        for (const auto &range : s.id_ranges)
          entry["id_ranges"].push_back(
              {{"first", range.first}, {"last", range.last}, {"class", s.flows[range.path]}});
      }
      if (!entry.empty())
        endpoints[s.name] = entry;
    }
    for (const auto &t : p.targets) {
      if (t.id_bits)
        targets[t.name] = {{"id_width", *t.id_bits}, {"len_width", *t.axi_len_bits}};
      if (t.flows > 1)
        targets[t.name]["flows"] = t.flows;
    }
    Json transactions = Json::object();
    if (!endpoints.empty())
      transactions["initiators"] = endpoints;
    if (!targets.empty())
      transactions["targets"] = targets;
    if (any(p.sources,
            [](const auto &s) {
              return s.id_bits.has_value() && s.external_protocol != Protocol::TlUl &&
                     s.external_protocol != Protocol::TlUh;
            }) ||
        !targets.empty()) {
      transactions["id"] = "source_port_zero_extended_into_the_network_id_target_port_carries_"
                           "the_target_id_of_contract_target_id";
      transactions["len"] = "source_port_limits_its_bursts_target_port_limits_its_packets";
    }
    if (any(p.targets, [](const TargetPlan &t) { return t.flows > 1; }))
      transactions["target_paths"] =
          "apb_one_port_set_per_flow_axi_flow_number_in_the_lowest_id_bits_by_the_mapping_holding_"
          "the_burst";
    if (p.burst_path_bits)
      transactions["route_path"] =
          "request_source_path_response_return_path_bits_" + std::to_string(p.burst_path_bits);
    if (any(p.sources, &SourcePlan::read_only))
      transactions["read_only_source"] = "no_AW_W_B_ports";
    if (any(p.targets, &TargetPlan::read_only)) {
      transactions["read_only_targets"] = names_if(p.targets, &TargetPlan::read_only);
      transactions["read_only_target"] =
          "write_absorbs_all_W_then_one_SLVERR_B_no_target_access_AXI4_no_AW_W_B_ports";
    }
    if (any(p.sources, &SourcePlan::write_only))
      transactions["write_only_source"] = "no_AR_R_ports";
    if (any(p.targets, &TargetPlan::write_only)) {
      transactions["write_only_targets"] = names_if(p.targets, &TargetPlan::write_only);
      transactions["write_only_target"] =
          "read_answers_SLVERR_zero_data_every_beat_no_target_access_AXI4_no_AR_R_ports";
    }
    if (!transactions.empty())
      definition["endpoint_transactions"] = transactions;
  }
  void target_widths() {
    if (!apb_widths.empty())
      definition["apb_target_data_widths"] = apb_widths;
    if (!p.per_endpoint)
      return;
    // Only targets off the network width are listed; wide sources alone list none.
    if (auto widths = by_name(p.targets,
                              [&](const auto &t) {
                                return t.data_bits != p.burst_data_bits ? std::optional{t.data_bits}
                                                                        : std::nullopt;
                              });
        !widths.empty())
      definition["target_data_widths"] = std::move(widths);
    auto &widths = contract()["endpoint_widths"];
    widths = {
        {"attachment", "each_endpoint_at_its_own_width_adapters_place_beats_by_address"},
        {"wide_to_narrow", "burst_clamped_to_the_width_of_the_target_at_its_start_address"},
        {"clamp_incr", "target_words_from_the_start_word_on_in_INCR_pieces_of_at_most_2_pow_len_"
                       "bits_beats"},
        {"clamp_wrap", "same_container_one_WRAP_up_to_16_target_beats_else_INCR_pieces_start_to_"
                       "top_then_base_to_start"},
        {"clamp_fixed", "wider_than_target_never_cut_SLVERR_no_target_access_window_decode_first"},
        {"clamp_pieces", "up_to_four_pieces_in_flight_one_merged_B_network_miss_first"},
        {"clamp_reject", "FIXED_wider_than_target_or_exclusive_burst_needing_more_than_one_"
                         "piece_SLVERR_no_target_access_window_decode_first"},
        {"clamp_read", "target_words_gathered_into_source_beats_errors_merged"},
        {"axi4_lite_source", "single_source_beat_clamped_to_target_words_one_B_or_gathered_R"}};
    // Per-target widths, or a target wider than a source on a network of its width: AXI4 targets
    // merge narrow bursts (a wide source alone keeps them).
    if (merging()) {
      widths["narrow_to_wide"] = "planned_mergers_pack_eligible_INCR_and_WRAP_shapes_for_any_"
                                 "AxCACHE_fused_unaligned_multiword_WRAP_reads_keep_native_shape";
      widths["narrow_bursts_default"] = "merge";
    }
    if (multi_source)
      widths["clamp_outstanding"] = serial_pieces;
    // Describe attachment widths above 256 bits.
    auto own = [&](const auto &t) { return t.data_bits != p.burst_data_bits ? t.data_bits : 0U; };
    const auto widest =
        std::max(std::ranges::max(p.targets | std::views::transform(own)),
                 std::ranges::max(p.sources, {}, &SourcePlan::engine_bits).engine_bits);
    if (widest > 256)
      widths["wide_attachment"] =
          "widest_endpoint_" + std::to_string(widest) +
          "_bits_steps_down_by_2to1_transport_adapters_to_each_switch_word_AxSIZE_at_most_" +
          std::to_string(std::bit_width(widest / 8) - 1) + "_2048_bits_rejected";
  }
  void target_attributes() {
    if (!any(p.targets, [](const auto &t) { return t.attributes.has_value(); }))
      return;
    Json targets = Json::object();
    for (const auto &t : p.targets) {
      if (!t.attributes)
        continue;
      Json entry = Json::object();
      if (t.protocol == Protocol::Axi4) {
        entry["read_cache"] = attribute_bits(t.attributes->read_cache);
        entry["write_cache"] = attribute_bits(t.attributes->write_cache);
      }
      if (t.protocol != Protocol::AhbLite)
        entry["prot"] = attribute_bits(t.attributes->prot);
      else
        entry["hprot"] = attribute_bits(t.attributes->hprot);
      targets[t.name] = entry;
    }
    definition["target_attributes"] = targets;
    contract()["target_attributes"] =
        "listed_targets_map_each_attribute_bit_to_0_1_or_a_source_flag_bit0_first_allocate_is_"
        "AxCACHE2_on_reads_AxCACHE3_on_writes_lookup_is_either_AHB_HPROT0_inverted";
  }
  // Network user flags: each source's driver of every flag and each target's AxUSER bits.
  // The response user field and the BUSER and RUSER widths of the endpoints that have them.
  void response_user() {
    Json record = Json::object();
    for (const auto &s : p.sources)
      if (s.response_user_bits)
        record["initiators"][s.name] = s.response_user_bits;
    for (const auto &t : p.targets)
      if (t.response_user_bits)
        record["targets"][t.name] = t.response_user_bits;
    if (!p.burst_response_user_bits && record.empty())
      return;
    record["bits"] = p.burst_response_user_bits;
    definition["response_user"] = record;
    contract()["response_user"] =
        "a_response_packet_carries_the_target_BUSER_or_the_RUSER_of_its_first_beat_a_source_takes_"
        "the_low_bits_of_its_final_packet_B_zero_above_and_on_local_answers";
    const auto ahb5_response = [](const auto &e) { return e.ahb5 && e.response_user_bits; };
    if (any(p.sources, ahb5_response) || any(p.targets, ahb5_response))
      contract()["ahb5_response_user"] =
          "first_completed_target_transfer_per_packet_error_and_local_answers_supply_zero_"
          "a_source_with_HBUSER_and_a_response_field_waits_for_B_on_the_final_write_beat";
  }
  void data_user() {
    if (!p.data_user_bits_per_byte)
      return;
    Json record = {{"bits_per_byte", p.data_user_bits_per_byte}};
    for (const auto &s : p.sources)
      if (s.data_user_bits)
        record["initiators"][s.name] = s.data_user_bits;
    for (const auto &t : p.targets)
      if (t.data_user_bits)
        record["targets"][t.name] = t.data_user_bits;
    definition["data_user"] = record;
    contract()["data_user"] =
        "each_byte_keeps_its_user_group_through_width_conversion_strobed_off_write_bytes_"
        "have_zero_user_groups_a_failed_source_read_returns_zero_in_every_PRUSER_bit";
    const auto ahb5_groups = [](const auto &e) { return e.ahb5 && e.data_user_bits; };
    if (any(p.sources, ahb5_groups) || any(p.targets, ahb5_groups))
      contract()["data_user"] =
          "each_byte_keeps_its_user_group_through_width_conversion_strobed_off_write_bytes_and_"
          "bytes_outside_an_AHB_transfer_have_zero_user_groups_a_failed_source_read_returns_zero_"
          "in_every_PRUSER_and_HRUSER_bit";
  }
  void user_flags() {
    response_user();
    data_user();
    if (p.user_flags.empty())
      return;
    const auto text = [&](const AttributeBit &bit, bool target) {
      const auto source = bit.source != AttributeSource::User
                              ? attribute_bits(std::array{bit}).front().get<std::string>()
                          : target ? p.user_flags.at(bit.index)
                                   : "user[" + std::to_string(bit.index) + "]";
      return source.starts_with('~') == bit.invert ? source : "~" + source;
    };
    Json record = {{"flags", p.user_flags}};
    for (const auto &s : p.sources) {
      Json entry = {{"user_width", s.user_bits}};
      for (std::size_t i = 0; i < s.user_flags.size(); ++i)
        entry["drivers"][p.user_flags[i]] = text(s.user_flags[i], false);
      record["initiators"][s.name] = entry;
    }
    for (const auto &t : p.targets)
      if (!t.user.empty())
        for (const auto &bit : t.user)
          record["targets"][t.name].push_back(text(bit, true));
    definition["user_flags"] = record;
    contract()["user_flags"] =
        "every_request_packet_carries_the_flags_its_source_drove_each_target_AxUSER_bit_is_0_1_"
        "or_a_flag_bit0_first";
  }
  void packets() {
    if (!any(p.sources, [](const auto &s) { return s.protocol == Protocol::Axi4; }))
      return;
    Json limits = Json::array();
    for (const auto &pair : p.pairs) {
      if (pair.limit_field.empty())
        continue;
      Json entry = {{"source", p.sources[pair.source].name},
                    {"target", p.targets[pair.target].name}};
      if (pair.max_bytes)
        entry["max_bytes"] = pair.max_bytes;
      if (pair.boundary_bytes)
        entry["boundary_bytes"] = pair.boundary_bytes;
      limits.push_back(entry);
    }
    if (!limits.empty())
      definition["transport"]["packet_limits"] = limits;
    const auto split = names_if(p.sources, &SourcePlan::split_narrow);
    if (!split.empty())
      definition["transport"]["narrow_bursts"] = split;
    auto &packets = contract()["packets"];
    packets = {
        {"cut", "INCR_from_the_start_word_max_source_target_bytes_per_packet_limit_and_"
                "packet_boundary_of_the_target_window_FIXED_unsplit_locked_INCR_SLVERR_if_"
                "cut_see_docs/packets.md"},
        {"limit",
         "target_baseline_then_endpoint_width_window_and_pair_constraints_see_docs/packets.md"},
        {"wrap", "cut_by_source_and_target_WRAP_limits_exclusive_WRAP_sent_as_INCR"},
        {"boundary", "AXI4_min_4KiB_local_space_AHB_min_1KiB_local_space_APB_and_AXI4_Lite_"
                     "local_space_then_the_largest_power_of_two_dividing_window_base_and_size"},
        {"wide_to_32", "admitted_wide_INCR_downsizing_skips_words_below_the_start_word_see_docs/"
                       "width-conversion.md"},
        {"narrow",
         split.empty()
             ? "narrow_bursts_merge_modifiable_sources_send_each_beat_of_a_narrow_INCR_with_"
               "AxCACHE1_and_AxLOCK_clear_and_no_atomic_as_a_packet_each_piece_one_unit_of_the_"
               "source_pool"
             : "narrow_bursts_merge_modifiable_sources_send_each_beat_of_a_mapped_narrow_INCR_"
               "with_AxCACHE1_and_AxLOCK_clear_and_no_atomic_as_a_packet_each_piece_one_unit_"
               "of_the_source_pool_unmapped_starts_stay_one_pool_unit_unpacked_with_mapped_tail_"
               "beats_kept_at_source_AxSIZE"},
        {"issue", "up_to_four_packets_of_one_burst_in_flight_per_direction"},
        {"pool",
         "reads_and_writes_share_max_outstanding_transactions_in_flight_the_last_"
         "unanswered_response_of_a_burst_frees_its_unit_narrow_split_pieces_count_one_each"},
        {"response", "write_one_B_any_packet_error_merged_network_miss_first_read_first_last_"
                     "span_the_burst"}};
    if (any(p.targets, &TargetPlan::read_side_effects)) {
      definition["read_side_effects_targets"] = names_if(p.targets, &TargetPlan::read_side_effects);
      packets["exact"] = "admitted_ordinary_nonatomic_INCR_with_AxCACHE1_and_AxLOCK_clear_starting_"
                         "in_such_a_target_goes_out_as_naturally_"
                         "aligned_power_of_two_packet_blocks_reads_gathered_into_source_beats_"
                         "physical_width_rules_see_docs/packets.md";
    }
    if (any(p.sources,
            [](const auto &s) { return s.outstanding > 1 && s.protocol == Protocol::Axi4; })) {
      packets["issue"] = "ordinary_splitter_counts_up_to_four_pieces_per_direction_source_WRAP_"
                         "read_replay_uses_source_contexts_see_docs/packets.md_narrow_split_"
                         "pieces_take_pool_units_instead";
      packets["outstanding"] =
          "single_packet_passthrough_preserves_tag_serial_write_or_read_takes_a_vacant_reassembly_"
          "context_of_its_own_write_admission_checks_packet_room_later_group_changes_wait_for_"
          "prior_pieces_see_docs/packets.md";
    }
    if (!split.empty())
      packets["narrow_exclusive"] =
          "narrow_bursts_merge_modifiable_sources_never_send_a_narrow_INCR_with_AxLOCK_set_one_"
          "beat_per_packet_if_its_mapped_window_requires_a_cut_source_refuses_whole_burst_even_"
          "without_a_monitor";
  }
  void error_responses() {
    auto &encoding = contract()["internal_failure_encoding"];
    encoding = {{"format", p.failure_classes ? "classified" : "compact"},
                {"decode_failure", p.failure_classes ? "decode" : "failure"},
                {"target_failure", p.failure_classes ? "target" : "failure"},
                {"wide_read_beat", "any_failed_word_zeroes_the_whole_beat"}};
    if (p.failure_classes) {
      encoding["decode_failure_includes"] = {"address_decode_miss", "connectivity_miss",
                                             "ordinary_unmapped_page_remainder", "target_DECERR"};
      encoding["read_packet"] =
          "each_source_beat_merges_only_its_target_words_decode_before_target_before_success";
      encoding["axi4_lite_write"] = "first_failed_word_class";
    }
    for (const auto &s : p.sources) {
      if (!axi_response_protocol(s.external_protocol))
        continue;
      const auto *decode = s.slverr_only ? "SLVERR" : "DECERR";
      contract()["axi_initiator_failure_responses"][s.name] = {
          {"decode_miss", decode},
          {"target_decerr", decode},
          {"target_slverr", "SLVERR"},
          {"refused_transfer", "SLVERR"},
          {"timeout_on_expiry_error", "SLVERR"},
          {"other_failure", "SLVERR"}};
      if (any(p.targets, [](const auto &t) {
            return t.timeout && t.timeout->on_expiry == TimeoutAction::Error &&
                   t.exclusive.mode == ExclusiveAccess::Network;
          }))
        contract()["axi_initiator_failure_responses"][s.name]["timeout_on_expiry_error"] =
            "mapped_work_SLVERR_except_unmatched_network_exclusive_write_OKAY_see_target_timeout";
    }
  }
  // Topology, admitted pairs, windows in address order, endpoint address widths.
  void routing() {
    definition["topology"] = topology;
    definition["connectivity"] = Json::array();
    // When the matrix leaves out flow pairs, every pair lists the [route class, target flow]
    // pairs it connects.
    const auto &unconnected = p.exchange.request.graph.unconnected;
    for (const auto &pair : *p.exchange.request.graph.admitted_pairs) {
      Json row{{"source", pair.entry}, {"target", pair.exit}};
      const auto &source = *std::ranges::find(p.sources, pair.entry, &SourcePlan::name);
      if (!unconnected.empty()) {
        row["flow_pairs"] = Json::array();
        for (unsigned f = 0; f < std::max<std::size_t>(1, source.flows.size()); ++f)
          for (unsigned g = 0; g < p.target(pair.exit).flows; ++g)
            if (!unconnected.contains({pair.entry, pair.exit, f, g}))
              row["flow_pairs"].push_back({f, g});
      }
      definition["connectivity"].push_back(std::move(row));
    }
    contract()["connectivity"] = {
        {"unconnected_pair_or_address_outside_routing_windows",
         "DECERR_by_error_request_to_target_of_smallest_reached_aligned_block_then_lowest_"
         "global_block_base_then_lowest_target_index_no_target_handshake"},
        {"routing_window", "target_window_or_whole_4KiB_page_of_a_sub_page_window"},
        {"sub_page_remainder", "enters_the_network_outlet_answers_DECERR_without_target_handshake"},
        {"protocol_violation_priority", "SLVERR_before_route_decode"},
        {"capacity",
         "a_target_routed_miss_uses_source_packet_capacity_a_source_local_miss_issues_no_packet"},
        {"switch_decode", "each_switch_input_compares_only_the_windows_or_sources_it_can_carry"}};
    for (const auto &s : p.sources)
      if (s.default_target) {
        definition["default_targets"][s.name] = *s.default_target;
        contract()["connectivity"]["named_default_target"] = "the_listed_sources_send_misses_to_it";
      }
    if (definition.contains("default_targets"))
      contract()["connectivity"]["unconnected_pair_or_address_outside_routing_windows"] =
          "DECERR_by_error_request_to_named_default_if_set_else_target_of_smallest_reached_aligned_"
          "block_then_lowest_global_block_base_then_lowest_target_index_no_target_handshake";
    bool has_v12_translation = false, has_v34_translation = false, has_v12_address_map = false;
    for (const auto &s : p.sources) {
      if (s.translation_target) {
        definition["translation_targets"][s.name] = *s.translation_target;
        if (s.axi5 && s.axi5->untranslated >= Axi5Untranslated::V3)
          has_v34_translation = true;
        else
          has_v12_translation = true;
      } else if (s.axi5 && (s.axi5->untranslated == Axi5Untranslated::V1 ||
                            s.axi5->untranslated == Axi5Untranslated::V2)) {
        has_v12_address_map = true;
      }
    }
    if (has_v12_translation || has_v34_translation) {
      contract()["address_transform"] = "mapped_access_uses_target_local_offset_once_translation_"
                                        "target_receives_full_source_address";
      contract()["connectivity"]["translation_target"] =
          has_v12_translation && has_v34_translation
              ? "untranslated_requests_v1_v2_always_and_v3_v4_with_AxMMUVALID_high_go_to_the_"
                "listed_target_with_full_initiator_address_bypassing_the_address_map"
          : has_v34_translation
              ? "requests_with_AxMMUVALID_high_go_to_the_listed_target_with_full_initiator_"
                "address_bypassing_the_address_map_and_AxMMUVALID_low_uses_the_address_map"
              : "every_request_from_the_listed_v1_or_v2_sources_goes_to_the_listed_target_with_"
                "full_initiator_address_bypassing_the_address_map";
    }
    if (has_v12_address_map) {
      contract()["connectivity"]["untranslated_address_map"] =
          "v1_and_v2_sources_without_translation_target_decode_through_the_address_map_and_non_"
          "MMU_target_windows_answer_DECERR_without_target_access";
    }
    for (unsigned si = 0; si < p.sources.size(); ++si)
      if (local_decode_miss(p, si))
        definition["local_decode_misses"].push_back(p.sources[si].name);
    if (definition.contains("local_decode_misses")) {
      auto &rules = contract()["connectivity"];
      auto &miss = rules["unconnected_pair_or_address_outside_routing_windows"];
      if (any(p.route_index.miss_plans,
              [](const SourceMissPlan &mp) { return mp.route.has_value(); }))
        rules["target_fallback"] = miss;
      miss = "DECERR_at_the_initiators_listed_in_local_decode_misses_without_a_network_request";
    }
    const bool cut_mapping = any(p.targets, [](const auto &t) {
      return any(t.mappings, [](const MappingPlan &m) {
        return m.window.size % 4096 || m.routes != std::vector{m.window};
      });
    });
    const bool cut_stripe =
        any(p.stripes, [](const StripePlan &s) { return !s.cut_pages().empty(); });
    if (cut_mapping || cut_stripe) {
      auto &c = contract()["connectivity"];
      c.erase("sub_page_remainder");
      c["routing_window"] = "target_window_less_the_smaller_mappings_overlapping_it";
      c["cut_page"] =
          cut_stripe ? "packets_cut_at_every_mapping_and_stripe_edge_one_outside_the_mappings_and_"
                       "stripes_an_error_request_to_the_default_target_DECERR_without_access"
                     : "packets_cut_at_every_mapping_edge_one_outside_the_mappings_an_error_"
                       "request_to_the_default_target_DECERR_without_access";
    }
    if (any(p.sources, &SourcePlan::atomics)) {
      auto &rules = contract()["connectivity"];
      rules["atomic_miss"] = "unmapped_atomic_completes_at_source_even_with_default_target";
      if (any(p.sources, [](const auto &s) { return s.axi5 && s.axi5->atomic.value_or(false); }))
        rules["atomic_axi_response"] = "legal_whole_page_miss_decode_failure_on_B_and_any_required_"
                                       "R_partial_page_gap_target_failure_see_docs/axi5-atomic.md";
      if (any(p.sources, &SourcePlan::tl_atomic))
        rules["atomic_tilelink_response"] = "unmapped_ArithmeticData_or_LogicalData_denied_corrupt_"
                                            "AccessAckData_zero_see_docs/tilelink-uh-initiators.md";
      auto &unmapped = rules["unconnected_pair_or_address_outside_routing_windows"];
      unmapped = "ordinary_requests_" + unmapped.get<std::string>();
      if (rules.contains("sub_page_remainder"))
        rules["sub_page_remainder"] =
            "ordinary_requests_enter_outlet_for_decode_failure_atomic_gap_is_refused_locally";
      if (rules.contains("cut_page"))
        rules["cut_page"] =
            cut_stripe ? "ordinary_packets_cut_at_mapping_and_stripe_edges_routed_gap_uses_default_"
                         "target_no_bus_access_atomic_gap_in_partially_mapped_page_local_target_"
                         "failure"
                       : "ordinary_packets_cut_at_mapping_edges_routed_gap_uses_default_target_no_"
                         "bus_access_atomic_gap_in_partially_mapped_page_local_target_failure";
      rules["ordinary_miss_scope"] =
          "fallback_and_named_default_rules_apply_to_requests_needing_a_target_response";
      if (rules.contains("named_default_target"))
        rules["named_default_target"] = "listed_sources_send_target_routed_misses_to_it";
    }
    // Every mapping in address order; local only when it differs from the offset.
    std::vector<std::pair<const TargetPlan *, const MappingPlan *>> mappings;
    for (const auto &t : p.targets)
      std::ranges::transform(t.mappings, std::back_inserter(mappings),
                             [&](const MappingPlan &m) { return std::pair{&t, &m}; });
    // Global intervals: a conditional mapping at its own address with its condition.
    const auto global = [&](const MappingPlan &m) {
      return m.window.base - (std::uint64_t{m.plane} << p.plane_shift);
    };
    std::ranges::sort(mappings, {},
                      [&](const auto &x) { return std::pair{global(*x.second), x.second->plane}; });
    std::ranges::transform(mappings, std::back_inserter(definition["targets"]), [&](const auto &x) {
      const auto &[t, m] = x;
      Json row{{"name", t->name},
               {"begin", decimal(global(*m))},
               {"end", decimal(global(*m) + m->window.size)}};
      if (m->local_base)
        row["local"] = decimal(m->local_base);
      if (!m->when.empty())
        row["when"] = m->when;
      if (m->flow)
        row["flow"] = m->flow;
      return row;
    });
    if (!p.stripes.empty()) {
      auto stripes = Json::array();
      for (const auto &s : p.stripes) {
        auto members = Json::array();
        for (const auto &m : s.members) {
          const auto &t = p.targets[m.target];
          members.push_back({{"target", t.name},
                             {"flow", m.flow},
                             {"local", decimal(m.local_base)},
                             {"index", m.index}});
          Json target_row{{"name", t.name}, {"stripe", s.name}, {"index", m.index}};
          if (m.local_base)
            target_row["local"] = decimal(m.local_base);
          if (m.flow)
            target_row["flow"] = m.flow;
          definition["targets"].push_back(std::move(target_row));
        }
        Json entry{{"name", s.name},
                   {"begin", decimal(s.window.base)},
                   {"end", decimal(s.window.base + s.window.size)},
                   {"stripe_bytes", s.stripe_bytes},
                   {"members", std::move(members)}};
        if (s.line_bytes)
          entry["line_bytes"] = *s.line_bytes;
        stripes.push_back(std::move(entry));
      }
      definition["stripes"] = std::move(stripes);
      contract()["stripes"] = {
          {"selection", "address_bits_above_stripe_bytes_select_member_round_robin"},
          {"local_address", "member_local_base_plus_compact_stripe_offset"},
          {"packets", "cut_at_stripe_bytes_serialized_across_member_changes"},
          {"exclusive", "confined_to_one_stripe_crossing_answers_SLVERR_without_target_access"}};
    }
    if (!any(p.sources, [&](const auto &s) { return s.address_bits != p.address_bits; }) &&
        !any(p.targets, [&](const auto &t) { return t.local_bits != p.address_bits; }))
      return;
    definition["endpoint_address_widths"] = {
        {"initiators", field_by_name(p.sources, &SourcePlan::address_bits)},
        {"targets", field_by_name(p.targets, &TargetPlan::local_bits)},
        {"transport", p.burst_address_bits},
        {"target_address", "local_byte_offset"}};
  }
  // Per-endpoint attachment: every endpoint at its own width.
  void width_conversion() {
    if (!p.per_endpoint)
      return;
    definition["endpoint_data_widths"] = {
        {"initiators", field_by_name(p.sources, &SourcePlan::engine_bits)},
        {"targets", field_by_name(p.targets, &TargetPlan::data_bits)},
        {"transport", "per_endpoint_attachment"}};
    contract()["attributes"] = "source_ID_restored_target_ID_follows_target_layout_CACHE_PROT_"
                               "follow_target_attributes_default_amba_ADDR_LEN_SIZE_BURST_"
                               "follow_narrow_to_wide_clamp_and_packets";
  }
  void wishbone_fields() {
    const auto endpoints = [](const auto &list, bool target) {
      return by_name(list, [&](const auto &e) -> std::optional<Json> {
        if (e.external_protocol != Protocol::Wishbone)
          return std::nullopt;
        Json fields = {{"address_unit", e.wishbone_word ? "word" : "byte"}};
        if (e.wishbone_burst_tags) {
          fields["burst_tags"] = true;
          if (target)
            fields["buffering"] = {{"write_banks", 2},
                                   {"physical_words_per_bank", 32},
                                   {"read_response_slots", 2},
                                   {"active_packets", 1}};
        }
        if (e.wishbone_pipelined)
          fields["cycles"] = "pipelined";
        if (target && e.wishbone_pipelined && e.outstanding > 1)
          fields["max_outstanding"] = e.outstanding;
        if (target && e.wishbone_retry)
          fields["retry"] = "error";
        return fields;
      });
    };
    auto sources = endpoints(p.sources, false), targets = endpoints(p.targets, true);
    if (!sources.empty() || !targets.empty()) {
      definition["wishbone"] = {{"initiators", sources}, {"targets", targets}};
      const auto pipelined = [](const auto &list) {
        return std::ranges::any_of(list, [](const auto &e) { return e.wishbone_pipelined; });
      };
      contract()["wishbone"] = {
          {"cycles", pipelined(p.sources) || pipelined(p.targets) ? "per_endpoint" : "classic"},
          {"data_bits", 32},
          {"granularity_bits", 8},
          {"outputs",
           {{"initiators", "registered_terminations_gated_by_bus"}, {"targets", "registered"}}},
          {"retry", "error_without_retry"},
          {"read_sel_zero", "whole_word"}};
      const bool wide =
          any(p.sources,
              [](const SourcePlan &s) {
                return s.external_protocol == Protocol::Wishbone && s.engine_bits == 64;
              }) ||
          any(p.targets, [](const TargetPlan &t) {
            return t.external_protocol == Protocol::Wishbone && t.data_bits == 64;
          });
      if (wide)
        contract()["wishbone"]["data_bits"] = "per_endpoint";
      if (any(p.targets, &TargetPlan::wishbone_packet_outlet))
        contract()["wishbone"]["pipelined_target"] =
            "accepted_requests_reserve_response_space_until_retired_FIFO_termination";
      if (std::ranges::any_of(p.sources, [](const auto &e) { return e.wishbone_burst_tags; }) ||
          std::ranges::any_of(p.targets, [](const auto &e) { return e.wishbone_burst_tags; }))
        contract()["wishbone"]["registered_feedback"] = {{"termination", "level_with_stb"},
                                                         {"packet_order", "arrival"},
                                                         {"error", "word_only_continue_packet"}};
    }
  }
  void ingress() {
    const auto lite_face = [](const auto &s) { return s.protocol == Protocol::Axi4Lite && !s.apb; };
    if (any(p.sources, [](const auto &s) {
          return s.protocol == Protocol::Axi4Lite || s.ahb || s.axi3 || s.axi5 ||
                 s.external_protocol == Protocol::Wishbone ||
                 s.external_protocol == Protocol::TlUl || s.external_protocol == Protocol::TlUh;
        }))
      definition["endpoint_protocols"] = {{"initiators", source_protocols}, {"targets", "axi4"}};
    if (any(p.sources, &SourcePlan::axi3))
      contract()["axi3_ingress"] = {
          {"bursts", "AXI4_bursts_of_at_most_16_beats"},
          {"lock", "AxLOCK_01_exclusive_00_normal_10_locked_DECERR_on_valid_decode_miss_else_"
                   "SLVERR_11_reserved_SLVERR_10_and_11_without_target_access_"
                   "slverr_only_forces_SLVERR"},
          {"write_data", "W_beats_follow_AW_order_no_write_interleaving_a_beat_whose_WID_differs_"
                         "from_its_AWID_is_written_and_the_burst_answers_SLVERR_as_for_WLAST"}};
    if (any(p.sources, &SourcePlan::ahb))
      contract()["ahb_ingress"] = {
          {"transfer", "AHB_Lite_subordinate_one_burst_in_flight_HREADYOUT_low_until_the_beat_"
                       "moves_IDLE_and_BUSY_zero_wait_OKAY"},
          {"bursts", "SINGLE_one_beat_of_HSIZE_INCR4_8_16_and_WRAP4_8_16_one_AXI_burst_"
                     "undefined_INCR_one_piece_per_committed_transfer_without_read_ahead"},
          {"early_end", "a_piece_ended_by_anything_but_SEQ_or_BUSY_sends_its_remaining_W_beats_"
                        "unstrobed_or_drops_its_remaining_R_beats"},
          {"writes", "bufferable_HPROT2_beats_complete_on_W_acceptance_and_ignore_the_B_other_"
                     "writes_complete_their_last_beat_with_the_B"},
          {"attributes", "HPROT3_lookup_ARCACHE3_AWCACHE2_HPROT3_2_AxCACHE1_0_HPROT1_AxPROT0_"
                         "inverted_HPROT0_AxPROT2_AxPROT1_nonsecure_AxID_and_AxLOCK_zero"},
          {"error", "two_cycle_ERROR_for_a_failed_beat_including_unmapped_HRDATA_only_valid_on_"
                    "OKAY_reads"},
          {"unsupported", "HMASTLOCK_HSIZE_above_the_bus_and_narrow_HSIZE_outside_SINGLE_answer_"
                          "ERROR_without_target_access"},
          {"order", "every_request_issues_after_the_responses_of_earlier_writes"},
          {"reset", "cancel_the_burst_no_replay"}};
    if (p.ahb5) {
      definition["ahb5_properties"] = {
          {"initiators", by_name(p.sources,
                                 [](const SourcePlan &s) {
                                   auto record = Json{{"hmaster_width", s.hmaster_bits},
                                                      {"hprot_width", s.hprot_bits},
                                                      {"hnonsec", s.hnonsec}};
                                   if (s.hexcl)
                                     record["exclusive"] = true;
                                   return s.ahb5 ? std::optional{record} : std::nullopt;
                                 })},
          {"targets", by_name(p.targets, [](const TargetPlan &t) {
             return t.ahb5 ? std::optional{Json{{"hmaster_width", t.hmaster_bits},
                                                {"hprot_width", t.hprot_bits},
                                                {"hnonsec", t.hnonsec}}}
                           : std::nullopt;
           })}};
      contract()["ahb5_properties"] =
          "optional_HNONSEC_as_AxPROT1_HPROT_and_HMASTER_preserved_between_AHB5_endpoints_"
          "absent_source_HMASTER_supplies_zero_target_monitor_adds_owner_bits_see_docs_ahb5";
      if (any(p.sources, &SourcePlan::ahb5)) {
        contract()["ahb_ingress"]["writes"] =
            "bufferable_HPROT2_beats_complete_on_W_acceptance_and_ignore_the_B_unless_"
            "shareable_exclusive_or_HBUSER_with_nonzero_transport_response_user_width_other_writes_"
            "complete_their_last_beat_with_the_B_"
            "and_preserve_errors";
        contract()["ahb_ingress"]["attributes"] =
            "AHB5_optional_HNONSEC_as_AxPROT1_HPROT_memory_types_as_AxCACHE_"
            "raw_HPROT_and_HMASTER_in_request_metadata_AxID_and_AxLOCK_zero";
      }
      if (any(p.sources, &SourcePlan::hexcl)) {
        contract()["ahb_ingress"]["attributes"] =
            "AHB5_optional_HNONSEC_as_AxPROT1_HPROT_memory_types_as_AxCACHE_"
            "raw_HPROT_and_HMASTER_in_request_metadata_AxID_zero_AxLOCK_from_HEXCL";
        contract()["ahb_ingress"]["exclusive"] =
            "HEXCL_with_NONSEQ_SINGLE_or_INCR_is_one_exclusive_beat_HEXCL_with_SEQ_or_another_"
            "HBURST_answers_ERROR_without_access_exclusive_writes_wait_for_their_response_HEXOKAY_"
            "with_HREADYOUT_on_EXOKAY_never_with_HRESP";
      }
    }
    if (any(p.sources, lite_face))
      contract()["lite_ingress"] = {
          {"channels", "independent_AW_W_single_slot_each_independent_B_R"},
          {"mapping", "LEN0_SIZE_bus_bytes_INCR_ID0_LOCK0_CACHE0_PROT_WSTRB_preserved"},
          {"unaligned",
           "address_cleared_to_bus_width_before_checks_WSTRB_as_given_read_whole_word"},
          {"reset", "cancel_partial_AW_or_W_no_replay"}};
    // Listed only when an AXI4-Lite initiator keeps more than one transaction per direction
    // (APB initiators keep one).
    if (any(p.sources, [&](const auto &s) { return s.outstanding > 1 && lite_face(s); }))
      contract()["lite_ingress"]["outstanding"] =
          "one_ordering_key_per_direction_same_destination_pipelines_another_destination_waits_"
          "until_every_earlier_transaction_completes_responses_in_issue_order";
    if (any(p.sources, [&](const auto &s) { return lite_face(s) && s.id_table < s.id_keys; }))
      contract()["lite_ingress"]["id_table"] =
          "one_shared_entry_for_the_read_and_write_ordering_keys_the_other_direction_waits_"
          "until_the_entry_frees";
    if (any(p.sources, [](const auto &s) { return s.apb.has_value(); }))
      contract()["apb_ingress"] = {
          {"transfer", "one_transfer_issued_from_SETUP_PREADY_registered_after_the_response"},
          {"mapping", "single_32bit_INCR_beat_ID0_LOCK0_CACHE0_PPROT_as_AxPROT_PSTRB_as_WSTRB"},
          {"apb3", "PSTRB_all_ones_PPROT_unprivileged_nonsecure_data"},
          {"unaligned", "PADDR_cleared_to_the_word_before_checks_PSTRB_as_given_read_whole_word"},
          {"error", "PSLVERR_for_every_failure_including_unmapped_PRDATA_zero"},
          {"reset", "cancel_the_transfer_no_replay"}};
    if (!any(p.sources, [](const auto &s) { return s.apb_bits != 32; }))
      return;
    auto &widths = definition["endpoint_data_widths"];
    widths["initiators"] = by_name(p.sources, [](const auto &s) {
      return std::optional{s.apb_bits != 32 ? s.apb_bits : s.engine_bits};
    });
    if (!widths.contains("targets")) {
      widths["targets"] = p.burst_data_bits;
      widths["transport"] = p.burst_data_bits;
    }
    auto &apb = contract()["apb_ingress"];
    apb["data_widths"] = by_name(p.sources, [](const auto &s) {
      return s.apb_bits != 32 ? std::optional{s.apb_bits} : std::nullopt;
    });
    apb["mapping"] =
        "single_source_word_INCR_beat_in_32bit_engine_ID0_LOCK0_CACHE0_PPROT_as_AxPROT";
    apb["lanes"] =
        "source_word_address_selects_32bit_byte_lanes_PWDATA_PSTRB_shifted_PRDATA_extracted";
  }
  void target_contracts() {
    const bool has_ahb = uses(Protocol::AhbLite),
               has_apb = uses(Protocol::Apb4) || uses(Protocol::Apb5);
    const bool has_axi3 = any(p.targets, &TargetPlan::axi3);
    const bool has_dialects =
        uses(Protocol::Apb3) || uses(Protocol::Apb2) || uses(Protocol::Axi4Lite) || has_axi3;
    if (!has_ahb && !has_apb && !has_dialects && !any(p.targets, [](const auto &t) {
          return t.external_protocol == Protocol::Wishbone || t.axi5 ||
                 (t.external_protocol == Protocol::TlUl || t.external_protocol == Protocol::TlUh);
        }))
      return;
    if (!definition.contains("endpoint_protocols"))
      definition["endpoint_protocols"]["initiators"] = source_protocols;
    static const char *const protocols[] = {"apb4",     "axi4_lite", "apb3", "apb2", "axi4",
                                            "ahb_lite", "axi3",      "ahb5", "apb5"};
    // AXI3, AXI5 and ACE5-Lite targets travel as AXI4 targets; their own protocol names them.
    definition["endpoint_protocols"]["targets"] = by_name(p.targets, [](const TargetPlan &t) {
      return std::optional{t.log_bank                                  ? "log_registers"
                           : t.axi3                                    ? "axi3"
                           : t.external_protocol == Protocol::Ace5Lite ? "ace5_lite"
                           : t.axi5                                    ? "axi5"
                           : t.external_protocol == Protocol::Wishbone ? "wishbone"
                           : t.external_protocol == Protocol::TlUl     ? "tl_ul"
                           : t.external_protocol == Protocol::TlUh     ? "tl_uh"
                           : t.ahb5 ? "ahb5"
                                    : protocols[static_cast<int>(t.protocol)]};
    });
    if (has_axi3)
      contract()["axi3_egress"] = {
          {"bursts", "AXI4_bursts_of_at_most_16_target_words_len_width_4"},
          {"lock", "AxLOCK_01_exclusive_with_exclusive_target_else_00_never_locked"},
          {"write_data", "W_beats_in_AW_order_WID_is_the_AWID_of_the_beat_burst_no_write_"
                         "interleaving"}};
    if (has_ahb)
      ahb_targets();
    if (has_apb)
      apb_targets(has_ahb);
    log_bank_records();
    if (any(p.targets, &TargetPlan::back_to_back)) {
      definition["apb_back_to_back_targets"] = names_if(p.targets, &TargetPlan::back_to_back);
      contract()["apb_back_to_back"] = {
          {"access", "SETUP_then_ACCESS_without_idle_when_ready"},
          {"read_response_capacity", 2},
          {"configured_max_outstanding", 1},
          {"write_buffering", "one_active_packet_next_write_can_queue_completed_response_can_wait"},
          {"reservation", "reserve_response_space_before_read_SETUP"}};
    }
    if (!apb_widths.empty()) {
      contract()["apb_target_words"] = {
          {"physical_data_widths", apb_widths},
          {"container", "32bit_internal_word_physical_8_16_32bit_APB_word"},
          {"address", "local_offset_aligned_to_physical_word_lowest_enabled_word_first"},
          {"write",
           "physical_subwords_from_container_byte_lanes_zero_strobe_quiet_"
           "APB3_APB2_partial_subword_no_access_later_subwords_continue_packet_error_accumulates"},
          {"read", "gather_requested_lanes_one_response_per_container_error_zero_all_data_"
                   "later_subwords_continue"},
          {"exclusive", "APB3_APB2_exclusive_beats_still_require_at_least_32bits"}};
      if (has_apb)
        contract()["apb_targets"]["profile"] =
            "dedicated_APB_8_16_32bit_physical_data_32bit_container";
    }
    if (has_dialects)
      dedicated_dialects();
    if (any(p.targets, &TargetPlan::fixed_single))
      fixed_bursts();
  }
  void ahb_targets() {
    auto &ahb = contract()["ahb_targets"];
    ahb = {
        {"profile", "dedicated_32bit_no_shared_bus_retry"},
        {"transfer", "one_burst_per_packet_INCR4_8_16_WRAP4_8_16_SINGLE_or_INCR_NONSEQ_then_SEQ_"
                     "pipelined_address_phase_overlaps_data_phase_one_transfer_per_HREADY_"
                     "cycle_unbounded_BUSY_while_next_word_or_response_room_waits_"
                     "reads_complete_fixed_length_bursts_writes_INCR_or_SINGLE_"
                     "partial_strobes_NONSEQ_SINGLE_subwords"},
        {"progress",
         "AXI_sources_supply_all_W_and_accept_all_R_without_dependency_on_other_transactions_"
         "cross_source_dependencies_not_resolved"},
        {"read", "one_beat_or_FIXED_exact_suffix_in_aligned_subreads_gather_one_response_"
                 "longer_reads_AxSIZE_container_error_data_zero_continue"},
        {"write", "largest_aligned_pow2_enabled_block_at_lowest_byte_AxSIZE_bus_limit_zero_skip"},
        {"response", "ERROR_target_error_RETRY_SPLIT_abort_packet_target_error_1bit_ERROR_"
                     "2bit_AMBA2_widths_in_ahb_hresp_widths"},
        {"fixed", fixed_reject},
        {"protection", "AHB_Lite_amba_HPROT3_2_CACHE1_0_HPROT1_PROT0_HPROT0_not_PROT2_other_maps_"
                       "see_definition.target_attributes_AHB5_see_docs/ahb5.md"},
        {"capacity", "three_write_packet_contexts_two_write_words_independent_B_snapshot_"
                     "one_read_issue_descriptor_two_response_metadata_slots_"
                     "counting_read_transfers_in_flight_shared_pipelined_bus"}};
    if (extended(Protocol::AhbLite))
      ahb["address"] = address_contract();
    // A physical AHB port can be wide even when its word matches the transport. 32-bit
    // configurations keep the text above.
    if (any(p.targets, [](const auto &t) {
          return t.protocol == Protocol::AhbLite && t.external_protocol != Protocol::TlUl &&
                 t.data_bits > 32;
        })) {
      ahb["profile"] = "dedicated_no_shared_bus_retry";
      ahb["data_width"] =
          "32_to_1024_bits_per_target_beat_keeps_AxSIZE_as_HSIZE_HADDR_steps_by_2_pow_AxSIZE_"
          "packets_of_beats_of_32_bits_or_more_are_bursts_byte_and_halfword_packets_SINGLE_"
          "write_word_full_when_strobes_cover_its_AxSIZE_container_partial_strobes_follow_write_"
          "rule_WRAP16_of_128_byte_beats_SINGLE_"
          "eligible_beats_merge_when_the_plan_selects_a_target_merger_see_docs/width-conversion.md";
    }
    // HRESP port width of every AHB target: 1 (AHB-Lite/AHB5) or 2 (AMBA 2).
    definition["ahb_hresp_widths"] = by_name(p.targets, [](const auto &t) {
      return t.protocol == Protocol::AhbLite && t.external_protocol != Protocol::TlUl
                 ? std::optional{t.hresp_bits}
                 : std::nullopt;
    });
    // Listed only with a 2-bit target; 1-bit outlets keep the text above.
    if (any(p.targets, [](const auto &t) { return t.hresp_bits == 2; }))
      ahb["amba2_hresp"] =
          "RETRY_SPLIT_two_cycle_cancel_next_address_abort_current_packet_target_error_"
          "unrelated_packet_restarts_NONSEQ_ERROR_continues_burst_no_HMASTER_HSPLIT";
    contract()["attributes"] = "per_target_protocol_mapping_see_ahb_targets";
    contract()["target_response"] = "AXI_response_preserved_AHB_ERROR_to_SLVERR";
  }
  // What a map says of log bank targets and error loggers; absent without them.
  void log_bank_records() {
    for (const auto &t : p.targets) {
      if (!t.log_bank)
        continue;
      const auto record = [](const LogBank &bank) -> Json {
        auto fields = bank.plan.fields;
        std::ranges::sort(fields, {},
                          [](const RegisterField &f) { return std::pair{f.word, f.lsb}; });
        Json registers = Json::array();
        std::ranges::transform(fields, std::back_inserter(registers),
                               [](const RegisterField &f) -> Json {
                                 Json entry = {{"name", f.name},
                                               {"offset", 4 * f.word},
                                               {"lsb", f.lsb},
                                               {"width", f.width},
                                               {"access", register_access_name(f.access)}};
                                 if (f.access == RegisterAccess::RoFixed)
                                   entry["value"] = f.value;
                                 if (f.access == RegisterAccess::Rw)
                                   entry["reset_value"] = f.value;
                                 if (!f.unit.empty())
                                   entry["unit"] = f.unit;
                                 if (!f.description.empty())
                                   entry["description"] = f.description;
                                 return entry;
                               });
        Json out = {{"bank", bank.plan.name}};
        // What the bank's first word says of it: its layout, its place and its optional parts.
        Json parts = Json::array();
        for (const auto &f : fields) {
          if (f.name == "layout" || f.name == "log_index" || f.name == "logger_index")
            out[f.name] = f.value;
          else if (f.name.starts_with("capability_") && f.value != 0)
            parts.push_back(f.name.substr(11));
        }
        if (out.contains("layout"))
          out["capabilities"] = std::move(parts);
        if (!bank.unreachable_words.empty() || !bank.state_reachable) {
          out["unreachable_words"] = bank.unreachable_words;
          out["state_reachable"] = bank.state_reachable;
        }
        out["registers"] = std::move(registers);
        return out;
      };
      const auto &banks = t.log_bank->banks;
      auto entry = record(banks.front());
      entry["base"] = banks.front().base;
      entry["bank_bytes"] = std::uint64_t{1} << banks.front().plan.address_bits;
      entry["access_kinds"] = {
          {"ro", "Reads a value and ignores writes. A field with a value is fixed at generation"},
          {"rw", "Reads back. Written under its byte's strobe. reset_value after reset"},
          {"rw1c", "A one written with its byte strobe requests a clear. Capture or loss in the "
                   "same cycle takes priority"}};
      entry["unmapped"] = "An address of a bank that no register names reads zero and ignores "
                          "writes without an error";
      entry["error_classes"] = {{"decode", ClassDecode}, {"target", ClassTarget}};
      if (std::ranges::any_of(p.error_logs,
                              [](const ErrorLogPlan &log) { return !log.parity_domains.empty(); }))
        entry["error_classes"]["parity"] = ClassParity;
      if (p.extended_result)
        entry["error_classes"]["translation_fault"] = ClassTranslationFault;
      if (banks.size() > 1) {
        entry["banks"] = Json::array();
        for (const auto &bank : banks) {
          auto placed = record(bank);
          placed["base"] = bank.base;
          entry["banks"].push_back(std::move(placed));
        }
      }
      definition["log_registers"][t.name] = std::move(entry);
    }
    for (const auto &o : p.error_logs) {
      Json observed = Json::array();
      std::ranges::transform(
          o.observed, std::back_inserter(observed),
          [&](const ObservedTarget &seen) { return p.targets[seen.target].name; });
      definition["error_logs"][o.logger.name] = {
          {"registers", p.targets[o.log_bank].name},
          {"watch", std::move(observed)},
          {"serial_words", o.logger.serial_words},
          {"alarm_port", "nl_o_" + o.logger.name + "_alarm"}};
      const auto layout = error_record_layout(o.logger);
      auto &log = definition["error_logs"][o.logger.name];
      log["record_bits"] = layout.bits;
      log["serial_word_bits"] = o.logger.serial_word_bits;
      log["transfer_words"] = o.logger.crossed ? o.logger.serial_words : 1;
      if (!o.parity_domains.empty()) {
        log["watch_parity"] = true;
        log["parity_domains"] = o.parity_domains;
        log["serial_word_bits"] = layout.bits;
      }
      log["record_fields"] = Json::array();
      // The route's parts stand for it, each at its place in the record.
      const auto &shape = o.logger.shape;
      for (const auto &[name, width, lsb] : layout.fields) {
        if (name != "route") {
          log["record_fields"].push_back({{"name", name}, {"width", width}, {"lsb", lsb}});
          continue;
        }
        unsigned at = lsb;
        for (const auto &[part, bits] :
             std::array<std::pair<const char *, unsigned>, 4>{{{"id", shape.id_bits},
                                                               {"initiator", shape.initiator_bits},
                                                               {"target", shape.target_bits},
                                                               {"entry", shape.entry_bits}}}) {
          if (bits)
            log["record_fields"].push_back({{"name", part}, {"width", bits}, {"lsb", at}});
          at += bits;
        }
      }
      if (o.parity_domains.empty()) {
        log["endpoint_values"] = {{"initiator", o.initiators}, {"target", o.targets}};
        Json entry_table = Json::object();
        for (const auto &[target_name, windows] : o.entries) {
          Json list = Json::array();
          for (std::size_t idx = 0; idx < windows.size(); ++idx)
            list.push_back(
                {{"entry", idx}, {"base", windows[idx].base}, {"size", windows[idx].size}});
          entry_table[target_name] = std::move(list);
        }
        log["entries"] = std::move(entry_table);
        log["reachable_entries"] = o.reachable_entries;
        if (!o.miss_values.empty()) {
          Json misses = Json::object();
          for (const auto &[init_name, pair] : o.miss_values)
            misses[init_name] = {{"target", pair.first}, {"entry", pair.second}};
          log["miss_values"] = std::move(misses);
        }
        if (!p.audit_flags.empty())
          log["audit_flags"] = p.audit_flags;
      }
      if (!o.logger.chain.empty()) {
        Json ports = Json::array();
        for (std::size_t n = 0; n < o.logger.chain.size(); ++n)
          ports.push_back("nl_o_" + o.logger.name + "_alarm" + std::to_string(n + 1));
        definition["error_logs"][o.logger.name]["chain_alarm_ports"] = std::move(ports);
      }
    }
  }
  void apb_targets(bool has_ahb) {
    auto &apb = contract()["apb_targets"];
    apb = {{"profile", "dedicated_APB4_32bit_data_and_address_4KiB_windows"},
           {"transfer", "one_SETUP_cycle_then_ACCESS_until_PREADY"},
           {"read", lane_read},
           {"write", "PSTRB_preserved_zero_strobe_quiet_no_rollback"},
           {"response", "PSLVERR_at_completion_to_SLVERR_later_beats_continue"},
           {"fixed", fixed_reject},
           {"protection", "amba_PPROT_from_AxPROT_other_maps_see_definition.target_attributes_"
                          "CACHE_not_represented"},
           {"reset", "common_reset_cancels_SETUP_ACCESS_and_pending_responses"},
           {"capacity", direction_capacity}};
    if (uses(Protocol::Apb5))
      apb["profile"] = "dedicated_APB_32bit_engine";
    if (extended(Protocol::Apb4) || extended(Protocol::Apb5)) {
      apb["profile"] =
          uses(Protocol::Apb5) ? "dedicated_APB_32bit_engine" : "dedicated_APB4_32bit_data";
      apb["address"] = address_contract();
    }
    contract()["attributes"] = has_ahb
                                   ? "per_target_protocol_mapping_see_ahb_targets_and_apb_targets"
                                   : "per_target_protocol_mapping_see_apb_targets";
    contract()["target_response"] =
        has_ahb ? "AXI_response_preserved_AHB_nonzero_and_APB_PSLVERR_to_SLVERR"
                : "AXI_response_preserved_APB_PSLVERR_to_SLVERR";
  }
  void dedicated_dialects() {
    Json dialects = Json::object();
    const Json reset = "common_reset_cancels_transfers_and_pending_responses";
    if (uses(Protocol::Apb3))
      dialects["apb3"] = {{"ports", "no_PSTRB_no_PPROT_AxPROT_dropped"},
                          {"transfer", "one_SETUP_cycle_then_ACCESS_until_PREADY"},
                          {"read", lane_read},
                          {"reset", reset},
                          {"capacity", direction_capacity},
                          {"write", strobeless_apb_write},
                          {"response", "PSLVERR_to_SLVERR_read_per_beat_write_merged_into_B"}};
    if (uses(Protocol::Apb2))
      dialects["apb2"] = {{"ports", "no_PSTRB_no_PPROT_no_PREADY_no_PSLVERR_AxPROT_dropped"},
                          {"write", strobeless_apb_write},
                          {"transfer", "one_SETUP_then_one_ACCESS_cycle_no_target_error"},
                          {"read", lane_read},
                          {"reset", reset},
                          {"capacity", direction_capacity}};
    if (uses(Protocol::Axi4Lite))
      dialects["axi4_lite"] = {
          {"transfer", "one_single_beat_AW_W_or_AR_per_word_INCR_writes_pack_to_target_word"},
          {"write", "WSTRB_preserved_zero_strobe_word_written_with_WSTRB_zero"},
          {"read", lane_read},
          {"reset", reset},
          {"capacity", direction_capacity},
          {"response", p.failure_classes
                           ? "OKAY_preserved_code_3_uses_decode_failure_other_nonzero_to_SLVERR"
                           : "OKAY_preserved_all_nonzero_codes_use_the_single_failure_class"},
          {"protection", "amba_AxPROT_preserved_other_maps_see_definition.target_attributes"}};
    if (any(p.targets,
            [](const auto &t) { return t.data_bits == 64 && t.protocol == Protocol::Axi4Lite; }) ||
        (p.burst_data_bits == 64 && uses(Protocol::Axi4Lite)))
      dialects["axi4_lite"]["data_width"] =
          "32_or_64_bits_per_target_word_aligned_all_WSTRB_lanes_preserved";
    for (auto protocol : {Protocol::Apb3, Protocol::Apb2, Protocol::Axi4Lite})
      if (extended(protocol))
        dialects["address"] = address_contract();
    if (any(p.targets,
            [](const auto &t) { return t.protocol == Protocol::Axi4Lite && !t.stripes.empty(); })) {
      auto &address = dialects["address"];
      const bool ordinary = any(p.targets, [](const auto &t) {
        return (t.protocol == Protocol::Axi4Lite || t.protocol == Protocol::Apb2 ||
                t.protocol == Protocol::Apb3) &&
               !t.mappings.empty();
      });
      if (ordinary)
        address = {{"ordinary_mappings", address_contract()}};
      else
        address = Json::object();
      address["stripes"] = {{"decode", "member_local_base_plus_compact_stripe_offset"},
                            {"window", "base_and_size_aligned_to_one_full_member_round"}};
    }
    dialects["fixed"] = fixed_reject;
    contract()["dedicated_dialects"] = dialects;
    const auto previous = contract().value("attributes", std::string{});
    contract()["attributes"] = previous.starts_with("per_target_protocol_mapping_see_")
                                   ? previous + "_and_dedicated_dialects"
                                   : "per_target_protocol_mapping_see_dedicated_dialects";
    contract()["target_response"] =
        p.failure_classes
            ? "per_target_protocol_Lite_preserves_decode_errors_other_dedicated_errors_to_SLVERR"
            : "dedicated_target_errors_use_the_single_failure_class";
  }
  // Listed targets serve FIXED bursts; the others keep the SLVERR rule.
  void fixed_bursts() {
    const Json see = "SLVERR_every_beat_no_target_access_except_fixed_bursts_single_targets";
    for (const auto *entry : {"ahb_targets", "apb_targets", "dedicated_dialects"})
      if (contract().contains(entry))
        contract()[entry]["fixed"] = see;
    definition["fixed_bursts_single"] = names_if(p.targets, &TargetPlan::fixed_single);
    auto &fixed = contract()["fixed_bursts"];
    fixed = {{"reject", fixed_reject},
             {"single", "each_beat_served_alone_at_the_repeated_address_APB_and_AXI4_Lite_one_"
                        "word_aligned_access_AxSIZE_selects_only_strobes_and_read_lanes_AHB_NONSEQ_"
                        "SINGLE_transfers_split_by_write_strobes"},
             {"read", "each_beat_returns_its_own_result_and_data"},
             // Without error codes both failure causes answer the same code.
             {"write", p.failure_classes
                           ? "all_W_beats_absorbed_one_B_first_failed_beat_code_else_OKAY"
                           : "all_W_beats_absorbed_one_B_SLVERR_if_any_beat_failed_or_the_start_is_"
                             "outside_the_window_else_OKAY"},
             // AXI4-Lite writes a beat without strobes with WSTRB zero; the text
             // changes only when an AXI4-Lite target serves FIXED bursts.
             {"strobes",
              any(p.targets,
                  [](const auto &t) { return t.fixed_single && t.protocol == Protocol::Axi4Lite; })
                  ? "zero_strobe_beat_no_access_at_APB_and_AHB_written_with_WSTRB_zero_at_AXI4_"
                    "Lite_APB3_APB2_partial_beat_SLVERR_no_access_later_beats_served"
                  : "zero_strobe_beat_skipped_APB3_APB2_partial_beat_SLVERR_no_access_later_"
                    "beats_served"},
             {"decode", "window_decode_first_every_beat_DECERR_outside_the_window"},
             {"wider_than_target", "SLVERR_no_target_access"},
             {"packets", "one_packet_never_cut"}};
    if (apb_widths.empty())
      return;
    fixed["single"] = "each_beat_at_repeated_address_APB_enabled_physical_words_in_32bit_"
                      "container_AXI4_Lite_one_word_access_AHB_NONSEQ_SINGLE";
    fixed["strobes"] =
        "zero_strobe_APB_AHB_quiet_Lite_WSTRB_zero_APB3_APB2_partial_physical_word_"
        "skipped_packet_fails_full_words_of_this_and_later_beats_still_execute_prior_effects_kept";
    fixed["wider_than_target"] = "wider_than_engine_word_SLVERR_APB_engine_word_is_32bits";
  }
  // Target timeouts, and AHB burst shaping listed only for targets that leave
  // a default; the others keep the packet rule of contract.ahb_targets.transfer.
  void target_options() {
    const auto timeouts = by_name(p.targets, [](const auto &t) {
      return !t.timeout ? std::nullopt
                        : std::optional{Json{
                              {"cycles", t.timeout->cycles},
                              {"on_expiry",
                               t.timeout->on_expiry == TimeoutAction::Error ? "error" : "report"}}};
    });
    if (!timeouts.empty()) {
      definition["target_timeouts"] = timeouts;
      contract()["write_error"] =
          "completed_target_writes_stand_timeout_completion_and_bus_drain_follow_target_timeout";
      contract()["read_error"] = "returned_failed_beats_have_zero_data_after_expiry_held_and_new_"
                                 "responses_follow_target_timeout";
      auto &timeout = contract()["target_timeout"];
      timeout["status"] = "nl_t_<target>_timed_out_high_until_common_reset";
      timeout["not_detected"] = "stopped_target_clock_and_network_response_backpressure";
      for (const auto &t : p.targets) {
        if (!t.timeout)
          continue;
        auto &entry = timeout["targets"][t.name];
        if (t.tilelink_packet_outlet()) {
          entry["measure"] =
              "per_packet_context_wait_for_A_ready_or_due_D_while_context_can_accept_"
              "D_A_or_D_transfer_restarts_its_count";
          entry["expiry"] = "status_latches_contexts_continue";
          entry["responses"] = "work_can_complete_after_expiry";
          entry["target_interface"] = "continues_A_and_D_transfers";
          continue;
        }
        const char *bus = "hold_offered_transfer_until_accepted_discard_late_response";
        if (t.external_protocol == Protocol::TlUl) {
          entry["measure"] = "A_valid_without_ready_or_waiting_for_D_after_A";
        } else if (t.external_protocol == Protocol::Wishbone) {
          entry["measure"] = t.wishbone_pipelined
                                 ? "request_stalled_or_accepted_request_waiting_for_termination"
                                 : "active_cycle_and_strobe_waiting_for_termination";
          if (t.wishbone_pipelined && t.outstanding > 1)
            entry["measure"] = "shared_wait_for_acceptance_or_termination_restarts_on_request_"
                               "acceptance_termination_or_buffered_response";
          if (t.wishbone_burst_tags)
            bus = "end_open_burst_with_at_most_one_more_transfer";
          else if (t.wishbone_pipelined)
            bus = "hold_offered_request_until_acceptance_then_issue_no_more_strobes";
          else
            bus = "finish_offered_transfer_continue_remaining_words_of_started_reads_discard_late_"
                  "results";
        } else if (t.protocol == Protocol::Axi4 || t.protocol == Protocol::Axi4Lite) {
          entry["measure"] = "independent_AW_W_AR_handshake_waits_and_B_R_response_waits_"
                             "outlet_backpressure_on_eligible_response_restarts_all_counts";
          if (compact_axi_target(t))
            entry["measure"] = "independent_AW_W_AR_B_R_waits_blocked_response_restarts_all_counts_"
                               "only_when_response_due_and_ID_owned_for_pooled_target";
          bus = t.protocol == Protocol::Axi4Lite
                    ? "hold_offered_transfers_continue_words_of_started_reads_discard_late_B_R_no_"
                      "further_W"
                    : "hold_offered_AW_W_AR_until_accepted_drain_late_B_R_no_further_W";
        } else if (t.protocol == Protocol::AhbLite) {
          entry["measure"] = "HREADY_low_with_address_data_or_transfer_ready_to_replace_BUSY";
          bus = "issued_reads_finish_unfinished_write_blocks_stay_BUSY";
        } else {
          entry["measure"] = "APB_ACCESS_with_PSEL_PENABLE_and_no_PREADY";
          bus = "finish_offered_access_continue_remaining_physical_words_of_started_reads_discard_"
                "late_results";
        }
        entry["expiry"] = "target_failed_until_common_reset";
        entry["responses"] =
            t.timeout->on_expiry == TimeoutAction::Error
                ? "held_responses_can_leave_unanswered_work_returns_errors_after_window_decode_no_"
                  "rollback"
                : "held_responses_can_leave_no_response_for_unanswered_or_later_work";
        if (t.timeout->on_expiry == TimeoutAction::Error &&
            t.exclusive.mode == ExclusiveAccess::Network)
          entry["responses"] =
              "held_responses_can_leave_window_decode_first_unmatched_network_exclusive_write_OKAY_"
              "matched_write_SLVERR_no_target_access_other_unanswered_work_returns_errors_no_"
              "rollback";
        entry["target_interface"] = bus;
      }
    }
    const auto shaping = by_name(p.targets, [](const TargetPlan &t) -> std::optional<Json> {
      if (t.fixed_length)
        return Json{{"undefined_length_bursts", false}};
      return std::nullopt;
    });
    if (shaping.empty())
      return;
    definition["ahb_bursts"] = shaping;
    contract()["ahb_bursts"] = {
        {"packet", "writes_INCR_for_incrementing_packets_SINGLE_for_WRAP_"
                   "partial_or_zero_strobes_switch_to_SINGLE_without_fixed_length_early_end"},
        {"undefined_length_bursts_false",
         "writes_SINGLE_reads_that_would_be_INCR_use_INCR16_INCR8_INCR4_and_SINGLE_blocks_within_"
         "the_packet_the_1KiB_boundary_and_the_window_end_HBURST_never_INCR"},
        {"blocks", "a_packet_keeps_the_bus_across_its_blocks_the_next_block_NONSEQ_follows_"
                   "directly_when_ready_else_IDLE_BUSY_only_inside_a_block"}};
  }
  // The owner flags of a target's exclusive accesses, the low bit of their value first.
  Json owner_flags(const ExclusiveTarget &x) const {
    auto out = Json::array();
    std::ranges::transform(x.id_flags, std::back_inserter(out),
                           [&](unsigned bit) { return p.user_flags.at(bit); });
    return out;
  }
  // Exclusive access support: listed only when some target supports it.
  void exclusive_access() {
    if (!any(p.targets, has_exclusive))
      return;
    const bool target_mode =
        any(p.targets, [](const auto &t) { return t.exclusive.mode == ExclusiveAccess::Target; });
    const bool derived_owner = any(p.targets, [](const auto &t) {
      return t.exclusive.mode == ExclusiveAccess::Network && t.exclusive.id_flags.empty();
    });
    definition["exclusive_targets"] = by_name(p.targets, [&](const auto &t) {
      const auto &x = t.exclusive;
      return !has_exclusive(t) ? std::nullopt
             : x.mode == ExclusiveAccess::Target
                 ? std::optional{Json{{"mode", "target"}, {"owner_flags", owner_flags(x)}}}
                 : std::optional{Json{{"mode", "network"},
                                      {"reservations", x.monitors},
                                      {"granule_bytes", x.granule},
                                      {"owner_flags", owner_flags(x)}}};
    });
    contract()["exclusive"] =
        "per_target_see_exclusive_targets_other_targets_no_monitor_admitted_access_"
        "ordinary_OKAY_on_success_mapped_locked_INCR_requiring_cut_SLVERR_at_source_"
        "locked_WRAP_checked_as_INCR";
    Json rules = {
        {"admission", "exclusive_to_listed_target_1_2_4_8_or_16_beats_aligned_to_total_bytes_not_"
                      "FIXED_else_SLVERR_no_target_access_AXI_A7_2_4"},
        {"limit", "min_of_128_bytes_2_pow_len_target_words_own_window_AHB_or_target_mode_at_most_"
                  "16_target_words_"
                  "converted_WRAP_at_most_16_target_words_"
                  "in_target_mode_len_AXI4_target_AxLEN_width_else_network_length_field"},
        {"key",
         derived_owner ? "exclusive_owner_flags_or_initiator_and_AxID" : "exclusive_owner_flags"},
        {"weft", "request_lock_response_exclusive_okay_failure_wins_when_merged"},
        {"response", "exclusive_read_EXOKAY_per_successful_beat_exclusive_write_EXOKAY_when_it_"
                     "updated_the_target_OKAY_when_it_failed"},
        {"packets", "an_exclusive_burst_is_never_cut"},
        {"cache", "AxCACHE_not_checked_system_must_route_exclusive_accesses_to_the_monitor"},
        {"network",
         "monitor_in_the_target_outlet_reservation_per_key_granule_rounded_region_any_write_"
         "reaching_the_target_clears_overlapping_reservations_a_write_reaching_the_target_in_"
         "flight_from_descriptor_capture_to_B_leaves_an_exclusive_read_unrecorded_and_its_key_s_"
         "old_reservation_kept_an_exclusive_read_records_at_its_request_whatever_it_answers_"
         "failed_exclusive_write_zero_strobes_and_data_AXI4_AXI4_Lite_write_APB_AHB_no_transfer_"
         "OKAY_full_table_LFSR_replacement_target_must_have_no_other_write_path"},
        {"strobeless", "APB3_APB2_network_exclusive_beats_narrower_than_4_bytes_SLVERR_at_source"}};
    if (target_mode)
      rules["target"] = "AxLOCK_passed_target_ID_flow_in_low_bits_exclusive_owner_flags_above_flow_"
                        "first_flag_in_byte_order_at_top_target_EXOKAY_"
                        "preserved_for_exclusive_bursts";
    // AHB5 owners and AHB5 targets with their own monitor.
    if (any(p.targets, [](const auto &t) { return t.exclusive.master_bits != 0; }))
      rules["key"] = "exclusive_owner_flags_or_initiator_and_AxID_or_AHB5_HMASTER";
    if (any(p.targets,
            [](const auto &t) { return t.ahb5 && t.exclusive.mode == ExclusiveAccess::Target; }))
      rules["ahb5_target"] =
          "HEXCL_with_the_address_phase_of_a_one_beat_access_of_at_most_one_word_HMASTER_carries_"
          "the_owner_flags_at_the_top_and_the_source_HMASTER_below_HEXOKAY_with_OKAY_answers_"
          "EXOKAY_an_ERROR_wins_an_exclusive_write_whose_strobes_do_not_cover_its_beat_fails_"
          "without_access";
    contract()["exclusive_access"] = rules;
    if (target_mode && contract().value("target_response", std::string{}) ==
                           "OKAY_SLVERR_DECERR_preserved_EXOKAY_rejected")
      contract()["target_response"] =
          "OKAY_SLVERR_DECERR_preserved_EXOKAY_preserved_for_exclusive_bursts_to_"
          "exclusive_target_targets_else_rejected";
    for (const auto &t : p.targets)
      if (t.exclusive.mode == ExclusiveAccess::Target && t.outstanding < 2 && t.id_bits)
        definition["target_id_bits"][t.name] = *t.id_bits;
  }
  // Atomic transaction support: listed only when some endpoint enables atomics.
  void atomic_transactions() {
    const auto has_source = [](const SourcePlan &s) { return s.atomics(); };
    const auto has_target = [](const TargetPlan &t) { return t.atomic != AtomicAccess::None; };
    if (!p.atomic && !any(p.sources, has_source) && !any(p.targets, has_target))
      return;
    if (any(p.sources, has_source)) {
      Json list = Json::array();
      for (const auto &s : p.sources)
        if (has_source(s))
          list.push_back(s.name);
      definition["atomic_initiators"] = std::move(list);
    }
    if (any(p.targets, has_target))
      definition["atomic_targets"] = by_name(p.targets, [&](const TargetPlan &t) {
        return !has_target(t)                     ? std::nullopt
               : t.atomic == AtomicAccess::Target ? std::optional{Json{{"mode", "target"}}}
                                                  : std::optional{Json{{"mode", "network"}}};
      });
    contract()["atomic"] = "per_target_see_atomic_targets_other_targets_SLVERR_without_access";
    for (const auto &t : p.targets)
      if (t.atomic == AtomicAccess::Target && t.outstanding < 2 && t.id_bits)
        definition["target_id_bits"][t.name] = *t.id_bits;
  }
  // Multiple outstanding bursts: listed only when some source or target
  // keeps more than one burst in flight.
  void outstanding() {
    for (const auto &source : p.sources)
      if (source.qos.picks())
        definition["marker_slots"][source.name] = {{"engine_slots", source.engine_slots},
                                                   {"request_limit", source.request_limit}};
    if (!multi_source && !multi_target)
      return;
    definition["outstanding"] = {{"initiators", field_by_name(p.sources, &SourcePlan::outstanding)},
                                 {"targets", field_by_name(p.targets, &TargetPlan::outstanding)}};
    const bool has_split =
        any(p.targets, [](const auto &t) { return t.capacity_split.has_value(); });
    if (has_split) {
      Json splits = Json::object();
      for (const auto &t : p.targets)
        if (t.capacity_split)
          splits[t.name] = {{"reads", t.capacity_split->reads},
                            {"writes", t.capacity_split->writes}};
      definition["outstanding"]["target_capacity_splits"] = std::move(splits);
    }
    for (const auto &s : p.sources)
      if (s.external_protocol == Protocol::TlUh)
        definition["outstanding"]["initiators"][s.name] = s.tl_message_slots;
    contract()["capacity"] = has_split
                                 ? "source_capacity_shared_by_reads_and_writes_"
                                   "target_bursts_shared_or_split_by_direction_see_outstanding"
                                 : "source_capacity_shared_by_reads_and_writes_"
                                   "target_bursts_shared_by_reads_and_writes_see_outstanding";
    if (multi_source) {
      // Full AXI lists its table bound; Lite appears only when its table limits the two keys.
      definition["outstanding"]["initiator_id_tables"] = by_name(p.sources, [](const auto &s) {
        return s.outstanding > 1 && s.id_keys &&
                       (!(s.protocol == Protocol::Axi4Lite && !s.apb) || s.id_table < s.id_keys)
                   ? std::optional{s.id_table}
                   : std::nullopt;
      });
      auto &ordering = contract()["ordering"];
      ordering = {
          {"destination", "every_burst_of_one_AXI_ID_in_flight_on_a_source_direction_goes_to_one_"
                          "target_or_to_local_completion_different_IDs_to_any_targets"},
          {"new_destination",
           p.exchange.separate()
               ? "a_burst_whose_ID_is_bound_to_another_destination_waits_after_its_address_"
                 "handshake_until_the_last_response_of_that_ID_has_reached_the_source_holding_"
                 "only_its_own_direction"
               : "a_burst_whose_ID_is_bound_to_another_destination_waits_after_its_"
                 "address_handshake_until_the_last_response_of_that_ID_has_"
                 "reached_the_source_holding_the_request_merger_once_chosen"},
          {"id_table",
           p.exchange.separate()
               ? "initiator_id_tables_entries_of_direction_and_AXI_ID_shared_by_reads_and_writes_"
                 "a_burst_with_a_new_key_waits_at_the_source_entry_of_its_direction_while_every_"
                 "entry_is_busy"
               : "initiator_id_tables_entries_of_direction_and_AXI_ID_shared_by_reads_and_"
                 "writes_a_burst_with_a_new_key_waits_at_the_request_merger_holding_it_"
                 "while_every_entry_is_busy"},
          {"responses", "same_ID_in_issue_order_different_IDs_in_any_order_with_the_original_"
                        "AxID_steered_by_the_Weft_tag_no_reorder_storage"},
          {"decode_miss",
           "DECERR_without_bus_access_local_at_listed_sources_else_from_default_target"},
          {"local_errors", "admission_and_burst_shape_errors_complete_locally_as_their_own_"
                           "destination_after_every_earlier_burst_of_their_ID"},
          {"write_data",
           "AW_and_W_each_follow_write_burst_order_beats_contiguous_never_interleaved"},
          {"read_data", "in_network_arrival_order_bursts_of_different_IDs_may_interleave_"
                        "beat_by_beat_bursts_of_one_ID_never_interleave"},
          {"liveness", "head_of_line_blocking_a_burst_waiting_for_its_ID_or_an_ID_entry_holds_"
                       "every_later_burst_of_its_direction"}};
      if (any(p.sources, &SourcePlan::atomics))
        ordering["decode_miss"] =
            "ordinary_misses_local_at_listed_sources_else_target_routed_atomic_misses_follow_"
            "connectivity.atomic_miss";
      if (p.exchange.mixed) {
        ordering["new_destination"] =
            "a_burst_waits_for_the_last_response_of_its_ID_before_changing_destination";
        ordering["id_table"] =
            "direction_and_AXI_ID_share_the_table_a_new_key_waits_while_every_entry_is_busy";
      }
      // The keys below appear only where their feature stands next to several
      // bursts per source.
      if (!h.plan.cuts.empty())
        ordering["crossings"] =
            "every_crossing_keeps_its_words_in_order_and_carries_the_response_tag";
      if (any(p.targets, has_exclusive))
        ordering["exclusive"] = "monitors_key_on_owner_exclusive_bursts_follow_the_per_ID_order";
    }
    if (multi_target)
      target_outstanding();
  }
  // Targets with several bursts in flight. A dedicated AXI4-Lite target has
  // no ID port to widen; the AXI4 ID records cover the AXI4 targets.
  void target_outstanding() {
    bool widened = false;
    for (const auto &t : p.targets)
      if (t.outstanding > 1 && t.protocol == Protocol::Axi4) {
        definition["target_id_bits"][t.name] = t.id_bits.value();
        widened = true;
      }
    const auto lite_multi = any(p.targets, [](const auto &t) {
      return t.outstanding > 1 && t.external_protocol == Protocol::Axi4Lite;
    });
    if (!widened && !lite_multi)
      return;
    const auto has_split =
        any(p.targets, [](const auto &t) { return t.capacity_split.has_value(); });
    auto &pool = contract()["target_outstanding"];
    if (widened) {
      pool = {{"pool",
               has_split
                   ? "normal_single_entry_on_final_response_multi_entry_cycle_after_final_response_"
                     "admit_below_separate_direction_limits_at_split_targets_else_shared_limit"
                   : "normal_single_entry_on_final_response_multi_entry_cycle_after_final_response_"
                     "admit_below_the_shared_limit"},
              {"reads", "AR_in_arrival_order_an_R_belongs_to_the_oldest_read_of_its_RID_not_yet_"
                        "received"},
              {"writes", "AW_and_W_bursts_in_arrival_order_B_matches_oldest_eligible_write_for_its_"
                         "response_part_and_BID_complete_after_all_required_parts"},
              {"local_completion",
               "window_decode_misses_answer_DECERR_writes_before_any_later_"
               "write_of_the_same_target_ID_reads_after_earlier_issued_reads_are_"
               "received_and_earlier_local_reads_complete"},
              {"packets", "each_packet_uses_one_pool_entry_same_source_tag_keeps_separate_ordered_"
                          "contexts_source_burst_capacity_and_ordinary_splitter_credits_are_"
                          "independent"}};
      pool["release_event"] =
          "normal_completion_final_response_transfer_standalone_merged_read_uses_network_tail_"
          "report_timeout_can_reclaim_silently_see_docs/timeout-and-progress.md";
      target_response_ids(pool);
    }
    if (lite_multi)
      pool["dedicated_lite"] =
          "packets_of_one_direction_in_flight_up_to_the_capacity_words_of_a_burst_issue_back_"
          "to_back_without_waiting_for_B_or_R_a_direction_change_waits_for_every_earlier_"
          "packet_response_one_B_after_the_last_words_B";
    if (!any(p.targets, compact_axi_target) && any(p.targets, [](const TargetPlan &t) {
          return t.protocol == Protocol::Axi4 && t.outstanding > 1 && t.upsize.has_value();
        }))
      pool["merge_contexts"] =
          "K_contexts_per_direction_B_matches_oldest_source_ID_tag_joined_R_selects_oldest_"
          "source_ID_per_word_atomic_network_also_matches_tag_unmatched_atomic_R_bypasses_shared_"
          "gather_selects_oldest_matching_key_at_start_then_holds_read";
    if (widened && has_split)
      pool["split"] =
          "targets_with_capacity_split_reserve_reads_and_writes_in_separate_counters_and_row_"
          "tables_without_turn_rule";
    if (any(p.targets, compact_axi_target)) {
      pool.erase("reads");
      pool.erase("local_completion");
      auto &targets = pool["targets"];
      for (const auto &t : p.targets) {
        if (t.protocol != Protocol::Axi4)
          continue;
        const bool rows = compact_axi_target(t);
        auto &entry = targets[t.name];
        entry["layout"] = rows ? "row_table" : t.outstanding == 1 ? "single_entry" : "slot_table";
        if (t.capacity_split) {
          entry["read_slots"] = t.capacity_split->reads;
          entry["write_slots"] = t.capacity_split->writes;
        } else {
          entry["shared_slots"] = t.outstanding;
        }
        entry["release"] = t.outstanding == 1 ? "on_final_response" : "cycle_after_final_response";
        if (t.timeout && t.timeout->on_expiry == TimeoutAction::Report)
          entry["release"] = t.outstanding == 1
                                 ? "on_final_response_or_silent_reclaim"
                                 : "cycle_after_final_response_or_silent_reclaim_on_report_expiry";
        if (t.upsize && !t.write_only)
          entry["read_release_event"] = "normal_completion_at_standalone_merger_network_tail";
        if (!t.read_only)
          entry["local_write_completion"] = "before_later_writes_of_the_same_target_ID";
        if (!t.write_only) {
          entry["local_read_completion"] =
              rows ? "after_earlier_issued_reads_are_received_earlier_local_reads_are_"
                     "ordered_and_no_blocking_tail_is_buffered_alternate_with_ready_target_reads"
                   : "after_earlier_issued_reads_are_received_and_earlier_local_reads_complete";
          entry["local_read_ar_wait"] = "none";
          if (rows) {
            const bool keyed = joined_target(p, t) &&
                               (t.id_policy == TargetIdPolicy::Pooled || t.id_bits.value_or(0));
            entry["local_read_ar_wait"] = keyed ? "same_target_ID" : "all_later_AR";
            entry["local_read_buffer_wait"] = keyed ? "same_target_ID_tail" : "any_read_tail";
            entry["read_response_words"] = 2;
          }
        }
        if (t.fused_merge) {
          entry["width_merge"] = "in_row_table";
        } else if (t.upsize) {
          entry["width_merge"] = "standalone";
          if (!t.read_only)
            entry["write_merge_contexts"] = t.outstanding;
          if (!t.write_only)
            entry["read_merge_contexts"] = t.outstanding;
        }
      }
    }
  }
  void target_response_ids(Json &pool) {
    for (unsigned i = 0; i < p.targets.size(); ++i) {
      const auto &t = p.targets[i];
      if (t.protocol != Protocol::Axi4 || t.outstanding <= 1 || !t.id_bits.value_or(0))
        continue;
      const bool rows = compact_axi_target(t);
      const bool pooled = t.id_policy == TargetIdPolicy::Pooled;
      const bool by_beat = joined_target(p, t);
      auto &ids = pool["unexpected_response_id"][t.name];
      ids["layout"] = rows ? "row_table" : "slot_table";
      if (t.timeout)
        ids["scope"] = "before_timeout_expiry_late_responses_follow_target_timeout";
      ids["id_policy"] = pooled ? "pooled" : folds_target_id(p, i) ? "folded" : "fields";
      const bool parks_b = rows || by_beat || !t.write_only;
      if (!t.read_only) {
        auto &b = ids["B"];
        b["port"] = t.write_only      ? "accepts_into_B_pipe_if_room"
                    : !rows && pooled ? "accepts_into_ID_return_stage_if_room"
                                      : "accepts_if_parking_path_has_room";
        b["unowned_pooled_id"] = !pooled ? "not_applicable"
                                 : rows  ? "discarded_on_outlet_handshake"
                                         : "held_in_ID_return_stage_until_owned";
        b["completion"] = "match_oldest_eligible_write_of_BID_for_response_part_complete_after_all_"
                          "required_parts_no_error_synthesized_for_mismatch";
        b["unmatched_owned_or_unpooled"] = parks_b  ? "parked_until_eligible_match"
                                           : pooled ? "held_in_ID_return_stage_until_eligible_match"
                                                    : "held_in_B_pipe_until_eligible_match";
      }
      if (!t.write_only) {
        auto &r = ids["R"];
        r["interleaving_allowed"] = interleaved_target(p, t);
        r["selection"] = by_beat ? "oldest_eligible_read_of_RID_on_each_beat"
                                 : "oldest_eligible_read_of_RID_then_hold_through_burst";
        r["port"] = !rows && pooled ? "accepts_into_ID_return_stage_if_room"
                                    : "accepts_if_target_read_is_owed_and_path_has_room";
        r["unowned_pooled_id"] = !pooled ? "not_applicable"
                                 : rows  ? "discarded_on_outlet_handshake"
                                         : "held_in_ID_return_stage_until_owned";
        r["unmatched"] =
            rows && pooled && by_beat
                ? "accepted_owned_R_without_eligible_match_is_discarded_without_completion"
                : "accepted_unmatched_R_uses_oldest_eligible_read_and_returns_SLVERR_for_its_beat";
        if (!by_beat) {
          r["unmatched"] =
              "without_a_held_read_accepted_unmatched_R_uses_oldest_eligible_read_and_returns_"
              "SLVERR_for_its_beat";
          r["changed_id_in_burst"] =
              "accepted_R_with_wrong_ID_for_held_read_returns_SLVERR_for_its_beat";
        }
      }
    }
  }
  // Shared decode-miss rules name the network class. An AXI initiator with slverr_only
  // answers that class with SLVERR at its port (see axi_initiator_failure_responses).
  void slverr_only_notes() {
    if (!any(p.sources, [](const auto &s) {
          return s.slverr_only && axi_response_protocol(s.external_protocol);
        }))
      return;
    static constexpr std::string_view note = "_SLVERR_at_slverr_only_initiators";
    auto mark = [&](Json &value) {
      if (value.is_string())
        value = value.get<std::string>() + std::string(note);
    };
    if (auto at = contract().find("unmapped"); at != contract().end())
      mark(*at);
    // A dedicated dialect with stripes keeps its ordinary mappings one level down.
    auto mark_remainder = [&](Json &address) {
      if (auto rule = address.find("subpage_remainder"); rule != address.end())
        mark(*rule);
      if (auto ordinary = address.find("ordinary_mappings"); ordinary != address.end())
        if (auto rule = ordinary->find("subpage_remainder"); rule != ordinary->end())
          mark(*rule);
    };
    for (const auto *group : {"ahb_targets", "apb_targets", "dedicated_dialects"})
      if (auto at = contract().find(group); at != contract().end() && at->contains("address"))
        mark_remainder((*at)["address"]);
  }
  // The shared contract uses the encoding of the selected internal response format.
  void error_encoding() {
    if (p.failure_classes) {
      slverr_only_notes();
      return;
    }
    // These records describe failure responses. Endpoint and port names elsewhere are literal.
    for (const auto *key : {"unmapped", "connectivity", "ahb_targets", "apb_targets",
                            "dedicated_dialects", "fixed_bursts", "ordering", "target_outstanding"})
      if (auto at = contract().find(key); at != contract().end())
        decerr_as_slverr(*at);
    if (contract().contains("target_response"))
      contract()["target_response"] = "OKAY_preserved_every_target_error_to_SLVERR";
  }
  void clock_record() {
    for (const auto *key : {"domain", "clock_port", "reset_port", "test_port", "gated"})
      definition.erase(key);
    if (!p.placement->roots.empty()) {
      definition["clock_roots"] = Json::array();
      for (const auto &root : p.placement->roots) {
        Json record = {{"name", root.name}, {"clock_port", root.clock_port}};
        if (root.period_ps)
          record["period_ps"] = write_clock_period(*root.period_ps);
        definition["clock_roots"].push_back(std::move(record));
      }
    }
    definition["clock_domains"] = Json::array();
    for (const auto &domain : h.plan.domains) {
      Json record = {{"name", domain.name},
                     {"clock_port", domain.clock_port},
                     {"reset_port", domain.reset_port}};
      if (domain.effective_period_ps)
        record["period_ps"] = write_clock_period(*domain.effective_period_ps);
      domain_gating(record, domain);
      definition["clock_domains"].push_back(std::move(record));
    }
    definition["synchronizer_stages"] = h.plan.synchronizer_stages;
    if (!p.placement->crossings.empty()) {
      definition["clock_crossings"] = Json::array();
      for (const auto &crossing : p.placement->crossings) {
        Json record = {{"from_domain", crossing.from_domain}, {"to_domain", crossing.to_domain}};
        if (const auto *async = std::get_if<AsyncClockCrossing>(&crossing.options)) {
          if (async->depth)
            record["depth"] = *async->depth;
          if (async->synchronizer_stages)
            record["synchronizer_stages"] = *async->synchronizer_stages;
          if (async->reset_handshake)
            record["reset_handshake"] = *async->reset_handshake;
        } else if (const auto *sync = std::get_if<RelatedClockCrossing>(&crossing.options)) {
          record["kind"] = "related";
          if (sync->depth)
            record["depth"] = *sync->depth;
          if (sync->fast)
            record["fast"] = true;
        } else {
          record["kind"] = "edge_aligned";
          if (!std::get<EdgeAlignedCrossing>(crossing.options).slow_pipeline)
            record["slow_pipeline"] = false;
        }
        definition["clock_crossings"].push_back(std::move(record));
      }
    }
    auto &domains = definition["endpoint_clock_domains"];
    for (const auto &[object, domain] : h.plan.object_domains)
      if (object.starts_with("source/") || object.starts_with("target/"))
        domains[object[0] == 's' ? "initiators" : "targets"][object.substr(7)] = domain;
    if (h.plan.cuts.empty()) {
      contract()["reset"] =
          h.ir.synchronous_reset ? "per_domain_synchronous_reset" : "per_domain_async_assert";
      return;
    }
    const bool any_handshake = std::ranges::any_of(h.plan.cuts, [](const ClockCut &cut) {
      const auto *async = std::get_if<AsyncClockCut>(&cut.options);
      return async && async->reset_handshake;
    });
    const std::string reset_mode =
        h.ir.synchronous_reset ? "per_domain_synchronous_reset_" : "per_domain_async_assert_";
    contract()["reset"] =
        reset_mode + (any_handshake
                          ? "one_side_reset_only_on_handshaked_cuts_without_crossing_traffic_"
                            "other_cuts_require_common_assertion_see_docs_clocks_and_resets"
                          : "crossing_sides_assert_together_release_any_order");
    const bool any_related = std::ranges::any_of(h.plan.cuts, [](const ClockCut &cut) {
      return !std::holds_alternative<AsyncClockCut>(cut.options);
    });
    const bool any_async = std::ranges::any_of(h.plan.cuts, [](const ClockCut &cut) {
      return std::holds_alternative<AsyncClockCut>(cut.options);
    });
    contract()["crossing"] =
        any_related && any_async
            ? "async_FIFO_and_common_reset_related_adapters_see_network_cdc_cuts"
        : any_related ? "typed_clock_adapters_common_reset_full_fields"
        : p.reset_coverage == ResetCoverage::All
            ? "async_fifo_gray_count_receive_register_reset_payload"
            : "async_fifo_gray_count_receive_register_no_reset_payload";
    contract()["physical_obligations"] =
        any_related
            ? std::string("OPEN_related_static_edge_data_paths_and_reset_order") +
                  (any_async
                       ? "_gray_count_skew_slot_read_timing_synchronizer_placement_and_reliability"
                       : "")
            : std::string("OPEN_gray_count_skew_slot_read_timing_reset_order_synchronizer_"
                          "placement_and_reliability");
    if (any_handshake)
      contract()["physical_obligations"].get_ref<std::string &>() +=
          "_handshaked_cut_one_side_reset_held_n_plus_2_cycles_of_the_other_side_clock";
  }
  // Reset, test, enable, ungate and static bypass ports have no owning clock; a clock port owns
  // itself.
  std::string port_clock(const Port &port) const {
    const auto separator = port.endpoint.find(':');
    const auto kind = port.endpoint.substr(0, separator);
    if (kind == "reset" || kind == "test" || kind == "enable" || kind == "ungate" ||
        kind == "bypass" || kind == "domain")
      return kind == "domain" ? port.name : "";
    if (!h.plan.clocked())
      return p.domain.clock_port;
    const auto name = port.endpoint.substr(separator + 1);
    const auto &object =
        kind == "address_input"
            ? std::ranges::find(p.address_inputs, name, &AddressInput::name)->clock_domain
        : kind == "parity" ? name
        : kind == "error_log"
            ? h.plan.observer_domain(name)
            : h.plan.object_domains.at((kind == "initiator" ? "source/" : "target/") + name);
    return std::ranges::find(h.plan.domains, object, &DomainPlan::name)->clock_port;
  }
  // The checkers of every link and the error register of each domain, with their nets.
  Json parity_record() const {
    Json record{{"header", p.link_parity.header},
                {"payload", p.link_parity.payload},
                {"checkers", Json::array()},
                {"domains", Json::array()}};
    for (const auto &check : h.parity_checks) {
      Json row{{"name", check.id},
               {"link", check.link},
               {"direction", check.link.starts_with("rsp/") ? "response" : "request"},
               {"clock_domain", check.domain},
               {"position", check.adapter ? "adapter" : "link_end"},
               {"word_bytes", check.word_bytes},
               {"launch_kept", check.kept}};
      for (const auto *key : {"blocked", "reported", "header_error", "header_event",
                              "payload_event", "payload_errors", "valid", "ready"})
        if (const auto at = h.bindings.find(check.id + "." + key); at != h.bindings.end())
          row[key] = value_ref(at->second);
      record["checkers"].push_back(std::move(row));
    }
    for (const auto &[key, id] : h.bindings)
      if (key.starts_with("parity/") && key.ends_with(".error")) {
        const auto domain = key.substr(7, key.size() - 13);
        const auto &plan = h.plan.clocked()
                               ? *std::ranges::find(h.plan.domains, domain, &DomainPlan::name)
                               : h.plan.domain;
        record["domains"].push_back(
            {{"clock_domain", domain}, {"port", plan.parity_error_port}, {"error", value_ref(id)}});
      }
    return record;
  }
  Json map_record() const {
    const auto hardware_nodes = [&](const char *direction, const char *field = "hardware_node") {
      Json ids = Json::array();
      std::ranges::transform(topology[direction]["nodes"], std::back_inserter(ids),
                             [&](const Json &node) { return node[field]; });
      return ids;
    };
    Json map = {{"format_version", 1},
                {"generator", "NocLoom"},
                {"module", h.ir.name},
                {"definition", definition},
                {"ports", Json::array()},
                {"network",
                 {{"read_write", p.exchange.mixed        ? "mixed"
                                 : p.exchange.separate() ? "separate"
                                                         : "shared"},
                  {"request_nodes", hardware_nodes("request")},
                  {"response_nodes", hardware_nodes("response")},
                  {"adapters", Json::array()},
                  {"resources", Json::array()}}}};
    for (const auto &port : h.ir.ports)
      map["ports"].push_back({{"name", port.name},
                              {"direction", port.input ? "input" : "output"},
                              {"width", port.width},
                              {"endpoint", port.endpoint},
                              {"signal", port.signal},
                              {"clock", port_clock(port)}});
    auto &network = map["network"];
    if (p.exchange.separate()) {
      network["read_request_nodes"] = hardware_nodes("request", "read_hardware_node");
      network["read_response_nodes"] = hardware_nodes("response", "read_hardware_node");
    }
    if (p.exchange.mixed)
      network["path_boundaries"] = path_boundaries();
    for (const auto &adapter : h.plan.adapters())
      network["adapters"].push_back({{"name", adapter.name},
                                     {"segment", adapter.segment},
                                     {"kind", adapter.serializer ? "serializer" : "deserializer"},
                                     {"direction", adapter.response ? "response" : "request"},
                                     {"wide_bytes", adapter.wide_bytes},
                                     {"narrow_bytes", adapter.narrow_bytes}});
    for (const auto &link : h.plan.links)
      if (!link.lists.empty())
        network["link_stages"].push_back(stage_record(link));
    network["interleaved_targets"] = Json::array();
    for (const auto &target : h.plan.targets)
      if (interleaved_target(h.plan, target))
        network["interleaved_targets"].push_back(target.name);
    // Shared start-word stores of wide targets (Target::wrap_start_words), and when a read waits
    // for one.
    for (unsigned index = 0; index < h.plan.targets.size(); ++index)
      if (const auto stores = wrap_start_words(h.plan, index)) {
        const auto reads = h.plan.targets[index].outstanding;
        network["wrap_start_words"].push_back(
            {{"target", h.plan.targets[index].name},
             {"stores", *stores},
             {"reads", reads},
             {"waits", *stores == 0      ? "no_reaching_read_replays_a_start_word"
                       : *stores < reads ? "an_unaligned_multi_word_WRAP_read_waits_to_enter_while_"
                                           "every_store_holds_an_unfinished_read"
                                         : "never_waits"}});
      }
    for (const auto &resource : h.plan.graph.resources) {
      Json row{
          {"name", resource.id}, {"role", resource.role}, {"payload_bits", resource.payload_bits}};
      if (resource.pipe && (resource.pipe->slice == PipeSlice::Half ||
                            !resource.pipe->bypass_port.empty() || resource.pipe->ungated)) {
        row["capacity"] = resource.capacity;
        if (resource.pipe->slice == PipeSlice::Half)
          row["slice"] = "half";
        if (!resource.pipe->bypass_port.empty()) {
          row["bypass_port"] = resource.pipe->bypass_port;
          row["bypass_forward"] = true;
        }
        if (resource.pipe->ungated)
          row["ungated"] = true;
      }
      network["resources"].push_back(std::move(row));
    }
    if (p.link_parity.enabled())
      network["link_parity"] = parity_record();
    for (const auto *graph : h.plan.exchange.graphs()) {
      const auto field = std::string(graph->graph.carried == Carried::Reads ? "read_" : "") +
                         (graph->graph.response ? "response_routes" : "request_routes");
      auto &routes = network[field] = Json::array();
      std::ranges::transform(graph->routes, std::back_inserter(routes), [&](const auto &r) {
        Json row{{"entry", r.entry}, {"exit", r.exit}, {"hardware_nodes", r.nodes}};
        if (!r.flows.empty())
          row["source_paths"] = r.flows;
        if (r.target_path)
          row["target_path"] = *r.target_path;
        if (p.exchange.mixed)
          row["read_write"] = path_label(graph->route_mode(r));
        return row;
      });
    }
    network["admission"] = Json::array();
    network["formal"]["sources"] = Json::object();
    for (const auto &source : names(p.sources)) {
      const auto prefix = "source/" + source + "/";
      Json admission{{"source", source},
                     {"write_route_match", value_ref(h.bindings.at(prefix + "wr.route_mapped"))},
                     {"read_route_match", value_ref(h.bindings.at(prefix + "rr.route_mapped"))}};
      // The target index each direction's requests carry (message.hpp point 16).
      for (const std::string dir : {"write", "read"})
        if (const auto at = h.bindings.find(prefix + dir + ".route_target"); at != h.bindings.end())
          admission[dir + "_route_target"] = value_ref(at->second);
      if (!p.stripes.empty())
        for (const std::string dir : {"write", "read"})
          if (const auto at = h.bindings.find(prefix + dir + ".route_address");
              at != h.bindings.end())
            admission[dir + "_route_address"] = value_ref(at->second);
      // With conditional mappings, track the plane of each direction's burst in service.
      for (const auto *dir : {"wr", "rr"})
        if (const auto at = h.bindings.find(prefix + dir + ".plane_now"); at != h.bindings.end())
          admission[std::string(*dir == 'w' ? "write" : "read") + "_address_plane"] =
              value_ref(at->second);
      network["admission"].push_back(std::move(admission));
      network["formal"]["sources"][source] = formal_anchors(prefix, source_anchors);
    }
    for (const auto &flag : p.address_selectors)
      network["address_selectors"][flag.name] = value_ref(h.bindings.at("selector/" + flag.name));
    if (p.inherited_level_bits())
      scheduling_anchors(network);
    network["formal"]["targets"] = Json::object();
    for (const auto &target : names(p.targets))
      network["formal"]["targets"][target] =
          formal_anchors("burst_service/" + target + "/", target_anchors);
    network["storage"] = Json::array();
    for (const auto &store : h.storage)
      network["storage"].push_back({{"resource", store.resource},
                                    {"payload", value_refs(store.payload)},
                                    {"control", value_refs(store.control)},
                                    {"acquire", value_ref(store.acquire)},
                                    {"release", value_ref(store.release)}});
    return map;
  }
  Json path_boundaries() const {
    Json boundaries = Json::array();
    for (const auto &link : h.plan.links)
      if (!link.read_lane)
        for (const bool receiver : {false, true}) {
          const bool from_split = receiver ? link.split : link.from_split;
          const bool to_split = receiver ? link.to_split : link.split;
          if (from_split == to_split)
            continue;
          Json row{{"link", link.name},
                   {"side", receiver ? "receiver" : "sender"},
                   {"clock_domain", receiver ? link.to_domain : link.from_domain},
                   {"kind", to_split ? "split" : "join"}};
          if (from_split)
            row["resource"] = link.join_id(receiver);
          boundaries.push_back(std::move(row));
        }
    return boundaries;
  }
  // A link with stage lists: the words at its positions and every stage in data flow order, each
  // with its side and clock domain; a pipe with its word, slots and origin.
  static Json stage_record(const LinkPlan &link) {
    static constexpr std::array slices{"", "forward", "backward", "full", "half"};
    Json stages = Json::array();
    for (const auto &stage : link.stages) {
      Json row{{"name", stage.name},
               {"side", stage.receiver ? "receiver" : "sender"},
               {"clock_domain", stage.domain}};
      if (stage.kind == StageKind::Crossing)
        row["kind"] = "crossing";
      else if (stage.kind == StageKind::Adapter) {
        row["kind"] = stage.serializer ? "serializer" : "deserializer";
        row["wide_bytes"] = stage.wide_bytes;
        row["narrow_bytes"] = stage.narrow_bytes;
      } else {
        row["kind"] = "pipe";
        row["word_bytes"] = stage.wide_bytes;
        row["slice"] = slices.at(static_cast<std::size_t>(stage.pipe.slice));
        row["slots"] = stage.pipe.slot_count();
        if (!stage.pipe.bypass_port.empty())
          row["bypass_port"] = stage.pipe.bypass_port;
        if (stage.pipe.ungated)
          row["ungated"] = true;
        if (stage.listed) {
          row["origin"] = "stages";
          row["list"] = stage.listed->first;
          row["index"] = stage.listed->second;
        } else
          row["origin"] = stage.receiver ? "pipeline" : "sender_pipeline";
      }
      stages.push_back(std::move(row));
    }
    return {{"link", link.name},
            {"from", link.from_name},
            {"to", link.to_name},
            {"sender_words", link.sender_words},
            {"receiver_words", link.receiver_words},
            {"stages", std::move(stages)}};
  }
  void scheduling_anchors(Json &network) const {
    for (const auto &[key, value] : h.bindings) {
      if (!key.starts_with("graph/") || value.index >= h.ir.emitted.value_or(h.ir.values.size()))
        continue;
      const auto split = key.rfind('.');
      if (split == std::string::npos)
        continue;
      const auto suffix = key.substr(split + 1);
      if (suffix.starts_with("valid") || suffix.starts_with("level") || suffix == "held" ||
          suffix == "winner" || suffix == "ready" || suffix == "acquire" || suffix == "transfer")
        network["formal"]["scheduling"][key.substr(0, split)][suffix] = value_ref(value);
    }
  }
  // Observation anchors for the connectivity proof bench
  // (tests/run_connectivity_formal.py): value/ handles into the netlist, emitted only
  // where the binding exists in this network and names emitted hardware.
  Json formal_anchors(const std::string &prefix, std::span<const Anchor> anchors) const {
    Json entry = Json::object();
    for (const auto &[key, suffix] : anchors) {
      const auto it = h.bindings.find(prefix + suffix);
      if (it != h.bindings.end() && it->second.index < h.ir.emitted.value_or(h.ir.values.size()))
        entry[key] = value_ref(it->second);
    }
    return entry;
  }
  // Each clock gate: its switch, or its endpoint and zone; the idle and wake terms behind its
  // enable; its registers.
  void clock_gates(Json &network, Json &semantics) const {
    for (auto it = h.bindings.lower_bound("gate/");
         it != h.bindings.end() && it->first.starts_with("gate/"); ++it) {
      if (!it->first.ends_with(".clock") ||
          it->second.index >= h.ir.emitted.value_or(h.ir.values.size()))
        continue;
      const auto stem = it->first.substr(0, it->first.size() - 6), object = stem.substr(5);
      const auto owner = gate_owner(object);
      Json record = {
          {"clock_domain", h.plan.clocked() ? h.plan.object_domains.at(owner) : p.domain.name},
          {"registers", std::ranges::count_if(h.ir.states, [&](const State &s) {
             return s.clock.index == it->second.index;
           })}};
      if (graph_scoped(owner)) {
        const auto scope = owner.substr(0, owner.find('/') + 1);
        record["switch"] = scope + h.plan.node(owner.substr(scope.size())).name;
      } else {
        record[owner.starts_with("source/") ? "initiator" : "target"] =
            owner.substr(owner.find('/') + 1);
        record["zone"] = owner == object ? "transport" : "protocol";
        if (const auto gates = p.endpoint_gating(owner)) {
          record["zones"] = gates->single_gate ? Json::array({"protocol", "transport"})
                                               : Json::array({record["zone"]});
          if (gates->single_gate)
            record["zone"] = "shared";
        }
      }
      for (const auto *key : {"enable", "idle", "wake", "remaining"})
        record[key] = value_ref(h.bindings.at(stem + "." + key));
      network["clock_gates"].push_back(std::move(record));
    }
    const auto endpoints = [&](const auto &list, const std::string &kind) {
      for (const auto &e : list)
        if (const auto &gates = e.clock_gating) {
          if (!network.contains("clock_gates"))
            network["clock_gates"] = Json::array();
          const auto count = std::ranges::count_if(network["clock_gates"], [&](const auto &g) {
            return g.contains(kind) && g[kind] == e.name;
          });
          const Json settings = {{"protocol", gates->protocol},
                                 {"transport", gates->transport},
                                 {"single_gate", gates->single_gate}};
          auto &record = network["endpoint_clock_gating"][kind][e.name];
          record = settings;
          record["gate_count"] = count;
          record["protocol_clock"] = gates->protocol ? "gated" : "domain";
          record["transport_clock"] = gates->transport ? "gated" : "domain";
          if (*gates != EndpointClockGates{})
            semantics["endpoint_clock_gating"][kind][e.name] = settings;
        }
    };
    endpoints(p.sources, "initiator");
    endpoints(p.targets, "target");
  }
  // Each cell's binding (none: behavioral) and the path of every library cell instance below the
  // module, or of every wrapper instance of an unbound cell.
  void cells(Json &map) const {
    const auto &g = p.cells.clock_gate;
    const auto &s = p.cells.synchronizer;
    auto ties = [](const std::map<std::string, bool> &tie) {
      Json out = Json::object();
      for (const auto &[pin, value] : tie)
        out[pin] = value ? 1 : 0;
      return out;
    };
    Json gate = g ? Json{{"module", g->module},
                         {"clock", g->clock},
                         {"enable", g->enable},
                         {"output", g->output},
                         {"tie", ties(g->tie)}}
                  : Json::object();
    if (g && g->test)
      gate["test"] = *g->test;
    Json sync = s ? Json{{"module", s->module},
                         {"stages", s->stages},
                         {"clock", s->clock},
                         {"data", s->data},
                         {"reset", s->reset},
                         {"output", s->output},
                         {"reset_active", s->reset_active_low ? "low" : "high"},
                         {"tie", ties(s->tie)}}
                  : Json::object();
    gate["instances"] = sync["instances"] = Json::array();
    for (std::size_t i = 0; i < h.ir.emitted.value_or(h.ir.values.size()); ++i)
      if (h.ir.values[i].op == Op::ClockGate)
        gate["instances"].push_back("nl_internal_v" + decimal(i) + "_gate" + (g ? "/u_cell" : ""));
    const bool chained = s && s->stages == 1;
    for (const auto &c : synchronizer_chains(h.ir))
      for (unsigned b = 0; b < c.width; ++b)
        for (unsigned k = 0; k < (chained ? c.stages : 1); ++k)
          sync["instances"].push_back(c.instance(b) + (chained
                                                           ? "/u_stage[" + decimal(k) + "].u_cell"
                                                       : s ? "/u_cell"
                                                           : ""));
    map["cells"] = {{"clock_gate", gate}, {"synchronizer", sync}};
  }
  void clocked_network(Json &network) const {
    const auto clock_of = [&](ValueId id) {
      return h.ir.ports.at(h.ir.values.at(root_clock(h.ir, id).index).input_port.index).name;
    };
    for (std::size_t i = 0; i < h.plan.graph.resources.size(); ++i) {
      network["resources"][i]["clock_domain"] = h.plan.graph.resources[i].domain;
      network["resources"][i]["capacity"] = h.plan.graph.resources[i].capacity;
    }
    for (std::size_t i = 0; i < h.storage.size(); ++i)
      network["storage"][i]["clock"] = clock_of(h.storage[i].clock);
    for (std::size_t i = 0; const auto &adapter : h.plan.adapters())
      network["adapters"][i++]["clock_domain"] = adapter.domain;
    auto &cdc = network["cdc"];
    cdc = {{"objects", h.plan.object_domains},
           {"cuts", Json::array()},
           {"registers", Json::array()},
           {"synchronizer_stages", Json::array()},
           {"physical_status", "OPEN"}};
    for (const auto &cut : h.plan.cuts)
      cdc["cuts"].push_back(crossing_record(cut));
    // A synchronizer stage is register k of its chain's synchronizer instances.
    std::map<std::size_t, Json> synchronized;
    for (const auto &c : synchronizer_chains(h.ir)) {
      Json instances = Json::array();
      for (unsigned b = 0; b < c.width; ++b)
        instances.push_back(c.instance(b));
      for (auto [k, i] = std::pair{c.stages, c.tail}; k-- > 0;
           i = h.ir.states[h.ir.values[i].state.index].next.index)
        synchronized[i] = {{"instances", instances}, {"stage", k}};
    }
    // Logic kept only for observation (an inherited level register no arbiter reads) is not
    // emitted.
    const auto emitted = h.ir.emitted.value_or(h.ir.values.size());
    for (const auto &state : h.ir.states) {
      if (state.output.index >= emitted)
        continue;
      Json record = {{"value", value_ref(state.output)}, {"next", value_ref(state.next)}};
      if (const auto sync = synchronized.find(state.output.index); sync != synchronized.end())
        record["synchronizer"] = sync->second;
      else
        record["rtl"] = "nl_internal_v" + decimal(state.output.index);
      record.update({{"width", h.ir.values.at(state.output.index).width},
                     {"clock", clock_of(state.clock)},
                     {"async_reset", state.reset.has_value() && !h.ir.synchronous_reset}});
      if (state.reset)
        record["reset"] = {{"signal", value_ref(state.reset->signal)},
                           {"value", state.reset->value}};
      cdc["registers"].push_back(std::move(record));
    }
    for (auto stage : h.ir.synchronizer_stages)
      if (stage.index < emitted)
        cdc["synchronizer_stages"].push_back(value_ref(stage));
  }
  void crossing_depth_source(Json &record, const ClockCut &cut, CrossingDepthSource source) const {
    static const char *const depth_sources[] = {"formula", "fallback", "explicit"};
    record["depth_source"] = depth_sources[static_cast<int>(source)];
    if (source != CrossingDepthSource::Fallback)
      return;
    const auto &domains = h.plan.domains;
    const auto from = std::ranges::find(domains, cut.from_domain, &DomainPlan::name);
    const auto to = std::ranges::find(domains, cut.to_domain, &DomainPlan::name);
    if (from->effective_period_ps.has_value() != to->effective_period_ps.has_value())
      record["unknown_period_domain"] = from->effective_period_ps ? to->name : from->name;
  }
  // One crossing FIFO with the physical obligations it leaves open.
  Json crossing_record(const ClockCut &cut) const {
    if (const auto *log = std::get_if<RelatedLogCut>(&cut.options))
      return related_log_record(cut, *log);
    if (!std::holds_alternative<AsyncClockCut>(cut.options))
      return related_crossing_record(cut);
    const auto &options = std::get<AsyncClockCut>(cut.options);
    const auto store = std::ranges::find(h.storage, cut.name, &CrossStorageBinding::resource);
    const auto receive =
        std::ranges::find(h.storage, cut.name + "/receive", &CrossStorageBinding::resource);
    const auto ref = [&](const std::string &binding) { return value_ref(h.bindings.at(binding)); };
    const auto depth = options.depth.depth;
    const std::span<const ValueId> slots(store->payload);
    // Slots are stored field-major: depth slots of field 0, then field 1.
    Json fields = Json::array();
    for (std::size_t i = 0; i < cut.fields.size(); ++i)
      fields.push_back({{"name", cut.fields[i].first},
                        {"width", cut.fields[i].second},
                        {"storage", value_refs(slots.subspan(i * depth, depth))},
                        {"received", value_ref(receive->payload.at(i))},
                        {"input", ref(cut.name + "/input.field" + decimal(i))},
                        {"output", ref(cut.name + "/output.field" + decimal(i))}});
    // Control layout: sender {write_index, write_count, read_count_sync...};
    // receiver {read_index, read_count, out_valid, write_count_sync...}; each side then
    // {announce, on, wait, announce_sync..., acknowledge_sync...} with the reset handshake.
    const std::size_t n = options.synchronizer_stages;
    const std::span<const ValueId> sender(store->control), receiver(receive->control);
    const auto read_sync = sender.subspan(2, n), write_sync = receiver.subspan(3, n);
    Json obligations = Json::array({{{"kind", "gray_count_skew"},
                                     {"source", value_ref(store->control.at(1))},
                                     {"destination", value_ref(write_sync.front())},
                                     {"bound", "bit_to_bit_skew_below_both_clock_periods"}},
                                    {{"kind", "gray_count_skew"},
                                     {"source", value_ref(receive->control.at(1))},
                                     {"destination", value_ref(read_sync.front())},
                                     {"bound", "bit_to_bit_skew_below_both_clock_periods"}},
                                    {{"kind", "slot_read_max_delay"},
                                     {"sources", value_refs(store->payload)},
                                     {"destinations", value_refs(receive->payload)},
                                     {"bound", "below_write_count_synchronization_latency"}}});
    Json record = {{"name", cut.name},
                   {"segment", cut.segment},
                   {"from_domain", cut.from_domain},
                   {"to_domain", cut.to_domain},
                   {"depth", depth},
                   {"count_bits", options.count_bits},
                   {"index_bits", options.index_bits},
                   {"synchronizer_stages", options.synchronizer_stages},
                   {"fields", fields},
                   {"write_index", value_ref(store->control.at(0))},
                   {"write_count", value_ref(store->control.at(1))},
                   {"read_count_sync", value_refs(read_sync)},
                   {"read_index", value_ref(receive->control.at(0))},
                   {"read_count", value_ref(receive->control.at(1))},
                   {"receive_valid", value_ref(receive->control.at(2))},
                   {"write_count_sync", value_refs(write_sync)},
                   {"write", value_ref(store->acquire)},
                   {"read", value_ref(store->release)},
                   {"obligations", obligations}};
    // With no downstream consumer the entire level path can be probe-only.
    const auto prefix = "inherited_level/" + cut.name + "/";
    if (const auto send = h.bindings.find(prefix + "send");
        send != h.bindings.end() &&
        send->second.index < h.ir.emitted.value_or(h.ir.values.size())) {
      auto &level = record["inherited_level"];
      level["send"] = value_ref(send->second);
      for (unsigned i = 0; i < n; ++i)
        level["sync"].push_back(ref(prefix + "sync" + decimal(i)));
      for (unsigned i = 0; i < depth; ++i)
        level["slots"].push_back(ref(prefix + "slot" + decimal(i)));
      record["obligations"].push_back({{"kind", "inherited_level_max_delay"},
                                       {"source", level["send"]},
                                       {"destination", level["sync"][0]},
                                       {"bound", "smaller_clock_period"}});
      record["obligations"].push_back({{"kind", "inherited_level_slot_max_delay"},
                                       {"sources", level["slots"]},
                                       {"to_domain", cut.to_domain},
                                       {"bound", "below_write_count_synchronization_latency"}});
    }

    crossing_depth_source(record, cut, options.depth.source);
    for (const std::string end : {"input", "output"})
      for (const std::string signal : {"valid", "ready"})
        record[end + "_" + signal] = ref(cut.name + "/" + end + "." + signal);
    if (!options.reset_handshake)
      return record;
    const auto handshake = [&](std::span<const ValueId> side) {
      return Json{{"announce", value_ref(side[0])},
                  {"on", value_ref(side[1])},
                  {"wait", value_ref(side[2])},
                  {"announce_sync", value_refs(side.subspan(3, n))},
                  {"acknowledge_sync", value_refs(side.subspan(3 + n, n))}};
    };
    record["reset_handshake"] = true;
    record["obligations"].push_back(
        {{"kind", "one_side_reset_hold"},
         {"bound", "reset_alone_held_" + decimal(n + 2) + "_cycles_of_the_other_side_clock"}});
    record["handshake"] = {{"sender", handshake(sender.subspan(2 + n))},
                           {"receiver", handshake(receiver.subspan(3 + n))}};
    return record;
  }
  Json related_log_paths(const ClockCut &cut, const RelatedLogCut &log) const {
    const auto &ir = h.ir;
    const auto clock = [&](const std::string &domain) {
      return h.bindings.at("domain/" + domain + ".clock");
    };
    const auto from = clock(cut.from_domain), to = clock(cut.to_domain);
    const std::set clocks{from.index, to.index, root_clock(ir, from).index};
    std::set<std::size_t> domains = clocks;
    for (const auto &d : h.plan.domains)
      domains.insert(clock(d.name).index);
    const auto domain_clock = [&](ValueId id) {
      while (!domains.contains(id.index) && ir.values[id.index].op == Op::ClockGate)
        id = ir.values[id.index].operands[0];
      return id.index;
    };

    const auto probe = log.probe_scope();
    const auto started = "observe/" + log.log + "/logger.probe_started";
    std::set<std::size_t> probes;
    for (auto it = h.bindings.lower_bound(probe);
         it != h.bindings.end() && it->first.starts_with(probe); ++it)
      probes.insert(it->second.index);
    if (const auto it = h.bindings.find(started); it != h.bindings.end())
      probes.insert(it->second.index);

    // Group destinations only when their pin kind and source sets agree.
    using Sources = std::set<std::size_t>;
    using Ports = std::set<std::string>;
    std::map<std::tuple<bool, Sources, Ports>, std::vector<ValueId>> groups;
    for (const auto &state : ir.states) {
      const auto receive = domain_clock(state.clock);
      if (state.output.index >= ir.emitted.value_or(ir.values.size()) || !clocks.contains(receive))
        continue;
      const bool is_probe = probes.contains(state.output.index);
      const auto collect = [&](ValueId cone, bool async_reset, bool include_local) {
        Sources sources;
        Ports ports;
        walk_cone(
            ir, cone,
            [&](ValueId source) {
              const auto launch =
                  domain_clock(ir.states[ir.values[source.index].state.index].clock);
              if (include_local || (launch != receive && clocks.contains(launch)))
                sources.insert(source.index);
            },
            [&](ValueId input) {
              if (include_local)
                ports.insert(ir.ports[ir.values[input.index].input_port.index].name);
            });
        if (!sources.empty() || !ports.empty())
          groups[{async_reset, std::move(sources), std::move(ports)}].push_back(state.output);
      };
      collect(state.next, false, is_probe);
      if (state.reset)
        collect(state.reset->signal, !ir.synchronous_reset, false);
    }
    Json paths = Json::array();
    for (const auto &[key, destinations] : groups) {
      const auto &[async_reset, sources, ports] = key;
      Json refs = Json::array();
      std::ranges::transform(sources, std::back_inserter(refs),
                             [&](std::size_t id) { return value_ref(ValueId{id}); });
      paths.push_back({{"pin", async_reset ? "async_reset" : "data"},
                       {"sources", std::move(refs)},
                       {"input_ports", ports},
                       {"destinations", value_refs(destinations)}});
    }
    return paths;
  }
  Json related_log_record(const ClockCut &cut, const RelatedLogCut &log) const {
    const auto scope = "observe/" + log.log + "/";
    Json fields = Json::array();
    for (const auto &[field, width] : cut.fields)
      fields.push_back({{"name", field}, {"width", width}});
    const auto signal = [&](const std::string &key) { return value_ref(h.bindings.at(key)); };
    return {{"name", cut.name},
            {"segment", cut.segment},
            {"kind", "related_log"},
            {"from_domain", cut.from_domain},
            {"to_domain", cut.to_domain},
            {"probe", log.probe},
            {"event", signal(scope + "event" + decimal(log.probe) + ".event")},
            {"reset", signal("domain/" + cut.to_domain + ".reset")},
            {"target_reset", signal("domain/" + cut.from_domain + ".reset")},
            {"fields", fields},
            {"paths", related_log_paths(cut, log)}};
  }
  Json related_crossing_record(const ClockCut &cut) const {
    const auto store = std::ranges::find(h.storage, cut.name, &CrossStorageBinding::resource);
    const auto receive =
        std::ranges::find(h.storage, cut.name + "/receive", &CrossStorageBinding::resource);
    const auto ref = [&](const std::string &binding) { return value_ref(h.bindings.at(binding)); };
    const bool edge_aligned = std::holds_alternative<EdgeAlignedCut>(cut.options);
    const auto depth = edge_aligned ? 0U : std::get<RelatedClockCut>(cut.options).depth.depth;
    const std::span<const ValueId> slots(store->payload);
    Json fields = Json::array();
    for (std::size_t i = 0; i < cut.fields.size(); ++i) {
      Json field = {{"name", cut.fields[i].first},
                    {"width", cut.fields[i].second},
                    {"storage", value_refs(slots.subspan(i * depth, depth))},
                    {"input", ref(cut.name + "/input.field" + decimal(i))},
                    {"output", ref(cut.name + "/output.field" + decimal(i))}};
      fields.push_back(std::move(field));
    }
    Json record = {{"name", cut.name},
                   {"segment", cut.segment},
                   {"kind", edge_aligned ? "edge_aligned" : "related"},
                   {"from_domain", cut.from_domain},
                   {"to_domain", cut.to_domain},
                   {"depth", depth},
                   {"fields", fields},
                   {"write", value_ref(store->acquire)},
                   {"read", value_ref(store->release)},
                   {"obligations", Json::array({{{"kind", "related_clock_data_path"},
                                                 {"sources", value_refs(store->payload)},
                                                 {"destinations", value_refs(receive->payload)},
                                                 {"bound", "common_root_static_edge_timing"}}})}};
    for (const std::string end : {"input", "output"})
      for (const std::string signal : {"valid", "ready"})
        record[end + "_" + signal] = ref(cut.name + "/" + end + "." + signal);
    if (edge_aligned) {
      const auto &options = std::get<EdgeAlignedCut>(cut.options);
      record["slow_pipeline"] = options.slow_pipeline;
      record["slow_from_sender"] = options.slow_from_sender;
      if (options.slow_from_sender || !options.slow_pipeline)
        record["admission_open"] = ref(cut.name + "/admission_open");
      const auto first = 0U;
      if (store->payload.size() > first)
        record["slow_pipeline_storage"] = value_refs(std::span(store->payload).subspan(first));
      if (!receive->payload.empty())
        record["slow_pipeline_storage"] = value_refs(receive->payload);
    } else {
      const auto &options = std::get<RelatedClockCut>(cut.options);
      crossing_depth_source(record, cut, options.depth.source);
      if (options.depth.source == CrossingDepthSource::Fallback)
        record["full_rate_min_clock_ratio"] = 2;
      record["count_bits"] = options.count_bits;
      record["index_bits"] = options.index_bits;
      record["fast"] = options.fast;
      record["counter_return_isolation"] = options.fast ? "direct_related" : "local_register";
      record["write_index"] = value_ref(store->control.at(0));
      record["write_count"] = value_ref(store->control.at(1));
      record["read_index"] = value_ref(receive->control.at(0));
      record["read_count"] = value_ref(receive->control.at(1));
      record["receive_valid"] = ref(cut.name + "/output.valid");
      record["read_count_return"] = ref(cut.name + "/read_count_return");
      record["write_count_return"] = ref(cut.name + "/write_count_return");
      if (options.fast)
        record["obligations"].push_back(
            {{"kind", "fast_related_counter_return"}, {"bound", "related_clock_fast_paths_timed"}});
    }
    return record;
  }
  // A swappable cell model file instantiated by the module (the clock gate) joins the sources.
  // The netlist text, when requested, follows the cell files in the bundle.
  ArtifactSet artifacts(const Json &map, bool netlist, const std::optional<Json> &refinement,
                        bool verify_manifest) const {
    const auto &top = h.ir.name;
    const auto rtl = top + ".v", mapping = top + ".map.json", manifest = top + ".bundle.json",
               dependency = top + ".dependency.json";
    // The map holds the effective definition used by both output records.
    Json bundle = {{"format_version", 1},
                   {"generator", "NocLoom"},
                   {"version", version()},
                   {"definition", map.at("definition")},
                   {"language", "verilog_2001"},
                   {"top", top},
                   {"files",
                    {{{"path", rtl}, {"role", "rtl"}},
                     {{"path", mapping}, {"role", "interface_map"}},
                     {{"path", dependency}, {"role", "dependency_graph"}},
                     {{"path", manifest}, {"role", "manifest"}}}},
                   {"synthesis_sources", {rtl}},
                   {"simulation_sources", {rtl}}};
    ArtifactSet out{{rtl, emit_verilog(h.ir)}, {mapping, map.dump(2) + "\n"}};
    out.push_back({dependency, dependency_graph_json(p.dependency, p.dependency_report, top,
                                                     "NocLoom", fnv1a64(out[0].text),
                                                     fnv1a64(map.at("definition").dump()))});
    // Cell wrappers precede the module in the sources; bound library cell models stay out.
    for (const auto &cell : generated_cells) {
      const bool bound = cell.path == std::string(cell_modules[0]) + ".v"
                             ? p.cells.clock_gate.has_value()
                             : p.cells.synchronizer.has_value();
      bundle["files"].push_back({{"path", cell.path},
                                 {"role", cell.library ? "library_cell_model"
                                          : bound      ? "cell_wrapper"
                                                       : "cell_model"}});
      if (cell.library)
        bundle["library_cell_models"].push_back(cell.path);
      for (const auto *key : {"synthesis_sources", "simulation_sources"})
        if (!cell.library)
          bundle[key].insert(bundle[key].end() - 1, cell.path);
      out.push_back({cell.path, cell.text});
    }
    if (netlist) {
      bundle["files"].push_back({{"path", top + ".netlist.txt"}, {"role", "netlist"}});
      out.push_back({top + ".netlist.txt", emit_netlist(h.ir)});
    }
    if (verify_manifest) {
      const auto path = top + ".verify_manifest.json";
      bundle["files"].push_back({{"path", path}, {"role", "verify_manifest"}});
      out.push_back({path, emit_verify_manifest(h)});
    }
    if (refinement) {
      const auto path = top + ".refinement.json";
      bundle["files"].push_back({{"path", path}, {"role", "refinement_map"}});
      out.push_back({path, refinement->dump(2) + "\n"});
    }
    out.push_back({manifest, bundle.dump(2) + "\n"});
    std::ranges::sort(out, {}, &Artifact::path);
    return license_output_json(std::move(out));
  }
};
} // namespace

Status check_axi4_network(const NetworkPlan &p, const Definition &definition,
                          const GenerationOptions &options) {
  if (options.refinement)
    if (auto status = check_read_refinement_scope(p); !status)
      return status;
  auto lowered = lower_axi4_exchange_composition(p, options.register_reset, options.refinement);
  if (!lowered)
    return Status::failure(lowered.diagnostics());
  auto map = MapWriter(p, lowered.value()).checked_map();
  if (!map)
    return Status::failure(map.diagnostics());
  if (options.refinement)
    if (auto refinement = read_refinement_map(lowered.value()); !refinement)
      return Status::failure(refinement.diagnostics());
  return process_optional_outputs(definition, options, map.value());
}

Result<ArtifactSet> emit_axi4_network(const NetworkPlan &p, RegisterReset register_reset,
                                      Json *output_map, bool netlist, bool refinement,
                                      bool verify_manifest) {
  if (refinement)
    if (auto status = check_read_refinement_scope(p); !status)
      return Result<ArtifactSet>::failure(status.diagnostics());
  auto lowered = lower_axi4_exchange_composition(p, register_reset, refinement);
  if (!lowered)
    return Result<ArtifactSet>::failure(lowered.diagnostics());
  return MapWriter(p, lowered.value()).run(output_map, netlist, refinement, verify_manifest);
}
} // namespace nocloom::detail
