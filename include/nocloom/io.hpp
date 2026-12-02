#pragma once
#include "nocloom/config.hpp"
#include "nocloom/generation.hpp"
#include <filesystem>

namespace nocloom::io {
struct WriteReport {
  std::vector<std::string> written_paths;
};
Result<ParsedDefinition> load_definition(const std::filesystem::path &path);
// Timing results in the text format of docs/timing-results.md.
Result<config::ParsedTimingResults> load_timing_results(const std::filesystem::path &path);
// A static timing report in one analysis mode, with the unit of its times.
Result<TimingReport> load_timing_report(const std::filesystem::path &path, std::string_view mode,
                                        config::TimeUnit unit);
// A traffic matrix in YAML, from a .yaml or .yml file.
Result<config::ParsedTraffic> load_traffic(const std::filesystem::path &path);
// Writes the artifacts into a new directory and replaces no file. Artifacts whose paths differ
// only in ASCII letter case need a directory that keeps them apart: the parent of the new
// directory is tested first, and NCL_IO_CASE reports a directory that holds such names as one file,
// before any file is written, or at the twin when the test cannot tell.
Result<WriteReport> write_artifacts(const ArtifactSet &artifacts,
                                    const std::filesystem::path &output_directory);
// The same for the artifacts of a parsed definition: NCL_IO_CASE then has the field that gives
// the files their names and its place in the definition.
Result<WriteReport> write_artifacts(const ArtifactSet &artifacts,
                                    const std::filesystem::path &output_directory,
                                    const ParsedDefinition &source);
} // namespace nocloom::io
