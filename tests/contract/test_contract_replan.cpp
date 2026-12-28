// Promises of replanning and rollback: what an observation has to prove, how
// partially applied steps are undone and where a rollback ends.
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "change_planner/model/evaluate.hpp"
#include "change_planner/plan/replan.hpp"
#include "change_planner/plan/verify.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

const cplan::DeviceId kDevice = cplan::DeviceId::from_validated("ep-a");
const cplan::ConfigKey kKey = cplan::ConfigKey::from_validated("mtu");

Scenario capacity_scenario() {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(15000);
  }
  refresh_request(scenario);
  return scenario;
}

cplan::Plan plan_of(const Scenario& scenario) {
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  CPLAN_REQUIRE(!result.plan().steps.empty());
  return result.plan();
}

// What a runtime reports after it touched the fabric: the state it sees now, one
// topology generation later.
cplan::ObservedExecution observe(const cplan::Plan& plan, cplan::CurrentStateSnapshot state) {
  state.topology_generation =
      cplan::TopologyGeneration(plan.binding.topology_generation.value() + 1);
  cplan::ObservedExecution observed;
  observed.plan_id = plan.id;
  observed.plan_generation = plan.generation;
  observed.attempt = cplan::AttemptNumber(1);
  observed.authority_generation = state.authority_generation;
  observed.observed_generation = state.topology_generation;
  observed.boot_incarnation = state.boot_incarnation;
  observed.observed_epoch = state.epoch;
  observed.observed_state = state;
  return observed;
}

const cplan::Step& step_on_link(const cplan::Plan& plan, const std::string& link) {
  const cplan::Step* found = nullptr;
  for (const cplan::Step& step : plan.steps) {
    if (step.operation.link.str() == link && step.operation.reason_code == "target-capacity") {
      found = &step;
    }
  }
  CPLAN_REQUIRE(found != nullptr);
  return *found;
}

void set_link_capacity(cplan::CurrentStateSnapshot& state, const std::string& id,
                       std::uint64_t capacity) {
  for (cplan::Link& link : state.links) {
    if (link.id.str() == id) {
      link.spec.capacity = cplan::CapacityUnits(capacity);
    }
  }
}

void report_partial(cplan::ObservedExecution& observed, const cplan::StepId& step) {
  observed.observations.push_back(cplan::StepObservation{
      step, cplan::AttemptNumber(1), cplan::StepOutcome::partially_applied, "interrupted"});
}

void check_fenced(const cplan::Plan& plan, const cplan::ObservedExecution& observed,
                  const cplan::PlanRequest& base) {
  const cplan::PlanResult continued = cplan::replan(plan, observed, base);
  CPLAN_CHECK(!continued.ok() &&
              continued.refusal().code == cplan::RefusalCode::stale_input &&
              continued.refusal().summary_code == "observation-fenced");
}

}  // namespace

CPLAN_TEST(contract, replan_refuses_an_observation_of_another_authority) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  cplan::ObservedExecution observed = observe(plan, scenario.request.state);
  CPLAN_REQUIRE(cplan::replan(plan, observed, scenario.request).ok());
  observed.observed_state.authority = cplan::AuthorityId::from_validated("other-authority");
  check_fenced(plan, observed, scenario.request);
  const cplan::PlanResult rollback = cplan::build_rollback_plan(plan, observed, scenario.request);
  CPLAN_CHECK(!rollback.ok());
}

CPLAN_TEST(contract, replan_refuses_an_observation_of_an_older_epoch) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  cplan::ObservedExecution observed = observe(plan, scenario.request.state);
  const std::uint64_t epoch = plan.binding.epoch.value();
  observed.observed_state.epoch = cplan::Epoch(epoch - 1);
  observed.observed_epoch = cplan::Epoch(epoch - 1);
  check_fenced(plan, observed, scenario.request);
  // A document that contradicts itself about the epoch proves nothing either.
  observed.observed_state.epoch = cplan::Epoch(epoch);
  check_fenced(plan, observed, scenario.request);
  // The epoch of the document is optional, and a newer epoch is a newer view.
  observed.observed_epoch = cplan::Epoch(0);
  CPLAN_CHECK(cplan::replan(plan, observed, scenario.request).ok());
  observed.observed_state.epoch = cplan::Epoch(epoch + 1);
  observed.observed_epoch = cplan::Epoch(epoch + 1);
  CPLAN_CHECK(cplan::replan(plan, observed, scenario.request).ok());
}

