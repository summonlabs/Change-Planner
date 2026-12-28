// Promises of the plan document: its structure and the summary of the state it
// is bound to.
#include <algorithm>
#include <string>
#include <vector>

#include "change_planner/plan/plan.hpp"
#include "change_planner/plan/verify.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

const cplan::PolicyId kPolicy = cplan::PolicyId::from_validated("p-quiet-hours");
const cplan::DeviceId kDevice = cplan::DeviceId::from_validated("ep-a");
const cplan::ConfigKey kKey = cplan::ConfigKey::from_validated("mtu");

// The ladder with a bound policy and a config entry, and larger links as target.
Scenario governed_scenario() {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::PolicyObject policy;
  policy.id = kPolicy;
  policy.value_code = "night-only";
  scenario.state.policies.push_back(policy);
  cplan::ConfigEntry entry;
  entry.device = kDevice;
  entry.key = kKey;
  entry.value_code = "9000";
  scenario.state.configs.push_back(entry);
  scenario.target =
      cplan::target_from_state(scenario.state, cplan::TargetRevision(7), "fixture");
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(12000);
  }
  refresh_request(scenario);
  return scenario;
}

}  // namespace

CPLAN_TEST(contract, plan_without_steps_carries_no_dependencies) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  cplan::Plan plan = result.plan();
  CPLAN_REQUIRE(plan.steps.empty());
  CPLAN_CHECK_OK(plan.verify_structure());
  cplan::DependencyEdge edge;
  edge.from = cplan::StepId::from_validated("step-ghost-1");
  edge.to = cplan::StepId::from_validated("step-ghost-2");
  plan.edges.push_back(edge);
  CPLAN_CHECK_ERROR(plan.verify_structure(), cplan::ErrorCode::not_found);
}

CPLAN_TEST(contract, plan_summary_covers_policies_and_config_entries) {
  const Scenario scenario = governed_scenario();
  const cplan::TopologySummary before = cplan::summarize(scenario.state);
  const cplan::EntityFingerprint* policy = before.find(cplan::EntityRef::of(kPolicy));
  const cplan::EntityFingerprint* config = before.find(cplan::EntityRef::of(kDevice, kKey));
  CPLAN_CHECK(policy != nullptr);
  CPLAN_CHECK(config != nullptr);

  cplan::CurrentStateSnapshot moved = scenario.state;
  moved.policies.front().enforced = false;
  moved.configs.front().value_code = "1500";
  const cplan::TopologySummary after = cplan::summarize(moved);
  CPLAN_CHECK(!(before == after));
}

CPLAN_TEST(contract, plan_summary_is_the_same_in_any_order) {
  const Scenario scenario = governed_scenario();
  cplan::CurrentStateSnapshot shuffled = scenario.state;
  std::reverse(shuffled.workloads.front().bindings.begin(),
               shuffled.workloads.front().bindings.end());
  CPLAN_CHECK(cplan::summarize(shuffled) == cplan::summarize(scenario.state));
}

// Control: passes on the earlier code as well. A plan written before the summary
// covered policies and config entries stays verifiable against its request.
CPLAN_TEST(contract, plan_of_an_earlier_version_stays_verifiable) {
  const Scenario scenario = governed_scenario();
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  cplan::Plan earlier = result.plan();
  std::vector<cplan::EntityFingerprint>& entities = earlier.binding.topology.entities;
  entities.erase(std::remove_if(entities.begin(), entities.end(),
                                [](const cplan::EntityFingerprint& entry) {
                                  return entry.reference.kind == cplan::EntityKind::policy ||
                                         entry.reference.kind == cplan::EntityKind::config;
                                }),
                 entities.end());
  CPLAN_CHECK(cplan::verify_plan(earlier, scenario.request, true).ok);
}

CPLAN_TEST(contract, plan_reference_lists_read_back_what_they_write) {
  cplan::RejectedAlternative alternative;
  alternative.code = "objective-loss";
  alternative.detail = "candidate rejected";
  alternative.evidence = {cplan::EntityRef::global()};
  cplan::CanonicalEncoder encoder;
  alternative.encode(encoder);
  cplan::CanonicalDecoder decoder(encoder.data());
  const cplan::RejectedAlternative decoded = cplan::RejectedAlternative::decode(decoder);
  CPLAN_CHECK(decoder.ok());
  CPLAN_CHECK(decoder.at_end());
  CPLAN_CHECK(decoded == alternative);
}
