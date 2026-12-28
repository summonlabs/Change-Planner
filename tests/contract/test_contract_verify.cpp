// Promises of the plan verification, one case for each.

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "change_planner/plan/generate.hpp"
#include "change_planner/plan/verify.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

/// A plan that sets this many independent configuration values.
Scenario configuring(int count) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (int i = 0; i < count; ++i) {
    scenario.target.configs.push_back(cplan::DesiredConfig{
        cplan::DesiredAction::ensure, cplan::DeviceId::from_validated("ep-a"),
        cplan::ConfigKey::from_validated("key-" + std::to_string(i)), "on"});
  }
  refresh_request(scenario);
  return scenario;
}

}  // namespace

CPLAN_TEST(contract, a_stage_wider_than_any_proof_is_refused) {
  const Scenario scenario = configuring(6);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  cplan::Plan plan = result.plan();
  CPLAN_REQUIRE_EQ(plan.steps.size(), std::size_t{6});
  CPLAN_CHECK(cplan::verify_plan(plan, scenario.request).ok);
  plan.edges.clear();
  plan.stages.resize(1);
  plan.stages.front().steps.clear();
  for (cplan::Step& step : plan.steps) {
    step.stage = plan.stages.front().index;
    plan.stages.front().steps.push_back(step.id);
  }
  CPLAN_CHECK(!cplan::verify_plan(plan, scenario.request).ok);
}

CPLAN_TEST(contract, a_replay_checks_the_effect_of_each_step) {
  const Scenario scenario = configuring(1);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  cplan::Plan plan = result.plan();
  const std::vector<cplan::StepId> steps = {plan.steps.front().id};
  CPLAN_CHECK_OK(cplan::replay_prefix(plan, scenario.request, steps, nullptr));
  plan.steps.front().postconditions.front().parameter = "off";
  CPLAN_CHECK(!cplan::replay_prefix(plan, scenario.request, steps, nullptr).ok());
}

CPLAN_TEST(contract, a_replay_applies_each_step_once) {
  const Scenario scenario = configuring(1);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  const cplan::StepId step = result.plan().steps.front().id;
  CPLAN_CHECK(!cplan::replay_prefix(result.plan(), scenario.request, {step, step}, nullptr).ok());
}

CPLAN_TEST(contract, every_interleaving_is_verified_in_any_order_of_the_steps) {
  const Scenario scenario = configuring(4);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  cplan::Plan plan = result.plan();
  CPLAN_REQUIRE_EQ(plan.stages.size(), std::size_t{1});
  CPLAN_REQUIRE_EQ(plan.stages.front().steps.size(), std::size_t{4});
  std::reverse(plan.stages.front().steps.begin(), plan.stages.front().steps.end());
  const cplan::VerificationReport report = cplan::verify_plan(plan, scenario.request);
  CPLAN_CHECK(report.ok);
  CPLAN_CHECK_EQ(report.permutations_verified, std::uint64_t{24});
}