CPLAN_TEST(contract, replan_refuses_a_state_of_another_incarnation) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  cplan::ObservedExecution observed = observe(plan, scenario.request.state);
  observed.observed_state.boot_incarnation =
      cplan::BootIncarnation(plan.binding.boot_incarnation.value() + 1);
  check_fenced(plan, observed, scenario.request);
}

CPLAN_TEST(contract, replan_never_relabels_stale_inputs) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  const cplan::ObservedExecution observed = observe(plan, scenario.request.state);
  {
    cplan::PlanRequest base = scenario.request;
    base.evidence.boot_incarnation =
        cplan::BootIncarnation(plan.binding.boot_incarnation.value() - 1);
    check_fenced(plan, observed, base);
  }
  {
    cplan::PlanRequest base = scenario.request;
    base.target.authority = cplan::AuthorityId::from_validated("other-authority");
    check_fenced(plan, observed, base);
  }
}

CPLAN_TEST(contract, replan_attempts_a_compensated_step_again) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  // The change was reported as interrupted although its capacity is in place.
  cplan::CurrentStateSnapshot state = scenario.request.state;
  set_link_capacity(state, "l-1b", 15000);
  cplan::ObservedExecution observed = observe(plan, state);
  report_partial(observed, step_on_link(plan, "l-1b").id);

  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  const cplan::PlanRequest request =
      cplan::replan_request_for(plan, observed, scenario.request);
  CPLAN_CHECK(cplan::verify_plan(result.plan(), request, true).ok);
  const auto finished = apply_plan(result.plan(), request);
  CPLAN_REQUIRE_OK(finished);
  for (const cplan::Link& link : finished.value().links) {
    CPLAN_CHECK_EQ(link.spec.capacity.value(), 15000u);
  }
}

CPLAN_TEST(contract, replan_retries_with_the_original_compensation) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  cplan::CurrentStateSnapshot state = scenario.request.state;
  set_link_capacity(state, "l-1b", 12500);
  cplan::ObservedExecution observed = observe(plan, state);
  report_partial(observed, step_on_link(plan, "l-1b").id);
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  // Undoing the retried step restores 10000, not the half-applied 12500.
  CPLAN_CHECK_EQ(step_on_link(result.plan(), "l-1b").compensation.inverse.capacity.value(),
                 10000u);
}

CPLAN_TEST(contract, replan_bounds_the_width_of_compensation_stages) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  CPLAN_REQUIRE_EQ(plan.steps.size(), static_cast<std::size_t>(4));
  cplan::CurrentStateSnapshot state = scenario.request.state;
  for (const cplan::Step& step : plan.steps) {
    set_link_capacity(state, step.operation.link.str(), 12500);
  }
  cplan::ObservedExecution observed = observe(plan, state);
  for (const cplan::Step& step : plan.steps) {
    report_partial(observed, step.id);
  }
  cplan::ReplanningOptions options;
  options.limits.max_stage_width = 2;
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request, options);
  CPLAN_REQUIRE(result.ok());
  std::size_t compensations = 0;
  for (const cplan::Stage& stage : result.plan().stages) {
    CPLAN_CHECK_LE(stage.steps.size(), static_cast<std::size_t>(2));
    if (stage.rationale_code == "compensate-partially-applied-steps") {
      compensations += stage.steps.size();
    }
  }
  CPLAN_CHECK_EQ(compensations, static_cast<std::size_t>(4));
}

