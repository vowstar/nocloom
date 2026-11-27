// The text adapters of timing results (docs/timing-results.md): the results format of the
// project and the path blocks that a static timing tool prints.
#include "nocloom/config.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

namespace nocloom::config {
namespace {
constexpr std::int64_t most_ps = 1000000000;
struct Token {
  std::string_view text;
  unsigned column = 0;
};
// The blank-separated tokens of a line with their columns, from 1.
std::vector<Token> tokens(std::string_view line) {
  std::vector<Token> out;
  for (std::size_t i = 0; i < line.size();) {
    if (line[i] == ' ' || line[i] == '\t' || line[i] == '\r') {
      ++i;
      continue;
    }
    const auto end = std::min(line.find_first_of(" \t\r", i), line.size());
    out.push_back({line.substr(i, end - i), static_cast<unsigned>(i + 1)});
    i = end;
  }
  return out;
}
// The lines of a text without their terminators.
std::vector<std::string_view> lines(std::string_view text) {
  std::vector<std::string_view> out;
  while (!text.empty()) {
    const auto end = text.find('\n');
    out.push_back(text.substr(0, end));
    text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
  }
  return out;
}
bool name_token(std::string_view s) {
  const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); };
  return !s.empty() && s.size() <= 128 && (letter(s.front()) || s.front() == '_') &&
         std::ranges::all_of(
             s, [&](char c) { return letter(c) || c == '_' || (c >= '0' && c <= '9'); });
}
std::optional<std::int64_t> whole(std::string_view s) {
  std::int64_t value = 0;
  const auto digits = !s.empty() && s.front() == '-' ? s.substr(1) : s;
  if (digits.empty() || digits.find_first_not_of("0123456789") != std::string_view::npos ||
      (digits.size() > 1 && digits.front() == '0'))
    return std::nullopt;
  const auto done = std::from_chars(s.data(), s.data() + s.size(), value);
  if (done.ec != std::errc{} || value > most_ps || value < -most_ps)
    return std::nullopt;
  return value;
}

// The reader of the results format. It keeps every problem with its line and column.
class ResultsReader {
public:
  ResultsReader(std::string_view text, std::string_view label) : text_(text), label_(label) {}

