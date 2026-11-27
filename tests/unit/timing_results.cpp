#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <nocloom/generation.hpp>
#include <random>
#include <sstream>
#include <tuple>

using namespace nocloom;
using Json = nlohmann::json;
namespace {
ParsedDefinition parsed(const std::string &text) {
  auto p = config::parse(text, "test.yaml");
  if (!p)
    FAIL(p.diagnostics().front().field + ": " + p.diagnostics().front().message);
  return p.value();
}
Definition graph() {
  std::ifstream input(std::string(NOCLOOM_SOURCE_DIR) + "/examples/axi4_graph.yaml");
  REQUIRE(input);
  std::stringstream text;
  text << input.rdbuf();
  return parsed(text.str()).definition;
}
// The request link merge -> branch of axi4_graph: sender positions 32, 16, 8, 4 and receiver
// positions 4, 8, 16. Six spans: three sender adapters, the link wire, two receiver adapters.
ExchangeLink &merge_branch(Definition &d) {
  auto &links = d.topology->request.links;
  return *std::ranges::find_if(
      links, [](const ExchangeLink &l) { return l.from == "merge" && l.to == "branch"; });
}
// Every span delay `each`, a period of 1000 ps, and allowances that the link meets with no pipe:
// 600 ps through it in each direction, at most 1100 ps on a turn.
LinkTiming timing(std::uint64_t each = 100) {
  LinkDelays l{LinkGraph::Request, "merge", "branch"};
  for (unsigned w : {32U, 16U, 8U, 4U})
    l.spans.push_back({LinkSide::Sender, w, each, each,
                       w == 4 ? std::nullopt : std::optional<std::uint64_t>{each}});
  for (unsigned w : {4U, 8U})
    l.spans.push_back({LinkSide::Receiver, w, each, each, each});
  l.allowances.sender = {400, 400, 1500};
  l.allowances.receiver = {400, 400, std::nullopt};
  l.allowances.through = {700, 700, std::nullopt};
  LinkTiming t;
  t.periods = {{"main", 1000}};
  t.stage = {40, 30, 20, 10};
  t.links = {l};
  return t;
}
std::string fingerprint(const Definition &d) {
  auto artifacts = generate(d);
  REQUIRE(artifacts);
  const auto it = std::ranges::find_if(
      artifacts.value(), [](const Artifact &a) { return a.path.ends_with(".dependency.json"); });
  REQUIRE(it != artifacts.value().end());
  return Json::parse(it->text)["fingerprints"]["rtl"];
}
TimingResults results_for(const Definition &d, std::vector<PathResult> paths,
                          std::vector<SpanDelays> spans = {}) {
  TimingResults r;
  r.design = fingerprint(d);
  r.modes = {"func"};
  r.links = {{LinkGraph::Request, LinkCarries::Both, "merge", "branch", std::move(spans),
              std::nullopt, std::move(paths)}};
  return r;
}
Json report_of(const Definition &d, const std::optional<TimingResults> &results) {
  GenerationOptions options;
  options.path_report = true;
  options.timing_results = results;
  auto artifacts = generate(d, options);
  if (!artifacts)
    FAIL(artifacts.diagnostics().front().field + ": " + artifacts.diagnostics().front().message);
  const auto it = std::ranges::find_if(
      artifacts.value(), [](const Artifact &a) { return a.path.ends_with(".path_report.json"); });
  REQUIRE(it != artifacts.value().end());
  return Json::parse(it->text);
}
const Json &link_of(const Json &report) {
  const auto &links = report["links"];
  const auto it = std::ranges::find_if(links, [](const Json &l) {
    return l["from"] == "merge" && l["to"] == "branch" && l["graph"] == "request";
  });
  REQUIRE(it != links.end());
  return *it;
}
// The delay the plan uses for a span and signal.
Json delay_of(const Json &link, const std::string &span, const std::string &signal) {
  const auto &delays = link["timing"]["span_delays"];
  const auto it = std::ranges::find_if(
      delays, [&](const Json &d) { return d["span"] == span && d["signal"] == signal; });
  INFO("delay " << span << " " << signal);
  REQUIRE(it != delays.end());
  return *it;
}
const Json &path_of(const Json &link, const std::string &signal, const std::string &from,
                    const std::string &to) {
  const auto &paths = link["timing"]["paths"];
  const auto it = std::ranges::find_if(paths, [&](const Json &p) {
    return p["signal"] == signal && p["from"] == from && p["to"] == to;
  });
  INFO("path " << signal << " " << from << " " << to);
  REQUIRE(it != paths.end());
  return *it;
}
std::vector<Diagnostic> rejected(const Definition &d, const TimingResults &results) {
  GenerationOptions options;
  options.timing_results = results;
  auto status = validate(d, options);
  REQUIRE_FALSE(status);
  // Generation and the stage plan reject the same results.
  auto plan = make_plan(d);
  REQUIRE(plan);
  REQUIRE_FALSE(generate(d, options));
  REQUIRE_FALSE(plan_link_stages(plan.value(), options));
  return status.diagnostics();
}
bool has(const std::vector<Diagnostic> &ds, const std::string &code, const std::string &field) {
  return std::ranges::any_of(
      ds, [&](const Diagnostic &d) { return d.code == code && d.field == field; });
}
const std::string through = "sender_end", far = "receiver_end";
} // namespace