CPLAN_TEST(contract, replan_records_the_interleavings_it_verified) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  cplan::CurrentStateSnapshot state = scenario.request.state;
  set_link_capacity(state, "l-1b", 12500);
  set_link_capacity(state, "l-2b", 12500);
  cplan::ObservedExecution observed = observe(plan, state);
  report_partial(observed, step_on_link(plan, "l-1b").id);
  report_partial(observed, step_on_link(plan, "l-2b").id);
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  const cplan::Stage& first = result.plan().stages.front();
  CPLAN_CHECK_EQ(first.steps.size(), static_cast<std::size_t>(2));
  CPLAN_CHECK_EQ(first.verified_permutations, static_cast<std::uint64_t>(2));
  CPLAN_CHECK_EQ(first.verified_applications, static_cast<std::uint64_t>(4));
}

CPLAN_TEST(contract, replan_compensates_the_latest_stage_first) {
  Scenario scenario = capacity_scenario();
  scenario.request.limits.max_stage_width = 1;
  const cplan::Plan plan = plan_of(scenario);
  CPLAN_REQUIRE_EQ(plan.stages.size(), static_cast<std::size_t>(4));
  const cplan::StepId early = plan.stages[0].steps.front();
  const cplan::StepId late = plan.stages[2].steps.front();
  cplan::CurrentStateSnapshot state = scenario.request.state;
  for (const cplan::StepId& id : {early, late}) {
    set_link_capacity(state, plan.find_step(id)->operation.link.str(), 12500);
  }
  cplan::ObservedExecution observed = observe(plan, state);
  report_partial(observed, early);
  report_partial(observed, late);
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  std::vector<std::string> order;
  for (const cplan::Stage& stage : result.plan().stages) {
    if (stage.rationale_code == "compensate-partially-applied-steps") {
      CPLAN_CHECK_EQ(stage.steps.size(), static_cast<std::size_t>(1));
      order.push_back(result.plan().find_step(stage.steps.front())->operation.reason_code);
    }
  }
  CPLAN_REQUIRE_EQ(order.size(), static_cast<std::size_t>(2));
  CPLAN_CHECK_EQ(order[0], "compensate:" + late.str());
  CPLAN_CHECK_EQ(order[1], "compensate:" + early.str());
}

CPLAN_TEST(contract, replan_continues_when_an_effect_never_arrived) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.target.configs.push_back(
      cplan::DesiredConfig{cplan::DesiredAction::ensure, kDevice, kKey, "9000"});
  refresh_request(scenario);
  const cplan::Plan plan = plan_of(scenario);
  // The step was interrupted before the entry existed: nothing can be cleared.
  cplan::ObservedExecution observed = observe(plan, scenario.request.state);
  report_partial(observed, plan.steps.front().id);
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  CPLAN_CHECK_EQ(result.plan().steps.size(), static_cast<std::size_t>(1));
  CPLAN_CHECK(result.plan().steps.front().operation.kind == cplan::OperationKind::config_set);
}

CPLAN_TEST(contract, replan_request_is_the_one_the_plan_was_made_from) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  cplan::CurrentStateSnapshot state = scenario.request.state;
  set_link_capacity(state, "l-1b", 12500);
  cplan::ObservedExecution observed = observe(plan, state);
  const cplan::PlanRequest request = cplan::replan_request_for(plan, observed, scenario.request);
  CPLAN_CHECK_EQ(request.generation.value(), plan.generation.value() + 1);
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  CPLAN_CHECK_EQ(result.plan().request_digest, request.request_digest());

  report_partial(observed, step_on_link(plan, "l-1b").id);
  const cplan::PlanRequest partial = cplan::replan_request_for(plan, observed, scenario.request);
  const cplan::PlanResult compensated = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(compensated.ok());
  CPLAN_CHECK_EQ(compensated.plan().request_digest, partial.request_digest());
}

CPLAN_TEST(contract, replan_reports_observations_of_unknown_steps) {
  const Scenario scenario = capacity_scenario();
  const cplan::Plan plan = plan_of(scenario);
  cplan::ObservedExecution observed = observe(plan, scenario.request.state);
  observed.observations.push_back(cplan::StepObservation{
      cplan::StepId::from_validated("step-of-another-plan"), cplan::AttemptNumber(1),
      cplan::StepOutcome::succeeded, "applied"});
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  std::string notes;
  for (const std::string& note : result.plan().justification.notes) {
    notes += note + "\n";
  }
  CPLAN_CHECK(notes.find("0 step(s) reported succeeded") != std::string::npos);
  CPLAN_CHECK(notes.find("not part of the prior plan") != std::string::npos);
}

