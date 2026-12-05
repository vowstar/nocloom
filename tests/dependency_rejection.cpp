#include "core/network_plan.hpp"
#include <catch2/catch_test_macros.hpp>
#include <filesystem>
#include <nocloom/generation.hpp>
#include <nocloom/io.hpp>

using nocloom::detail::DependencyFacts;
using nocloom::detail::NetworkPlan;

// Only this test executable replaces the planner's hardware facts call.
DependencyFacts actual_facts(const NetworkPlan &) asm(
    "__real__ZN7nocloom6detail16dependency_factsERKNS0_11NetworkPlanE");
DependencyFacts test_facts(const NetworkPlan &) asm(
    "__wrap__ZN7nocloom6detail16dependency_factsERKNS0_11NetworkPlanE");

DependencyFacts test_facts(const NetworkPlan &plan) {
  auto facts = actual_facts(plan);
  if (plan.name == "retained_grants")
    facts.segment_ends.assign(facts.segment_ends.size(), false);
  return facts;
}

TEST_CASE("Public planning and generation reject a retained grant cycle") {
  const auto input = std::filesystem::path(NOCLOOM_SOURCE_DIR) /
                     "tests/data/dependency_cone/separate_single_id.yaml";
  auto parsed = nocloom::io::load_definition(input);
  REQUIRE(parsed);
  auto &definition = parsed.value().definition;
  REQUIRE(nocloom::make_plan(definition));
  REQUIRE(nocloom::validate(definition));
  REQUIRE(nocloom::generate(definition));

  definition.name = "retained_grants";
  const auto rejected = [](const auto &result) {
    REQUIRE_FALSE(result);
    REQUIRE_FALSE(result.diagnostics().empty());
    for (const auto &diagnostic : result.diagnostics()) {
      CHECK(diagnostic.code == "NCL_DEPENDENCY_CYCLE");
      CHECK(diagnostic.field == "network.dependency");
      CHECK_FALSE(diagnostic.notes.empty());
    }
  };
  rejected(nocloom::make_plan(definition));
  rejected(nocloom::validate(definition));
  rejected(nocloom::generate(definition));
}