TEST_CASE("The results format gives typed results with the place of each field",
          "[timing-results]") {
  const std::string text = "# results of one run\n"
                           "nocloom-timing-results 1\n"
                           "design fnv1a64:0123456789abcdef\n"
                           "unit ps\n"
                           "link request both merge branch\n"
                           "span sender 32 forward_ps=310 turn_ps=290\n"
                           "span receiver 4 ready_ps=0\n"
                           "crossing forward_ps=7\n"
                           "mode func\n"
                           "path sender_end receiver_end setup_slack_ps=-120 hold_slack_ps=45\n"
                           "mode scan\n"
                           "path sender_end pipeline/x hold_slack_ps=-3\n"
                           "link response reads merge branch\n";
  auto parsed = config::parse_timing_results(text, "run.txt");
  REQUIRE(parsed);
  TimingResults expected;
  expected.design = "fnv1a64:0123456789abcdef";
  expected.modes = {"func", "scan"};
  expected.links = {
      {LinkGraph::Request,
       LinkCarries::Both,
       "merge",
       "branch",
       {{LinkSide::Sender, 32U, 310, std::nullopt, 290},
        {LinkSide::Receiver, 4U, std::nullopt, 0, std::nullopt}},
       CrossingDelays{7, std::nullopt},
       {{"func", "sender_end", "receiver_end", -120, 45},
        {"scan", "sender_end", "pipeline/x", std::nullopt, -3}}},
      {LinkGraph::Response, LinkCarries::Reads, "merge", "branch", {}, std::nullopt, {}}};
  CHECK(parsed.value().results == expected);
  const auto &at = parsed.value().sources;
  CHECK(at.at("timing_results.design").line == 3);
  CHECK(at.at("timing_results.links[0]").line == 5);
  CHECK(at.at("timing_results.links[1].carries").column == 15);
  CHECK(at.at("timing_results.links[0].spans[0].turn_ps").column == 31);
  CHECK(at.at("timing_results.links[0].paths[1].to").line == 12);
  CHECK(at.at("timing_results.links[1]").label == "run.txt");
}

TEST_CASE("Every fault of the results text is a diagnostic with its line and column",
          "[timing-results]") {
  const std::string head = "nocloom-timing-results 1\ndesign d\nunit ps\n";
  const std::string link = head + "link request both merge branch\n";
  struct Case {
    std::string text, field;
    unsigned line = 0, column = 0;
  };
  const std::vector<Case> cases{
      {"design d\nunit ps\n", "timing_results", 1, 1},
      {"nocloom-timing-results 2\ndesign d\nunit ps\n", "timing_results", 1, 24},
      {"nocloom-timing-results 1\nunit ps\n", "timing_results.design", 3, 1},
      {"nocloom-timing-results 1\ndesign d\n", "timing_results.unit", 3, 1},
      {"nocloom-timing-results 1\ndesign d\nunit ns\n", "timing_results.unit", 3, 6},
      {head + "design e\n", "timing_results.design", 4, 1},
      {head + "unit ps\n", "timing_results.unit", 4, 1},
      {head + "speed 3\n", "timing_results", 4, 1},
      {head + "mode 2x\n", "timing_results.modes[0]", 4, 6},
      {head + "span sender 4 forward_ps=1\n", "timing_results", 4, 1},
      {head + "link request merge branch\n", "timing_results.links[0]", 4, 1},
      {head + "link request both merge branch x\n", "timing_results.links[0]", 4, 32},
      {head + "link sideways both merge branch\n", "timing_results.links[0].graph", 4, 6},
      {head + "link request all merge branch\n", "timing_results.links[0].carries", 4, 14},
      {link + "span middle 4 forward_ps=1\n", "timing_results.links[0].spans[0].side", 5, 6},
      {link + "span sender wide forward_ps=1\n", "timing_results.links[0].spans[0].word_bytes", 5,
       13},
      {link + "span sender 4\n", "timing_results.links[0].spans[0]", 5, 1},
      {link + "span sender 4 forward_ps=\n", "timing_results.links[0].spans[0].forward_ps", 5, 15},
      {link + "span sender 4 forward_ps=-5\n", "timing_results.links[0].spans[0].forward_ps", 5,
       15},
      {link + "span sender 4 forward_ps=1.5\n", "timing_results.links[0].spans[0].forward_ps", 5,
       15},
      {link + "span sender 4 forward_ps=1000000001\n",
       "timing_results.links[0].spans[0].forward_ps", 5, 15},
      {link + "span sender 4 ready_ps=1 ready_ps=2\n", "timing_results.links[0].spans[0].ready_ps",
       5, 26},
      {link + "span sender 4 wire_ps=1\n", "timing_results.links[0].spans[0]", 5, 15},
      {link + "span sender 4 forward_ns=1\n", "timing_results.links[0].spans[0]", 5, 15},
      {link + "crossing ready_ps=1\ncrossing ready_ps=1\n", "timing_results.links[0].crossing", 6,
       1},
      {link + "path a b setup_slack_ps=1\n", "timing_results.links[0].paths[0].mode", 5, 1},
      {link + "mode m\npath a b\n", "timing_results.links[0].paths[0]", 6, 1},
      {link + "mode m\npath a setup_slack_ps=1\n", "timing_results.links[0].paths[0]", 6, 1},
      {link + "mode m\npath a b setup_slack_ps=x\n",
       "timing_results.links[0].paths[0].setup_slack_ps", 6, 10},
      {link + "mode m\npath a b delay_ps=4\n", "timing_results.links[0].paths[0]", 6, 10},
  };
  for (const auto &c : cases) {
    INFO(c.text);
    auto parsed = config::parse_timing_results(c.text, "run.txt");
    REQUIRE_FALSE(parsed);
    const auto &d = parsed.diagnostics().front();
    CHECK(d.code == "NCL_TIMING_RESULT");
    CHECK(d.field == c.field);
    REQUIRE(d.location);
    CHECK(d.location->label == "run.txt");
    CHECK(d.location->line == c.line);
    CHECK(d.location->column == c.column);
  }
  // Every fault of a text is reported, not only the first.
  auto two = config::parse_timing_results(head + "speed 3\nmode 2x\n", "run.txt");
  REQUIRE_FALSE(two);
  CHECK(two.diagnostics().size() == 2);
}

