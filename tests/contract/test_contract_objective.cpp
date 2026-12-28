// Promises of the plan objectives, one case for each.

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "change_planner/plan/objective.hpp"
#include "tests/support/test_framework.hpp"

namespace {

cplan::Step drain_step(const std::string& id, std::uint64_t duration, std::uint32_t risk) {
  cplan::Step step;
  step.id = cplan::StepId::from_validated(id);
  step.operation.kind = cplan::OperationKind::drain_resource;
  step.operation.device = cplan::DeviceId::from_validated("d-" + id);
  step.estimated_duration = cplan::DurationNs(duration);
  step.risk = cplan::RiskScore(risk);
  return step;
}

}  // namespace

CPLAN_TEST(contract, a_metric_beyond_its_range_is_the_worst) {
  const std::vector<cplan::Step> steps = {
      drain_step("a", std::numeric_limits<std::uint64_t>::max(),
                 std::numeric_limits<std::uint32_t>::max()),
      drain_step("b", 5, 5)};
  cplan::Stage stage;
  stage.steps = {steps[0].id, steps[1].id};
  const cplan::ObjectiveVector measured = cplan::evaluate_objective_vector({stage}, steps, {});
  CPLAN_CHECK_EQ(measured.maintenance_duration.value(), std::numeric_limits<std::uint64_t>::max());
  CPLAN_CHECK_EQ(measured.risk_exposure.value(), std::numeric_limits<std::uint32_t>::max());
}