  Result<ParsedTimingResults> run() {
    const auto all = lines(text_);
    for (line_ = 1; line_ <= all.size(); ++line_) {
      const auto row = tokens(all[line_ - 1]);
      if (row.empty() || row.front().text.front() == '#')
        continue;
      if (!header_) {
        header(row);
        continue;
      }
      statement(row);
    }
    line_ = static_cast<unsigned>(all.size()) + 1;
    const Token end{{}, 1};
    if (!header_)
      fail("timing_results", end, "The text must start with the line nocloom-timing-results 1");
    else if (!design_)
      fail("timing_results.design", end, "The results need a design line");
    else if (!unit_)
      fail("timing_results.unit", end, "The results need the line unit ps");
    if (!problems_.empty())
      return Result<ParsedTimingResults>::failure(std::move(problems_));
    return Result<ParsedTimingResults>::success(std::move(out_));
  }

private:
  void fail(const std::string &field, const Token &at, std::string message) {
    problems_.push_back({"NCL_TIMING_RESULT",
                         field,
                         std::move(message),
                         SourceLocation{label_, line_, at.column},
                         {}});
  }
  void note(const std::string &field, const Token &at) {
    out_.sources[field] = {label_, line_, at.column};
  }
  bool count(const std::vector<Token> &row, std::size_t size, const std::string &field,
             const char *shape) {
    if (row.size() == size)
      return true;
    fail(field, row.size() > size ? row[size] : row.front(), std::string("Expected ") + shape);
    return false;
  }
  void header(const std::vector<Token> &row) {
    header_ = true;
    if (row.size() != 2 || row[0].text != "nocloom-timing-results")
      fail("timing_results", row.front(),
           "The text must start with the line nocloom-timing-results 1");
    else if (row[1].text != "1")
      fail("timing_results", row[1], "Only format version 1 is known");
  }
  void statement(const std::vector<Token> &row) {
    const auto word = row.front().text;
    if (word == "design")
      design(row);
    else if (word == "unit")
      unit(row);
    else if (word == "mode")
      mode(row);
    else if (word == "link")
      link(row);
    else if (word == "span" || word == "crossing" || word == "path")
      link_row(row);
    else
      fail("timing_results", row.front(),
           "Unknown statement " + std::string(word) +
               ". Expected design, unit, mode, link, span, crossing or path");
  }
  void design(const std::vector<Token> &row) {
    const std::string field = "timing_results.design";
    if (!count(row, 2, field, "design <fingerprint>"))
      return;
    if (design_)
      return fail(field, row.front(), "The results name their design twice");
    design_ = true;
    out_.results.design = std::string(row[1].text);
    note(field, row[1]);
  }
  void unit(const std::vector<Token> &row) {
    const std::string field = "timing_results.unit";
    if (!count(row, 2, field, "unit ps"))
      return;
    if (unit_)
      return fail(field, row.front(), "The results state their unit twice");
    unit_ = true;
    if (row[1].text != "ps")
      fail(field, row[1], "Every time is a whole number of ps. Convert the values and write ps");
  }
  void mode(const std::vector<Token> &row) {
    const auto field = "timing_results.modes[" + std::to_string(out_.results.modes.size()) + "]";
    if (!count(row, 2, field, "mode <name>"))
      return;
    if (!name_token(row[1].text))
      return fail(field, row[1], "A mode name is an identifier of 1 to 128 characters");
    const std::string name(row[1].text);
    mode_ = name;
    if (std::ranges::find(out_.results.modes, name) == out_.results.modes.end()) {
      note(field, row[1]);
      out_.results.modes.push_back(name);
    }
  }
  void link(const std::vector<Token> &row) {
    const auto field = "timing_results.links[" + std::to_string(out_.results.links.size()) + "]";
    link_ = false;
    if (!count(row, 5, field, "link <request|response> <both|writes|reads> <from> <to>"))
      return;
    if (row[1].text != "request" && row[1].text != "response")
      return fail(field + ".graph", row[1], "Expected request or response");
    constexpr std::array<std::string_view, 3> carries{"both", "writes", "reads"};
    constexpr std::array kinds{LinkCarries::Both, LinkCarries::Writes, LinkCarries::Reads};
    const auto carried = std::ranges::find(carries, row[2].text);
    if (carried == carries.end())
      return fail(field + ".carries", row[2], "Expected both, writes or reads");
    note(field, row.front());
    note(field + ".carries", row[2]);
    out_.results.links.push_back(
        {row[1].text == "response" ? LinkGraph::Response : LinkGraph::Request,
         kinds.at(static_cast<std::size_t>(carried - carries.begin())),
         std::string(row[3].text),
         std::string(row[4].text),
         {},
         std::nullopt,
         {}});
    link_ = true;
  }
  // The name=value items of a row from token `first`: each key once, each value a whole number.
  template <std::size_t N>
  std::optional<std::array<std::optional<std::int64_t>, N>>
  values(const std::vector<Token> &row, std::size_t first, const std::string &field,
         const std::array<std::string_view, N> &keys, std::size_t delays) {
    std::array<std::optional<std::int64_t>, N> out;
    bool good = true;
    for (std::size_t i = first; i < row.size(); ++i) {
      const auto item = row[i].text;
      const auto equals = item.find('=');
      const auto key = item.substr(0, equals);
      const auto at = std::ranges::find(keys, key);
      if (equals == std::string_view::npos || at == keys.end()) {
        fail(field, row[i], "Unknown item " + std::string(item) + ". Expected " + list(keys));
        good = false;
        continue;
      }
      const auto k = static_cast<std::size_t>(at - keys.begin());
      const auto name = field + "." + std::string(key);
      const auto number = whole(item.substr(equals + 1));
      if (out[k])
        fail(name, row[i], "The row sets " + std::string(key) + " twice");
      else if (equals + 1 == item.size())
        fail(name, row[i], "The value is missing");
      else if (!number || (k < delays && *number < 0))
        fail(name, row[i],
             k < delays ? "A delay is a whole number from 0 to 1000000000 ps"
                        : "A slack is a whole number from -1000000000 to 1000000000 ps");
      else {
        out[k] = number;
        note(name, row[i]);
        continue;
      }
      good = false;
    }
    if (good && std::ranges::none_of(out, [](const auto &v) { return v.has_value(); })) {
      fail(field, row.front(), "The row has no value. Expected " + list(keys));
      good = false;
    }
    return good ? std::optional{out} : std::nullopt;
  }
  template <std::size_t N> static std::string list(const std::array<std::string_view, N> &keys) {
    std::string out;
    for (const auto key : keys)
      out += (out.empty() ? "" : ", ") + std::string(key) + "=<ps>";
    return out;
  }
  static std::optional<std::uint64_t> delay(const std::optional<std::int64_t> &v) {
    return v ? std::optional{static_cast<std::uint64_t>(*v)} : std::nullopt;
  }
  void link_row(const std::vector<Token> &row) {
    if (!link_)
      return fail("timing_results", row.front(),
                  "A " + std::string(row.front().text) + " row follows a link line");
    auto &l = out_.results.links.back();
    const auto at = "timing_results.links[" + std::to_string(out_.results.links.size() - 1) + "]";
    if (row.front().text == "span")
      span(row, l, at + ".spans[" + std::to_string(l.spans.size()) + "]");
    else if (row.front().text == "crossing")
      crossing(row, l, at + ".crossing");
    else
      path(row, l, at + ".paths[" + std::to_string(l.paths.size()) + "]");
  }
  void span(const std::vector<Token> &row, LinkResults &l, const std::string &field) {
    if (row.size() < 3)
      return fail(field, row.front(), "Expected span <sender|receiver> <word_bytes> <items>");
    const auto word = whole(row[2].text);
    if (row[1].text != "sender" && row[1].text != "receiver")
      return fail(field + ".side", row[1], "Expected sender or receiver");
    if (!word || *word <= 0)
      return fail(field + ".word_bytes", row[2], "Expected a word width in bytes");
    constexpr std::array<std::string_view, 3> keys{"forward_ps", "ready_ps", "turn_ps"};
    const auto v = values(row, 3, field, keys, 3);
    if (!v)
      return;
    note(field, row.front());
    note(field + ".word_bytes", row[2]);
    l.spans.push_back({row[1].text == "receiver" ? LinkSide::Receiver : LinkSide::Sender,
                       static_cast<unsigned>(*word), delay((*v)[0]), delay((*v)[1]),
                       delay((*v)[2])});
  }
  void crossing(const std::vector<Token> &row, LinkResults &l, const std::string &field) {
    if (l.crossing)
      return fail(field, row.front(), "The link has crossing delays twice");
    constexpr std::array<std::string_view, 2> keys{"forward_ps", "ready_ps"};
    const auto v = values(row, 1, field, keys, 2);
    if (!v)
      return;
    note(field, row.front());
    l.crossing = CrossingDelays{delay((*v)[0]), delay((*v)[1])};
  }
  void path(const std::vector<Token> &row, LinkResults &l, const std::string &field) {
    if (row.size() < 3)
      return fail(field, row.front(), "Expected path <from> <to> <items>");
    if (!mode_)
      return fail(field + ".mode", row.front(), "A path row follows a mode line");
    constexpr std::array<std::string_view, 2> keys{"setup_slack_ps", "hold_slack_ps"};
    const auto v = values(row, 3, field, keys, 0);
    if (!v)
      return;
    note(field, row.front());
    note(field + ".from", row[1]);
    note(field + ".to", row[2]);
    l.paths.push_back(
        {*mode_, std::string(row[1].text), std::string(row[2].text), (*v)[0], (*v)[1]});
  }