TEST_CASE("Results that do not fit the design are rejected at their field",
          "[timing-results][fit]") {
  auto d = graph();
  d.link_timing = timing();
  merge_branch(d).stages = {{LinkSide::Sender, 4U, std::nullopt, {{PipeSlice::Full}}}};
  const std::string pipe = "pipeline/req/req_node4>req_node0/sender/4/0";
  const auto base = results_for(d, {{"func", "sender_end", pipe, 5, std::nullopt}});
  CHECK(validate(d, [&] {
    GenerationOptions o;
    o.timing_results = base;
    return o;
  }()));
  const auto change = [&](const auto &edit) {
    auto r = base;
    edit(r);
    return rejected(d, r);
  };
  const std::string link = "timing_results.links[0]";
  // Results of another design: the same definition with another stage list.
  auto other = d;
  merge_branch(other).stages.front().pipes = {{PipeSlice::Forward}};
  const auto stale = rejected(other, base);
  CHECK(has(stale, "NCL_TIMING_RESULT_DESIGN", "timing_results.design"));
  CHECK(stale.size() == 1);
  CHECK(stale.front().message.find(fingerprint(other)) != std::string::npos);
  const std::string code = "NCL_TIMING_RESULT";
  CHECK(has(change([](auto &r) { r.modes = {"func", "func"}; }), code, "timing_results.modes[1]"));
  CHECK(has(change([](auto &r) { r.links[0].to = "tail"; }), code, link));
  // The response graph has its own link merge -> branch, with other stages.
  CHECK(has(change([](auto &r) { r.links[0].graph = LinkGraph::Response; }), code,
            link + ".paths[0].to"));
  CHECK(
      has(change([](auto &r) { r.links.push_back(r.links[0]); }), code, "timing_results.links[1]"));
  const auto span = [&](SpanDelays s, const std::string &field) {
    return has(change([&](auto &r) { r.links[0].spans = {s}; }), code, link + field);
  };
  CHECK(span({LinkSide::Sender, 2U, 1, 1, 1}, ".spans[0].word_bytes"));
  CHECK(span({LinkSide::Receiver, 16U, 1, 1, 1}, ".spans[0]"));
  CHECK(span({LinkSide::Sender, 8U, {}, {}, {}}, ".spans[0]"));
  CHECK(span({LinkSide::Sender, 4U, 1, 1, 1}, ".spans[0].turn_ps"));
  CHECK(span({LinkSide::Sender, 8U, 1000000001, 1, 1}, ".spans[0].forward_ps"));
  CHECK(has(change([](auto &r) {
              r.links[0].spans = {{LinkSide::Sender, 8U, 1, 1, 1}, {LinkSide::Sender, 8U, 2, 2, 2}};
            }),
            code, link + ".spans[1]"));
  CHECK(has(change([](auto &r) { r.links[0].crossing = CrossingDelays{1, 1}; }), code,
            link + ".crossing"));
  const auto path = [&](PathResult p, const std::string &field) {
    return has(change([&](auto &r) { r.links[0].paths = {p}; }), code, link + field);
  };
  CHECK(path({"scan", "sender_end", pipe, 1, 1}, ".paths[0].mode"));
  CHECK(path({"func", "sender_end", "pipeline/absent", 1, 1}, ".paths[0].to"));
  CHECK(path({"func", "switch", pipe, 1, 1}, ".paths[0].from"));
  CHECK(path({"func", "sender_end", pipe, {}, {}}, ".paths[0]"));
  CHECK(path({"func", "sender_end", pipe, 1000000001, {}}, ".paths[0].setup_slack_ps"));
  CHECK(path({"func", "sender_end", pipe, {}, -1000000001}, ".paths[0].hold_slack_ps"));
  CHECK(has(change([&](auto &r) { r.links[0].paths.push_back(r.links[0].paths[0]); }), code,
            link + ".paths[1]"));
  // The source map of the results file locates a diagnostic of a later check.
  SourceMap sources{{link + ".paths[0].to", {"run.txt", 9, 17}}};
  GenerationOptions options;
  options.timing_results = base;
  options.timing_results->links[0].paths[0].to = "pipeline/absent";
  auto located = generate(d, options, &sources);
  REQUIRE_FALSE(located);
  REQUIRE(located.diagnostics().front().location);
  CHECK(located.diagnostics().front().location->line == 9);
}

TEST_CASE("A path across a clock crossing has no results", "[timing-results]") {
  std::ifstream input(std::string(NOCLOOM_SOURCE_DIR) + "/examples/cross_tree_axi.yaml");
  REQUIRE(input);
  std::stringstream text;
  text << input.rdbuf();
  const auto d = parsed(text.str()).definition;
  // Find a request switch link with a crossing in the path report.
  const auto report = report_of(d, std::nullopt);
  for (const auto &l : report["links"]) {
    const auto cut =
        std::ranges::find_if(l["stages"], [](const Json &s) { return s["kind"] == "crossing"; });
    if (l["from_kind"] != "switch" || l["to_kind"] != "switch" || cut == l["stages"].end())
      continue;
    TimingResults r;
    r.design = fingerprint(d);
    r.modes = {"func"};
    const auto graph = l["graph"] == "response" ? LinkGraph::Response : LinkGraph::Request;
    r.links = {{graph,
                LinkCarries::Both,
                l["from"],
                l["to"],
                {},
                CrossingDelays{50, 60},
                {{"func", "sender_end", (*cut)["name"], 10, 5},
                 {"func", (*cut)["name"], "receiver_end", 10, 5}}}};
    GenerationOptions options;
    options.timing_results = r;
    CHECK(validate(d, options));
    options.timing_results->links[0].paths.push_back({"func", "sender_end", "receiver_end", 1, 1});
    auto status = validate(d, options);
    REQUIRE_FALSE(status);
    CHECK(has(status.diagnostics(), "NCL_TIMING_RESULT", "timing_results.links[0].paths[2]"));
    return;
  }
  FAIL("no switch link with a crossing");
}

