#pragma once
#include "nocloom/definition.hpp"
#include "nocloom/traffic.hpp"
#include <string_view>

namespace nocloom::config {
inline constexpr std::size_t max_input_mib = 32;
inline constexpr std::size_t max_input_bytes = max_input_mib * 1024 * 1024;
inline constexpr std::size_t max_depth = 32;
inline constexpr std::size_t max_nodes = 4 * 1024 * 1024;
Result<ParsedDefinition> parse(std::string_view text, std::string_view source_label = {});

// Timing results in the text format of docs/timing-results.md, with the place of each field for
// the diagnostics of a later check against a plan. Every problem of the text is reported with its
// line and column (NCL_TIMING_RESULT).
struct ParsedTimingResults {
  TimingResults results;
  SourceMap sources;
};
Result<ParsedTimingResults> parse_timing_results(std::string_view text,
                                                 std::string_view source_label = {});
// The paths of a static timing report: every block from a Startpoint line to its slack line, as
// OpenSTA report_checks prints it in a full format. The report states no unit, so the caller
// names the unit of its times. A slack rounds down to whole ps. Text outside a block fails with
// its line (NCL_TIMING_RESULT).
inline constexpr std::size_t max_report_mib = 1024;
inline constexpr std::size_t max_report_bytes = max_report_mib * 1024 * 1024;
enum class TimeUnit { Ps, Ns };
Result<TimingReport> parse_timing_report(std::string_view text, std::string_view mode,
                                         TimeUnit unit, std::string_view source_label = {});

// A traffic matrix in YAML (TrafficMatrix), with the place of each field for the
// diagnostics of link_loads. The parser checks the form of the text: a rate without a byte or
// transaction unit fails with NCL_TRAFFIC_UNIT, a number beyond its size with NCL_TRAFFIC_RANGE
// and a cache stage without fill_bytes with NCL_TRAFFIC_CACHE.
struct ParsedTraffic {
  TrafficMatrix matrix;
  SourceMap sources;
};
Result<ParsedTraffic> parse_traffic(std::string_view text, std::string_view source_label = {});
} // namespace nocloom::config
