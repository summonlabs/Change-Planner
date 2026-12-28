#include <string>
#include <utility>
#include <vector>

#include "change_planner/plan/compare.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

cplan::Plan capacity_plan() {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(link.spec.capacity.value() + 2500);
  }
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  return result.plan();
}

// The left plan and a copy whose first step was changed must differ in that step.
void check_reported(const cplan::Plan& left, const cplan::Plan& right, const std::string& part) {
  const cplan::PlanComparison comparison = cplan::compare_plans(left, right);
  CPLAN_CHECK(!comparison.identical);
  CPLAN_REQUIRE_EQ(comparison.differences.size(), std::size_t{1});
  const cplan::StepDifference difference = comparison.differences.front();
  CPLAN_CHECK_EQ(difference.id, left.steps.front().id);
  CPLAN_CHECK(difference.kind == cplan::StepChangeKind::redefined);
  CPLAN_CHECK(difference.present_left && difference.present_right);
  CPLAN_CHECK(difference.detail.find(part) != std::string::npos);
  CPLAN_CHECK(comparison.explain().find("no step-level differences") == std::string::npos);
}

}  // namespace

// Two plans whose common step asks for other conditions, or is undone in another
// way, were reported as "no step-level differences".
CPLAN_TEST(contract, a_common_step_with_other_content_is_a_difference) {
  const cplan::Plan plan = capacity_plan();
  CPLAN_REQUIRE(!plan.steps.empty());
  CPLAN_REQUIRE(!plan.steps.front().preconditions.empty());
  CPLAN_REQUIRE(!plan.steps.front().postconditions.empty());

  cplan::Plan changed = plan;
  changed.steps.front().preconditions.pop_back();
  check_reported(plan, changed, "preconditions");

  changed = plan;
  changed.steps.front().postconditions.pop_back();
  check_reported(plan, changed, "postconditions");

  changed = plan;
  changed.steps.front().compensation.available = !plan.steps.front().compensation.available;
  check_reported(plan, changed, "compensation");

  changed = plan;
  changed.steps.front().risk = cplan::RiskScore(plan.steps.front().risk.value() + 1);
  check_reported(plan, changed, "risk");

  changed = plan;
  changed.steps.front().windows.push_back(cplan::WindowId::from_validated("mw-other"));
  check_reported(plan, changed, "windows");
}

// Control: passes on the released code as well.
CPLAN_TEST(contract, equal_steps_are_no_difference) {
  const cplan::Plan plan = capacity_plan();
  CPLAN_REQUIRE(!plan.steps.empty());
  const cplan::PlanComparison same = cplan::compare_plans(plan, plan);
  CPLAN_CHECK(same.identical);
  CPLAN_CHECK(same.semantically_identical);
  CPLAN_CHECK(same.differences.empty());

  // The authority a step was decided under is not a change of the step.
  cplan::Plan later = plan;
  later.steps.front().justification.authority_generation = cplan::AuthorityGeneration(
      plan.steps.front().justification.authority_generation.value() + 1);
  const cplan::PlanComparison comparison = cplan::compare_plans(plan, later);
  CPLAN_CHECK(!comparison.identical);
  CPLAN_CHECK(comparison.differences.empty());
}