CPLAN_TEST(contract, replan_gates_compensations_by_capability) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredDevice& device : scenario.target.devices) {
    if (device.id.str() == "mid-2") {
      device.spec.state = cplan::EntityState::draining;
    }
  }
  // The runtime of mid-2 drains, and cannot put the device back.
  for (cplan::CapabilityEvidence& entry : scenario.evidence.devices) {
    if (entry.device.str() == "mid-2") {
      cplan::CapabilitySet capabilities;
      capabilities.add(cplan::ChangeCapability::device_drain);
      entry.capabilities = capabilities;
    }
  }
  refresh_request(scenario);
  const cplan::Plan plan = plan_of(scenario);
  cplan::CurrentStateSnapshot state = scenario.request.state;
  for (cplan::Device& device : state.devices) {
    if (device.id.str() == "mid-2") {
      device.spec.state = cplan::EntityState::draining;
    }
  }
  cplan::ObservedExecution observed = observe(plan, state);
  report_partial(observed, plan.steps.front().id);
  const cplan::PlanResult result = cplan::replan(plan, observed, scenario.request);
  CPLAN_REQUIRE(!result.ok());
  CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::capability_missing);
}

CPLAN_TEST(contract, rollback_removes_what_the_plan_created) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.target.configs.push_back(
      cplan::DesiredConfig{cplan::DesiredAction::ensure, kDevice, kKey, "9000"});
  const cplan::PolicyId policy = cplan::PolicyId::from_validated("p-new");
  scenario.target.policies.push_back(cplan::DesiredPolicy{
      cplan::DesiredAction::ensure, policy,
      cplan::PolicyTarget{cplan::PolicyScope::global, std::string()}, "on", true});
  cplan::DesiredLink link;
  link.id = cplan::LinkId::from_validated("l-direct");
  link.spec.endpoint_a = kDevice;
  link.spec.endpoint_b = cplan::DeviceId::from_validated("ep-b");
  link.spec.capacity = cplan::CapacityUnits(5000);
  scenario.target.links.push_back(link);
  refresh_request(scenario);
  const cplan::Plan plan = plan_of(scenario);
  const auto executed = apply_plan(plan, scenario.request);
  CPLAN_REQUIRE_OK(executed);
  CPLAN_REQUIRE(executed.value().find_policy(policy) != nullptr);

  const cplan::ObservedExecution observed = observe(plan, executed.value());
  const cplan::PlanResult result = cplan::build_rollback_plan(plan, observed, scenario.request);
  CPLAN_REQUIRE(result.ok());
  const cplan::PlanRequest request =
      cplan::rollback_request_for(plan, observed, scenario.request);
  CPLAN_CHECK(cplan::verify_plan(result.plan(), request, true).ok);
  const auto restored = apply_plan(result.plan(), request);
  CPLAN_REQUIRE_OK(restored);
  CPLAN_CHECK(restored.value().find_policy(policy) == nullptr);
  CPLAN_CHECK(restored.value().find_config(kDevice, kKey) == nullptr);
  const cplan::Link* direct = restored.value().find_link(link.id);
  CPLAN_CHECK(direct == nullptr || direct->state == cplan::EntityState::removed);
}

CPLAN_TEST(contract, rollback_never_wraps_the_target_revision) {
  Scenario scenario = capacity_scenario();
  scenario.target.revision = cplan::TargetRevision(UINT64_MAX);
  refresh_request(scenario);
  const cplan::Plan plan = plan_of(scenario);
  const auto executed = apply_plan(plan, scenario.request);
  CPLAN_REQUIRE_OK(executed);
  const cplan::ObservedExecution observed = observe(plan, executed.value());
  const cplan::PlanResult result = cplan::build_rollback_plan(plan, observed, scenario.request);
  CPLAN_REQUIRE(!result.ok());
  CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::search_limit_exceeded);
}
