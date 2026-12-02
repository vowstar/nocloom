#pragma once

#include "nocloom/definition.hpp"
#include <memory>
#include <string_view>

namespace nocloom {
struct Artifact {
  std::string path;
  std::string text;
  bool operator==(const Artifact &) const = default;
};
using ArtifactSet = std::vector<Artifact>;
namespace detail {
struct NetworkPlan;
}
struct TrafficMatrix;
struct LoadReport;

// An immutable snapshot. Creating a plan validates and normalizes the complete definition.
class Plan {
public:
  Plan(const Plan &) = default;
  Plan(Plan &&) noexcept = default;
  Plan &operator=(const Plan &) = default;
  Plan &operator=(Plan &&) noexcept = default;

private:
  Plan(std::shared_ptr<const detail::NetworkPlan> data, const Definition &definition)
      : data_(std::move(data)), definition_(std::make_shared<const Definition>(definition)) {}
  std::shared_ptr<const detail::NetworkPlan> data_;
  std::shared_ptr<const Definition> definition_;
  friend Result<Plan> make_plan(const Definition &, const SourceMap *, const ValidationOptions &);
  friend Result<ArtifactSet> emit(const Plan &, const GenerationOptions &);
  friend Status validate(const Definition &, const GenerationOptions &, const SourceMap *);
  friend Result<Definition> plan_link_stages(const Plan &, const SourceMap *);
  friend Result<Definition> plan_link_stages(const Plan &, const GenerationOptions &,
                                             const SourceMap *);
  friend Result<TimingResults> timing_results(const Plan &, const std::vector<TimingReport> &,
                                              std::string_view, const GenerationOptions &);
  friend Result<LoadReport> link_loads(const Plan &, const TrafficMatrix &, const SourceMap *);
};

std::string_view version() noexcept;
// Source locations affect diagnostics only. They never enter generated artifacts.
Result<Plan> make_plan(const Definition &definition, const SourceMap *sources = nullptr,
                       const ValidationOptions &validation = {});
// Checks the definition, composed hardware, map and requested outputs without returning artifacts.
Status validate(const Definition &definition, const GenerationOptions &options = {},
                const SourceMap *sources = nullptr);
// These functions perform no file I/O and have no console side effects.
Result<ArtifactSet> emit(const Plan &plan, const GenerationOptions &options = {});
Result<ArtifactSet> generate(const Definition &definition, const GenerationOptions &options = {},
                             const SourceMap *sources = nullptr);
// Adds the optional address table to a generated artifact set: <module>.address_table.json and
// <module>.address_table.csv list each initiator's routing windows (base, size, target, local
// base, access, exclusive support, default target), read from the map alone. The bundle lists both
// files with role address_table; every other artifact keeps its bytes. Fails without exactly one
// map and bundle, or when the set already has an address table.
Result<ArtifactSet> add_address_table(ArtifactSet artifacts);
// The stage lists that meet the limits of the plan's Definition::link_timing
// (docs/path-report.md): the definition with them added to its switch links. Each link with
// delays takes the fewest pipe cycles, then the fewest pipe bits, then the largest slack; the
// added pipes follow the pipes a position already has. The result has been planned again and
// checked to give the claimed paths. Fails with a diagnostic at each limit that no stage
// placement meets (NCL_STAGE_PLAN_UNMET) and at each estimate a planned link lacks
// (NCL_STAGE_PLAN_UNKNOWN).
Result<Definition> plan_link_stages(const Plan &plan, const SourceMap *sources = nullptr);
// The same plan with GenerationOptions::timing_results in place of the estimates
// (docs/timing-results.md). The results are checked first: results of another design fail with
// NCL_TIMING_RESULT_DESIGN, any other problem with NCL_TIMING_RESULT. The options also give the
// register reset style of the measured RTL.
Result<Definition> plan_link_stages(const Plan &plan, const GenerationOptions &options,
                                    const SourceMap *sources = nullptr);
// The timing results that static timing reports give for the switch links of the plan. `design`
// is the fingerprints.rtl value of the design that the reports measured, and it must be the
// design that the plan generates with these options. A register name nl_internal_v<number> whose
// number no name of this RTL has shows a report of another design, and fails like another
// fingerprint (NCL_TIMING_RESULT_DESIGN). Each reported path is placed by its two register cells.
// The worst setup and hold slack of each hardware link, mode and pair of points is kept.
Result<TimingResults> timing_results(const Plan &plan, const std::vector<TimingReport> &reports,
                                     std::string_view design,
                                     const GenerationOptions &options = {});
} // namespace nocloom