TEST_CASE("Span results replace the estimates and the report names each source",
          "[timing-results]") {
  auto d = graph();
  d.link_timing = timing();
  const auto plain = report_of(d, std::nullopt);
  CHECK_FALSE(link_of(plain)["timing"].contains("source"));
  CHECK_FALSE(plain.contains("timing_results"));
  // No path and no span: the link keeps its estimates.
  auto none = results_for(d, {});
  none.links.clear();
  const auto kept = report_of(d, none);
  CHECK(link_of(kept)["timing"]["source"] == "estimate");
  CHECK_FALSE(link_of(kept)["timing"].contains("span_delays"));
  CHECK(link_of(kept)["timing"]["paths"] == link_of(plain)["timing"]["paths"]);
  // The link wire takes 450 ps forward, and the first adapter 130 ps on its turn.
  const auto r = results_for(d, {},
                             {{LinkSide::Sender, 4U, 450, std::nullopt, std::nullopt},
                              {LinkSide::Sender, std::nullopt, std::nullopt, std::nullopt, 130}});
  const auto link = link_of(report_of(d, r));
  CHECK(link["timing"]["source"] == "mixed");
  CHECK(delay_of(link, "sender/4", "forward") == Json{{"span", "sender/4"},
                                                      {"signal", "forward"},
                                                      {"estimate_ps", 100},
                                                      {"delay_ps", 450},
                                                      {"source", "result"}});
  CHECK(delay_of(link, "sender/4", "ready")["source"] == "estimate");
  CHECK(delay_of(link, "sender/32", "turn")["delay_ps"] == 130);
  CHECK(delay_of(link, "sender/32", "forward")["delay_ps"] == 100);
  // Six spans forward: five estimates of 100 ps and the 450 ps of the wire.
  CHECK(path_of(link, "forward", through, far)["delay_ps"] == 950);
  CHECK(path_of(link, "forward", through, far)["slack_ps"] == -250);
  CHECK(path_of(link, "ready", far, through)["delay_ps"] == 600);
  // The first turn: no span before the adapter, its turn, no span back.
  CHECK(path_of(link, "turn", through, through)["delay_ps"].is_number());
  // Every delay from the results: all spans in all signals.
  std::vector<SpanDelays> all;
  for (unsigned w : {32U, 16U, 8U})
    all.push_back({LinkSide::Sender, w, 10, 20, 30});
  all.push_back({LinkSide::Sender, 4U, 10, 20, std::nullopt});
  for (unsigned w : {4U, 8U})
    all.push_back({LinkSide::Receiver, w, 10, 20, 30});
  CHECK(link_of(report_of(d, results_for(d, {}, all)))["timing"]["source"] == "results");
}

TEST_CASE("The setup slack of a path through the link scales its estimates", "[timing-results]") {
  auto d = graph();
  d.link_timing = timing();
  // The through allowance is 700 ps. A slack of -500 ps gives the link 1200 ps on the path, and
  // the path keeps that slack in the plan. Scan mode has more slack and does not decide.
  auto r = results_for(d, {{"func", through, far, -500, 20}, {"scan", through, far, 300, -7}});
  r.modes = {"func", "scan"};
  const auto report = report_of(d, r);
  const auto link = link_of(report);
  // 1200 ps over six equal estimates of 100 ps.
  for (const auto *span :
       {"sender/32", "sender/16", "sender/8", "sender/4", "receiver/4", "receiver/8"}) {
    const auto forward = delay_of(link, span, "forward");
    CHECK(forward["delay_ps"] == 200);
    CHECK(forward["estimate_ps"] == 100);
    CHECK(forward["source"] == "scaled");
    CHECK(delay_of(link, span, "ready")["source"] == "estimate");
  }
  // A turn takes the larger scale of its span.
  CHECK(delay_of(link, "sender/32", "turn")["delay_ps"] == 200);
  const auto &whole = path_of(link, "forward", through, far);
  CHECK(whole["delay_ps"] == 1200);
  CHECK(whole["bound_ps"] == 700);
  CHECK(whole["slack_ps"] == -500);
  CHECK(whole["results"] ==
        Json::array({{{"mode", "func"}, {"setup_slack_ps", -500}, {"hold_slack_ps", 20}},
                     {{"mode", "scan"}, {"setup_slack_ps", 300}, {"hold_slack_ps", -7}}}));
  CHECK(path_of(link, "ready", far, through)["results"].is_null());
  CHECK(link["timing"]["status"] == "unmet");
  // Every negative slack is listed, setup and hold.
  const auto &summary = report["timing_results"];
  CHECK(summary["design"] == r.design);
  CHECK(summary["modes"] == Json::array({"func", "scan"}));
  CHECK(summary["failures"] == Json::array({{{"link", link["link"]},
                                             {"mode", "func"},
                                             {"from", through},
                                             {"to", far},
                                             {"check", "setup"},
                                             {"slack_ps", -500}},
                                            {{"link", link["link"]},
                                             {"mode", "scan"},
                                             {"from", through},
                                             {"to", far},
                                             {"check", "hold"},
                                             {"slack_ps", -7}}}));
  // A span result is kept: the other five spans take the 800 ps that remain.
  auto fixed = r;
  fixed.links[0].spans = {{LinkSide::Sender, 4U, 400, std::nullopt, std::nullopt}};
  const auto mixed = link_of(report_of(d, fixed));
  CHECK(delay_of(mixed, "sender/4", "forward")["delay_ps"] == 400);
  CHECK(delay_of(mixed, "sender/8", "forward")["delay_ps"] == 160);
  CHECK(path_of(mixed, "forward", through, far)["slack_ps"] == -500);
  // More slack than planned scales the estimates down: 300 of 600 ps.
  const auto fast = link_of(report_of(d, results_for(d, {{"func", through, far, 400, {}}})));
  CHECK(delay_of(fast, "sender/8", "forward")["delay_ps"] == 50);
  CHECK(path_of(fast, "forward", through, far)["delay_ps"] == 300);
  CHECK(path_of(fast, "forward", through, far)["slack_ps"] == 400);
  // A ready path scales the ready delays: 900 of 600 ps.
  const auto ready = link_of(report_of(d, results_for(d, {{"func", far, through, -200, {}}})));
  CHECK(delay_of(ready, "sender/8", "ready")["delay_ps"] == 150);
  CHECK(delay_of(ready, "sender/8", "forward")["source"] == "estimate");
  CHECK(delay_of(ready, "sender/8", "turn")["delay_ps"] == 150);
  CHECK(path_of(ready, "ready", far, through)["delay_ps"] == 900);
  // Both directions scaled: twice the estimate forward, 1.5 times for ready. A turn takes the
  // larger factor.
  const auto both = link_of(report_of(
      d, results_for(d, {{"func", through, far, -500, {}}, {"func", far, through, -200, {}}})));
  CHECK(delay_of(both, "sender/8", "forward")["delay_ps"] == 200);
  CHECK(delay_of(both, "sender/8", "ready")["delay_ps"] == 150);
  CHECK(delay_of(both, "sender/8", "turn")["delay_ps"] == 200);
}

