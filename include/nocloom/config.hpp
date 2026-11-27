#pragma once
#include "nocloom/definition.hpp"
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
} // namespace nocloom::config