  std::string_view text_;
  std::string label_;
  unsigned line_ = 0;
  bool header_ = false, design_ = false, unit_ = false, link_ = false;
  std::optional<std::string> mode_;
  ParsedTimingResults out_;
  std::vector<Diagnostic> problems_;
};

// A decimal slack of a report in whole ps, rounded down.
std::optional<std::int64_t> report_slack(std::string_view s, TimeUnit unit) {
  const bool negative = !s.empty() && s.front() == '-';
  if (negative || (!s.empty() && s.front() == '+'))
    s.remove_prefix(1);
  const auto dot = s.find('.');
  const auto head = s.substr(0, dot);
  const auto tail = dot == std::string_view::npos ? std::string_view{} : s.substr(dot + 1);
  if ((head.empty() && tail.empty()) || head.size() > 12 ||
      head.find_first_not_of("0123456789") != std::string_view::npos ||
      tail.find_first_not_of("0123456789") != std::string_view::npos)
    return std::nullopt;
  // Whole ps, and whether a fraction of a ps remains.
  const std::size_t shift = unit == TimeUnit::Ns ? 3 : 0;
  auto value = std::accumulate(head.begin(), head.end(), std::int64_t{0},
                               [](std::int64_t v, char c) { return v * 10 + (c - '0'); });
  for (std::size_t i = 0; i < shift; ++i)
    value = value * 10 + (i < tail.size() ? tail[i] - '0' : 0);
  const bool rest = tail.size() > shift && tail.find_first_not_of('0', shift) != tail.npos;
  value = negative ? -value - (rest ? 1 : 0) : value;
  if (value > most_ps || value < -most_ps)
    return std::nullopt;
  return value;
}

// The reader of static timing path blocks. A block runs from its Startpoint line to the next
// one and has an Endpoint line, a Path Type line and one slack line. Before the first block only
// blank lines, rule lines and the line No paths found. can stand.
class ReportReader {
public:
  ReportReader(std::string_view text, TimeUnit unit, std::string_view label)
      : text_(text), unit_(unit), label_(label) {}