TEST_CASE("A path through an end keeps its measured slack against the allowance",
          "[timing-results]") {
  auto d = graph();
  d.link_timing = timing();
  // 1 ps over the through allowance: 701 ps over six spans, the first five take the rest.
  const auto over = link_of(report_of(d, results_for(d, {{"func", through, far, -1, {}}})));
  CHECK(delay_of(over, "sender/32", "forward")["delay_ps"] == 117);
  CHECK(delay_of(over, "receiver/8", "forward")["delay_ps"] == 116);
  CHECK(path_of(over, "forward", through, far)["delay_ps"] == 701);
  CHECK(path_of(over, "forward", through, far)["bound_ps"] == 700);
  CHECK(over["timing"]["status"] == "unmet");
  // No slack to spare is no failure.
  const auto met = link_of(report_of(d, results_for(d, {{"func", through, far, 0, {}}})));
  CHECK(path_of(met, "forward", through, far)["delay_ps"] == 700);
  CHECK(met["timing"]["status"] == "met");
  // A failing path from the sending end into the first sender adapter: that span takes the
  // 401 ps of the sender allowance of 400 ps and the slack.
  const std::string adapter = "adapter/req/req_node4>req_node0/link-in/0";
  const auto entry = link_of(report_of(d, results_for(d, {{"func", through, adapter, -1, {}}})));
  CHECK(delay_of(entry, "sender/32", "forward")["delay_ps"] == 401);
  CHECK(delay_of(entry, "sender/16", "forward")["source"] == "estimate");
  // The plan then puts a pipe that registers forward at the first position.
  GenerationOptions options;
  options.timing_results = results_for(d, {{"func", through, adapter, -1, {}}});
  auto plan = make_plan(d);
  REQUIRE(plan);
  auto planned = plan_link_stages(plan.value(), options);
  REQUIRE(planned);
  const auto &lists = merge_branch(planned.value()).stages;
  const auto head = std::ranges::find_if(
      lists, [](const LinkStages &l) { return l.side == LinkSide::Sender && l.word_bytes == 32U; });
  REQUIRE(head != lists.end());
  CHECK(head->pipes.front().forward_stage());
}

