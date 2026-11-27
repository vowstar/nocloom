#pragma once
#include "nocloom/generation.hpp"
#include "path_report.hpp"
#include <map>
#include <nlohmann/json_fwd.hpp>
#include <set>
#include <string>
#include <string_view>
#include <vector>

// Timing results in the path report and the stage planner (docs/timing-results.md).
//
// The results of a hardware link name its configured link and what it carries: both directions,
// or the writes or the reads of separate paths. A span or crossing delay of the results replaces
// the estimate of the same field. A path row names two points of its link: stages, or an end. Its
// worst setup slack over the modes gives the delay that the link has on the path: the bound of
// the path minus that slack, where the bound is the period for a path inside the link and the
// link allowance for a path through an end. A row between two points of the plan (ends, pipes, the
// crossing) is a path of the plan: the delay, less the pipe delays and the measured spans, is
// divided among the estimates of its spans in their proportion, so the path has the measured
// slack in the plan. A row with a point in an adapter covers a part of a plan path and only raises
// the spans that no plan path set.
namespace nocloom::detail {
inline const std::string sender_end = "sender_end", receiver_end = "receiver_end";

enum class DelaySource : std::uint8_t { Estimate, Measured, Scaled };
// One delay of a link after its results: the span by its chain name, the estimate and the value
// the plan uses.
struct AppliedDelay {
  std::string span;
  TimingSignal signal = TimingSignal::Forward;
  MaybePs estimate = std::nullopt, value = std::nullopt;
  DelaySource source = DelaySource::Estimate;
};
struct AppliedDelays {
  // The link_timing entry of the link, or an empty one, with the measured and scaled delays.
  LinkDelays delays;
  // The spans of the entry that link_timing has; later spans come from the results alone.
  std::size_t estimated_spans = 0;
  std::vector<AppliedDelay> rows;
};
// What a hardware link carries, as the results name it.
LinkCarries carries_of(const LinkPlan &link);
// The results of a hardware link, or null.
const LinkResults *results_of(const TimingResults *results, const LinkPlan &link);
// The delays of a link with its results applied to its estimates.
AppliedDelays apply_results(const NetworkPlan &plan, const Definition &definition,
                            const LinkPlan &link, const LinkDelays *estimate,
                            const LinkResults &results, std::string_view field);
// The chain of a link from applied delays, on a plan that has the same stages or more pipes.
Chain applied_chain(const NetworkPlan &plan, const Definition &definition, const LinkPlan &link,
                    const AppliedDelays &applied, std::string_view field);
// The chain item of each stage of a link, by stage name.
std::map<std::string, int> stage_items(const Chain &chain, const LinkPlan &link);
// The problems of results against the plan and the RTL fingerprint of its design, at fields
// under timing_results (NCL_TIMING_RESULT, NCL_TIMING_RESULT_DESIGN).
std::vector<Diagnostic> check_timing_results(const NetworkPlan &plan, const TimingResults &results,
                                             std::string_view fingerprint);
// The names of a generated design that a timing report can show: each name nl_internal_v<number>
// of its RTL by its number, with the resource of the register that owns it (empty for none), and
// the ports.
struct DesignNames {
  std::map<std::uint64_t, std::string> registers;
  std::set<std::string> ports;
};
// The register cells in timing reports whose name nl_internal_v<number> the RTL of the design does
// not have: the first cell in report order and the number of such names.
struct ForeignRegisters {
  std::string first;
  std::size_t count = 0;
};
// The results that timing reports give for the switch links of a plan. A reported path is placed
// on each hardware link that one of its registers is in, and on each link that every route
// between its two registers takes.
TimingResults place_timing_reports(const NetworkPlan &plan, const DesignNames &known,
                                   const std::vector<TimingReport> &reports, std::string design,
                                   ForeignRegisters &foreign);
// The names of the design in generated artifacts and their map.
DesignNames design_names(const ArtifactSet &artifacts, const nlohmann::json &map);
// The RTL fingerprint that the dependency file of generated artifacts states.
std::string rtl_fingerprint(const ArtifactSet &artifacts);
// The problems of the timing results of the options against the plan and its RTL. Generates the
// RTL when the caller has no artifacts.
Status check_results(const NetworkPlan &plan, const GenerationOptions &options,
                     const ArtifactSet *artifacts = nullptr);
} // namespace nocloom::detail