  Result<std::vector<ReportedPath>> run() {
    const auto all = lines(text_);
    for (line_ = 1; line_ <= all.size() && problems_.empty(); ++line_) {
      const auto row = tokens(all[line_ - 1]);
      if (row.empty() || row.front().text.find_first_not_of("-=") == std::string_view::npos)
        continue;
      if (row.front().text == "Startpoint:")
        start(row);
      else if (open_)
        inside(row);
      else if (!(row.size() == 3 && row[0].text == "No" && row[1].text == "paths" &&
                 row[2].text == "found."))
        fail(row.front(), "Unexpected text outside a path. A path starts with Startpoint:");
    }
    if (open_ && problems_.empty())
      close();
    if (!problems_.empty())
      return Result<std::vector<ReportedPath>>::failure(std::move(problems_));
    return Result<std::vector<ReportedPath>>::success(std::move(out_));
  }

private:
  void fail(const Token &at, std::string message) {
    problems_.push_back({"NCL_TIMING_RESULT",
                         "timing_report.paths[" + std::to_string(out_.size()) + "]",
                         std::move(message),
                         SourceLocation{label_, line_, at.column},
                         {}});
  }
  // The end of a block: it must have its three lines.
  void close() {
    const auto ends = line_;
    line_ = start_line_;
    if (path_.endpoint.empty() || !type_ || !slack_)
      fail({{}, 1}, std::string("The path has no ") +
                        (path_.endpoint.empty() ? "Endpoint"
                         : !type_               ? "Path Type"
                                                : "slack") +
                        " line");
    else
      out_.push_back(std::move(path_));
    line_ = ends;
    open_ = false;
  }
  void start(const std::vector<Token> &row) {
    if (open_)
      close();
    if (row.size() < 2)
      return fail(row.front(), "The start point has no name");
    open_ = true, type_ = false, slack_ = false;
    start_line_ = line_;
    path_ = ReportedPath{std::string(row[1].text), {}, TimingCheck::Setup, 0};
  }
  void inside(const std::vector<Token> &row) {
    const auto word = row.front().text;
    if (word == "Endpoint:") {
      if (row.size() < 2)
        return fail(row.front(), "The end point has no name");
      path_.endpoint = std::string(row[1].text);
    } else if (word == "Path" && row.size() >= 3 && row[1].text == "Type:") {
      if (row[2].text != "max" && row[2].text != "min")
        return fail(row[2], "Expected the path type max or min");
      path_.check = row[2].text == "min" ? TimingCheck::Hold : TimingCheck::Setup;
      type_ = true;
    } else if (const auto at = std::ranges::find(row, "slack", &Token::text); at != row.end()) {
      finish(row);
    }
  }
  // The slack line holds one number, before or after the word slack.
  void finish(const std::vector<Token> &row) {
    std::optional<std::int64_t> slack;
    for (const auto &t : row)
      if (!slack && !t.text.empty() && t.text.find_first_of("0123456789") != t.text.npos &&
          t.text.find_first_not_of("+-.0123456789") == t.text.npos)
        slack = report_slack(t.text, unit_);
    if (!slack)
      return fail(row.front(), "The slack line has no time from -1000000000 to 1000000000 ps");
    if (slack_)
      return fail(row.front(), "The path has two slack lines");
    path_.slack_ps = *slack;
    slack_ = true;
  }

  std::string_view text_;
  TimeUnit unit_;
  std::string label_;
  unsigned line_ = 0, start_line_ = 0;
  bool open_ = false, type_ = false, slack_ = false;
  ReportedPath path_;
  std::vector<ReportedPath> out_;
  std::vector<Diagnostic> problems_;
};
} // namespace

Result<ParsedTimingResults> parse_timing_results(std::string_view text,
                                                 std::string_view source_label) {
  if (text.size() > max_input_bytes)
    return Result<ParsedTimingResults>::failure(Diagnostic{
        "NCL_RESOURCE_LIMIT", "timing_results", "The results exceed the size limit", {}, {}});
  return ResultsReader(text, source_label).run();
}

Result<TimingReport> parse_timing_report(std::string_view text, std::string_view mode,
                                         TimeUnit unit, std::string_view source_label) {
  if (text.size() > max_report_bytes)
    return Result<TimingReport>::failure(Diagnostic{
        "NCL_RESOURCE_LIMIT", "timing_report", "The report exceeds the size limit", {}, {}});
  if (!name_token(mode))
    return Result<TimingReport>::failure(
        Diagnostic{"NCL_TIMING_RESULT",
                   "timing_report.mode",
                   "A mode name is an identifier of 1 to 128 characters",
                   {},
                   {}});
  auto paths = ReportReader(text, unit, source_label).run();
  if (!paths)
    return Result<TimingReport>::failure(paths.diagnostics());
  return Result<TimingReport>::success({std::string(mode), std::move(paths.value())});
}
} // namespace nocloom::config