TEST_CASE("Paths between stages scale the spans between them by the larger scale",
          "[timing-results]") {
  auto d = graph();
  d.link_timing = timing();
  merge_branch(d).stages = {
      {LinkSide::Sender, 4U, std::nullopt, {{PipeSlice::Full}}},
      {LinkSide::Receiver, std::nullopt, std::nullopt, {{PipeSlice::Forward}}}};
  const std::string near = "pipeline/req/req_node4>req_node0/sender/4/0",
                    last = "pipeline/req/req_node4>req_node0/receiver/16/0",
                    adapter = "adapter/req/req_node4>req_node0/link-out/0";
  // From the first pipe to the last: launch 40, three spans of 100, capture 30. A slack of 330
  // on the period of 1000 gives 670 ps, 600 ps for the spans: twice the estimates. This row is a
  // path of the plan and sets the three spans, so the row into the first receiver adapter, a part
  // of that path, changes none of them.
  const auto r = results_for(d, {{"func", near, last, 330, {}}, {"func", near, adapter, 240, {}}});
  const auto link = link_of(report_of(d, r));
  for (const auto *span : {"sender/4", "receiver/4", "receiver/8"})
    CHECK(delay_of(link, span, "forward")["delay_ps"] == 200);
  CHECK(delay_of(link, "sender/8", "forward")["source"] == "estimate");
  CHECK(path_of(link, "forward", near, last)["delay_ps"] == 670);
  CHECK(path_of(link, "forward", near, last)["slack_ps"] == 330);
  CHECK(path_of(link, "forward", near, last)["results"][0]["setup_slack_ps"] == 330);
  // Alone, the row into the adapter gives a least delay: 1000 - 240 = 760 ps from the pipe into
  // the adapter. Launch 40 and two spans of 100 lack 520 ps, and the two spans grow by 260 ps.
  const auto part = link_of(report_of(d, results_for(d, {{"func", near, adapter, 240, {}}})));
  CHECK(delay_of(part, "sender/4", "forward")["delay_ps"] == 360);
  CHECK(delay_of(part, "receiver/4", "forward")["delay_ps"] == 360);
  CHECK(delay_of(part, "receiver/4", "turn")["delay_ps"] == 360);
  CHECK(delay_of(part, "receiver/8", "forward")["source"] == "estimate");
  // A row that the spans already meet grows nothing.
  const auto fast = link_of(report_of(d, results_for(d, {{"func", near, adapter, 900, {}}})));
  CHECK(fast["timing"]["source"] == "estimate");
  // The plan is at least as slow as each row: 40 + 360 + 360 + 100 + 30.
  CHECK(path_of(part, "forward", near, last)["delay_ps"] == 890);
  // Two paths of the plan share spans: a forward path passes a backward pipe, and another ends
  // in it. The 600 ps into the pipe give its three spans 190 ps each, the 600 ps through the
  // link give every span about 97 ps, and each span takes the larger share.
  auto skid = d;
  merge_branch(skid).stages = {{LinkSide::Sender, 4U, std::nullopt, {{PipeSlice::Backward}}}};
  const std::string pipe = "pipeline/req/req_node4>req_node0/sender/4/0";
  const auto shared =
      link_of(report_of(skid, results_for(skid, {{"func", through, pipe, -200, {}},
                                                 {"func", through, far, 100, {}}})));
  for (const auto *span : {"sender/32", "sender/16", "sender/8"})
    CHECK(delay_of(shared, span, "forward")["delay_ps"] == 190);
  CHECK(delay_of(shared, "sender/4", "forward")["delay_ps"] == 97);
  CHECK(delay_of(shared, "receiver/8", "forward")["delay_ps"] == 96);
  CHECK(path_of(shared, "forward", through, pipe)["slack_ps"] == -200);
  CHECK(path_of(shared, "forward", through, far)["slack_ps"].get<std::int64_t>() < 100);
  // A path inside one stage decides no span.
  const auto inner = link_of(report_of(d, results_for(d, {{"func", last, last, -900, {}}})));
  CHECK(inner["timing"]["source"] == "estimate");
  CHECK(inner["result_paths"].size() == 1);
}

TEST_CASE("Results decide the stage plan", "[timing-results][plan]") {
  auto d = graph();
  d.link_timing = timing();
  auto plan = make_plan(d);
  REQUIRE(plan);
  // The estimates meet every bound with no pipe.
  auto estimated = plan_link_stages(plan.value());
  REQUIRE(estimated);
  CHECK(estimated.value() == d);
  const auto planned = [&](std::int64_t slack) {
    GenerationOptions options;
    options.timing_results = results_for(d, {{"func", through, far, slack, {}}});
    auto out = plan_link_stages(plan.value(), options);
    if (!out)
      FAIL(out.diagnostics().front().field + ": " + out.diagnostics().front().message);
    unsigned cycles = 0;
    for (const auto &list : merge_branch(out.value()).stages)
      cycles += static_cast<unsigned>(std::ranges::count_if(
          list.pipes, [](const LinkPipeline &p) { return p.forward_stage(); }));
    // A proposal generates, and the report of the same results proposes the same lists.
    REQUIRE(generate(out.value()));
    const auto report = report_of(d, options.timing_results);
    CHECK(report["plan"]["status"] == "met");
    CHECK(report["plan"]["links"].empty() == merge_branch(out.value()).stages.empty());
    return cycles;
  };
  CHECK(planned(100) == 0);
  CHECK(planned(0) == 0);
  // 701 ps through the link does not fit 700 ps: one pipe that registers forward.
  CHECK(planned(-1) == 1);
  // 1900 ps: spans of 317 ps, and at most one span fits each end allowance of 400 ps.
  const auto slow = planned(-1200);
  CHECK(slow >= 2);
  // A slower result never takes fewer pipe cycles.
  unsigned before = 0;
  for (const std::int64_t slack : {600, 300, 0, -300, -600, -900, -1200, -1500}) {
    const auto cycles = planned(slack);
    CHECK(cycles >= before);
    before = cycles;
  }
  // A span that alone does not fit its period has no plan, and the diagnostic names the bound.
  GenerationOptions options;
  options.timing_results =
      results_for(d, {}, {{LinkSide::Sender, 4U, 5000, std::nullopt, std::nullopt}});
  auto unmet = plan_link_stages(plan.value(), options);
  REQUIRE_FALSE(unmet);
  CHECK(unmet.diagnostics().front().code == "NCL_STAGE_PLAN_UNMET");
}

