// Emits the width adapters that the network of a definition plans, with the parameters that the
// exchange gives them, for the transfer count proofs of the link load report
// (run_load_adapter_counts.py). A request deserializer is emitted with and without its merge
// gate. Writes <out>/<name>.v and <out>/adapters.json. Deterministic: no timestamps, no host paths.
#include "core/network_plan.hpp"
#include "core/network_plan_profiles.hpp"
#include "core/width_adapter.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <nlohmann/json.hpp>
#include <nocloom/config.hpp>
#include <sstream>
#include <tuple>

using namespace nocloom::detail;

int main(int argc, char **argv) {
  if (argc != 3)
    return 2;
  std::ifstream input(argv[1]);
  std::stringstream text;
  text << input.rdbuf();
  auto parsed = nocloom::config::parse(text.str(), argv[1]);
  if (!parsed) {
    for (const auto &d : parsed.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  const auto plan = build_network_plan(parsed.value().definition);
  if (!plan) {
    for (const auto &d : plan.diagnostics())
      std::cerr << d.code << ": " << d.message << '\n';
    return 1;
  }
  const std::filesystem::path out = argv[2];
  std::filesystem::create_directories(out);
  // One module for each kind of adapter: (response, serializer, wide, narrow, merge gate).
  std::map<std::tuple<bool, bool, unsigned, unsigned, bool>, std::string> kinds;
  for (const auto &link : plan.value().links)
    for (const auto &stage : link.stages)
      if (stage.kind == StageKind::Adapter)
        for (const bool gate : {false, true})
          if (!gate || (!stage.response && !stage.serializer))
            kinds.try_emplace(
                {stage.response, stage.serializer, stage.wide_bytes, stage.narrow_bytes, gate},
                link.name);
  nlohmann::json list = nlohmann::json::array();
  for (const auto &[key, link] : kinds) {
    const auto &[response, serializer, wide, narrow, gate] = key;
    WidthAdapterParameters parameters{wide, narrow, response, plan.value().source_bits,
                                      transport_burst(plan.value())};
    parameters.merge_gate = gate;
    const auto lowered =
        serializer ? lower_width_serializer(parameters) : lower_width_deserializer(parameters);
    if (!lowered) {
      for (const auto &d : lowered.diagnostics())
        std::cerr << d.code << ": " << d.message << '\n';
      return 1;
    }
    const auto name = std::string(response ? "rsp" : "req") + (serializer ? "_ser_" : "_des_") +
                      std::to_string(wide) + "_" + std::to_string(narrow) + (gate ? "_gate" : "");
    std::ofstream(out / (name + ".v")) << emit_verilog(lowered.value().ir);
    nlohmann::json ports = nlohmann::json::array();
    std::ranges::transform(lowered.value().ir.ports, std::back_inserter(ports), [](const Port &p) {
      return nlohmann::json{{"name", p.name},
                            {"input", p.input},
                            {"width", p.width},
                            {"endpoint", p.endpoint},
                            {"signal", p.signal}};
    });
    list.push_back({{"name", name},
                    {"module", lowered.value().ir.name},
                    {"link", link},
                    {"response", response},
                    {"serializer", serializer},
                    {"wide", wide},
                    {"narrow", narrow},
                    {"merge_gate", gate},
                    {"ports", ports}});
  }
  std::ofstream(out / "adapters.json") << list.dump(1) << '\n';
  return 0;
}