TEST_CASE("The plan shows each path with the delay that its slack gives",
          "[timing-results][paths]") {
  auto d = graph();
  merge_branch(d).stages = {{LinkSide::Sender, 32U, std::nullopt, {{PipeSlice::Full}}},
                            {LinkSide::Receiver, std::nullopt, std::nullopt, {{PipeSlice::Full}}}};
  const std::string first = "pipeline/req/req_node4>req_node0/sender/32/0",
                    last = "pipeline/req/req_node4>req_node0/receiver/16/0";
  std::mt19937 rng(20261122);
  const auto pick = [&](std::uint64_t low, std::uint64_t high) {
    return std::uniform_int_distribution<std::uint64_t>(low, high)(rng);
  };
  for (int round = 0; round < 12; ++round) {
    auto t = timing();
    std::uint64_t forward = 0, ready = 0;
    for (auto &s : t.links[0].spans) {
      s.forward_ps = pick(1, 400), s.ready_ps = pick(1, 400);
      forward += *s.forward_ps, ready += *s.ready_ps;
      if (s.turn_ps)
        s.turn_ps = pick(1, 400);
    }
    d.link_timing = t;
    const bool down = pick(0, 1) == 0;
    const auto slack = static_cast<std::int64_t>(pick(0, 3000)) - 2000;
    INFO("round " << round << " slack " << slack << (down ? " forward" : " ready"));
    // Between two pipes the whole path is in the link: launch 40, the spans, capture 30. The
    // plan shows the period minus the slack, and never less than the two pipe delays.
    const auto inner = link_of(report_of(
        d, results_for(d, {{"func", down ? first : last, down ? last : first, slack, {}}})));
    const auto &path =
        down ? path_of(inner, "forward", first, last) : path_of(inner, "ready", last, first);
    CHECK(path["delay_ps"].get<std::int64_t>() == std::max<std::int64_t>(1000 - slack, 70));
  }
  // Through both ends the link takes the through allowance of 700 ps minus the slack.
  merge_branch(d).stages.clear();
  for (int round = 0; round < 12; ++round) {
    auto t = timing();
    for (auto &s : t.links[0].spans)
      s.forward_ps = pick(1, 400);
    d.link_timing = t;
    const auto slack = static_cast<std::int64_t>(pick(0, 3000)) - 2000;
    INFO("round " << round << " slack " << slack);
    const auto outer = link_of(report_of(d, results_for(d, {{"func", through, far, slack, {}}})));
    const auto &path = path_of(outer, "forward", through, far);
    CHECK(path["delay_ps"].get<std::int64_t>() == std::max<std::int64_t>(700 - slack, 0));
    if (slack <= 700)
      CHECK(path["slack_ps"].get<std::int64_t>() == slack);
  }
}

TEST_CASE("The same definition and results give the same bytes", "[timing-results]") {
  auto d = graph();
  d.link_timing = timing();
  GenerationOptions options;
  options.path_report = true;
  options.timing_results = results_for(d, {{"func", through, far, -500, 20}});
  auto first = generate(d, options), second = generate(d, options);
  REQUIRE(first);
  CHECK(first.value() == second.value());
  // Results change the path report alone.
  auto plain = options;
  plain.timing_results.reset();
  auto without = generate(d, plain);
  REQUIRE(without);
  REQUIRE(without.value().size() == first.value().size());
  for (std::size_t i = 0; i < first.value().size(); ++i) {
    CHECK(first.value()[i].path == without.value()[i].path);
    CHECK((first.value()[i].text == without.value()[i].text) !=
          first.value()[i].path.ends_with(".path_report.json"));
  }
}

namespace {
// The hardware link of merge -> branch in the request graph that carries the given packets.
const Json &lane_of(const Json &report, const std::string &carries) {
  const auto &links = report["links"];
  const auto it = std::ranges::find_if(links, [&](const Json &l) {
    return l["from"] == "merge" && l["to"] == "branch" && l["graph"] == "request" &&
           l["carries"] == carries;
  });
  INFO("lane " << carries);
  REQUIRE(it != links.end());
  return *it;
}
LinkResults lane_results(LinkCarries carries, std::vector<PathResult> paths,
                         std::vector<SpanDelays> spans = {}) {
  return {LinkGraph::Request, carries,      "merge",         "branch",
          std::move(spans),   std::nullopt, std::move(paths)};
}
std::size_t pipe_cycles(Definition d) {
  std::size_t cycles = 0;
  for (const auto &list : merge_branch(d).stages)
    cycles += static_cast<std::size_t>(
        std::ranges::count_if(list.pipes, [](const LinkPipeline &p) { return p.forward_stage(); }));
  return cycles;
}
} // namespace

TEST_CASE("Results of separate read and write paths name the hardware link of each direction",
          "[timing-results][rw]") {
  auto d = graph();
  d.read_write = ReadWritePaths::Separate;
  d.link_timing = timing();
  const auto fp = fingerprint(d);
  TimingResults r{fp, {"func"}, {}};
  // The write link fails through both ends, the read link has slack to spare.
  r.links = {lane_results(LinkCarries::Writes, {{"func", through, far, -500, {}}}),
             lane_results(LinkCarries::Reads, {{"func", through, far, 400, {}}})};
  const auto report = report_of(d, r);
  const auto &writes = lane_of(report, "writes"), &reads = lane_of(report, "reads");
  CHECK(writes["link"] == "wreq/wreq_node4>wreq_node0");
  CHECK(reads["link"] == "rreq/rreq_node4>rreq_node0");
  CHECK(path_of(writes, "forward", through, far)["delay_ps"] == 1200);
  CHECK(path_of(reads, "forward", through, far)["delay_ps"] == 300);
  CHECK(writes["result_paths"][0]["setup_slack_ps"] == -500);
  CHECK(reads["result_paths"][0]["setup_slack_ps"] == 400);
  CHECK(report["timing_results"]["failures"].size() == 1);
  CHECK(report["timing_results"]["failures"][0]["link"] == writes["link"]);
  // The two links take the same pipes, which meet the bounds of both.
  const auto &planned = report["plan"]["links"];
  REQUIRE(planned.size() == 1);
  CHECK(report["plan"]["status"] == "met");
  const auto added = planned[0]["added"].size();
  CHECK(added >= 2);
  CHECK(added % 2 == 0);
  // A stage name of the write link is no point of the read link.
  const std::string write_pipe = "pipeline/wreq/wreq_node4>wreq_node0/sender/4/0";
  auto staged = d;
  merge_branch(staged).stages = {{LinkSide::Sender, 4U, std::nullopt, {{PipeSlice::Full}}}};
  TimingResults s{fingerprint(staged), {"func"}, {}};
  s.links = {lane_results(LinkCarries::Writes, {{"func", through, write_pipe, 5, {}}})};
  GenerationOptions options;
  options.timing_results = s;
  CHECK(validate(staged, options));
  s.links[0].carries = LinkCarries::Reads;
  CHECK(has(rejected(staged, s), "NCL_TIMING_RESULT", "timing_results.links[0].paths[0].to"));
  // A link with separate paths has no results for both directions at once, and each direction
  // has results once.
  r.links[1].carries = LinkCarries::Both;
  CHECK(has(rejected(d, r), "NCL_TIMING_RESULT", "timing_results.links[1].carries"));
  r.links[1].carries = LinkCarries::Writes;
  const auto twice = rejected(d, r);
  CHECK(has(twice, "NCL_TIMING_RESULT", "timing_results.links[1]"));
  CHECK(twice.front().message.find("writes twice") != std::string::npos);
}

TEST_CASE("The planned pipes meet the measured bounds of every direction", "[timing-results][rw]") {
  auto d = graph();
  d.read_write = ReadWritePaths::Separate;
  d.link_timing = timing();
  const auto fp = fingerprint(d);
  auto plan = make_plan(d);
  REQUIRE(plan);
  const auto cycles = [&](std::int64_t writes, std::int64_t reads) {
    GenerationOptions options;
    options.timing_results =
        TimingResults{fp,
                      {"func"},
                      {lane_results(LinkCarries::Writes, {{"func", through, far, writes, {}}}),
                       lane_results(LinkCarries::Reads, {{"func", through, far, reads, {}}})}};
    auto out = plan_link_stages(plan.value(), options);
    if (!out)
      FAIL(out.diagnostics().front().field + ": " + out.diagnostics().front().message);
    REQUIRE(generate(out.value()));
    return pipe_cycles(out.value());
  };
  CHECK(cycles(100, 100) == 0);
  // Either direction alone decides: its link gets the pipes, and the other link takes them too.
  CHECK(cycles(-1, 100) == 1);
  CHECK(cycles(100, -1) == 1);
  CHECK(cycles(100, -1200) == cycles(-1200, 100));
  CHECK(cycles(100, -1200) >= 2);
  // A read link that no placement meets fails, and the message names its direction.
  GenerationOptions options;
  options.timing_results = TimingResults{
      fp,
      {"func"},
      {lane_results(LinkCarries::Reads, {}, {{LinkSide::Sender, 4U, 5000, std::nullopt, {}}})}};
  auto unmet = plan_link_stages(plan.value(), options);
  REQUIRE_FALSE(unmet);
  CHECK(unmet.diagnostics().front().code == "NCL_STAGE_PLAN_UNMET");
  CHECK(unmet.diagnostics().front().message.find("path on its reads link") != std::string::npos);
}

TEST_CASE("Results of mixed paths name the read link of a separate configured link",
          "[timing-results][rw]") {
  auto d = graph();
  merge_branch(d).read_write = ReadWritePaths::Separate;
  d.link_timing = timing();
  const auto fp = fingerprint(d);
  TimingResults r{fp, {"func"}, {}};
  r.links = {lane_results(LinkCarries::Reads, {{"func", far, through, -200, {}}}),
             lane_results(LinkCarries::Writes, {{"func", far, through, 0, {}}})};
  const auto report = report_of(d, r);
  const auto &reads = lane_of(report, "reads"), &writes = lane_of(report, "writes");
  CHECK(reads["link"] == "req/req_node4>req_node0/read");
  CHECK(writes["link"] == "req/req_node4>req_node0");
  CHECK(path_of(reads, "ready", far, through)["delay_ps"] == 900);
  CHECK(path_of(writes, "ready", far, through)["delay_ps"] == 700);
  CHECK(writes["timing"]["status"] == "met");
  CHECK(reads["timing"]["status"] == "unmet");
  // The plan slack of the link is the least of its two links, whichever direction is slower.
  auto swapped = r;
  std::swap(swapped.links[0].paths, swapped.links[1].paths);
  const auto &planned = report["plan"]["links"];
  const auto mirror = report_of(d, swapped)["plan"]["links"];
  REQUIRE(planned.size() == 1);
  REQUIRE(mirror.size() == 1);
  CHECK(planned[0]["slack_ps"] == mirror[0]["slack_ps"]);
  CHECK(planned[0]["pipe_cycles_added"] == mirror[0]["pipe_cycles_added"]);
  // A shared configured link of mixed paths carries both directions.
  auto shared = r;
  shared.links = {{LinkGraph::Response,
                   LinkCarries::Writes,
                   "merge",
                   "branch",
                   {},
                   std::nullopt,
                   {{"func", through, far, 1, {}}}}};
  CHECK(has(rejected(d, shared), "NCL_TIMING_RESULT", "timing_results.links[0].carries"));
  shared.links[0].carries = LinkCarries::Both;
  GenerationOptions ok;
  ok.timing_results = shared;
  CHECK(validate(d, ok));
}
