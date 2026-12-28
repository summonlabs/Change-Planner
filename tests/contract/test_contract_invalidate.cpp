// Promises of evaluate_validity: a plan is never valid against materially
// different state, and the first failing dimension is named.
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "change_planner/plan/invalidate.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

using Dimension = cplan::InvalidationDimension;

// Ladder with a bound policy and a config entry; the target enlarges every link.
Scenario growth_scenario(const cplan::ChangeTolerance& tolerance,
                         const TopologyOptions& options = TopologyOptions{}) {
  Scenario scenario = make_ladder(options);
  cplan::PolicyObject policy;
  policy.id = cplan::PolicyId::from_validated("p-quiet-hours");
  policy.value_code = "night-only";
  scenario.state.policies.push_back(policy);
  cplan::ConfigEntry entry;
  entry.device = cplan::DeviceId::from_validated("ep-a");
  entry.key = cplan::ConfigKey::from_validated("mtu");
  entry.value_code = "9000";
  scenario.state.configs.push_back(entry);
  scenario.target =
      cplan::target_from_state(scenario.state, cplan::TargetRevision(7), "fixture");
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(link.spec.capacity.value() + 2000);
  }
  scenario.constraints.tolerance = tolerance;
  refresh_request(scenario);
  return scenario;
}

cplan::InvalidationContext context_of(const Scenario& scenario) {
  return cplan::InvalidationContext{scenario.request.state, scenario.request.evidence,
                                    scenario.request.target, scenario.request.constraints,
                                    scenario.request.planning_instant};
}

cplan::Plan plan_of(const Scenario& scenario) {
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  CPLAN_REQUIRE(!result.plan().steps.empty());
  CPLAN_REQUIRE(cplan::evaluate_validity(result.plan(), context_of(scenario)).valid);
  return result.plan();
}

cplan::ChangeTolerance capacity_tolerance(std::uint32_t permille) {
  cplan::ChangeTolerance tolerance;
  tolerance.capacity_drift = cplan::Permille(permille);
  return tolerance;
}

void check_dimension(const cplan::Plan& plan, const cplan::InvalidationContext& context,
                     Dimension expected) {
  const cplan::InvalidationDecision decision = cplan::evaluate_validity(plan, context);
  CPLAN_CHECK(!decision.valid);
  CPLAN_CHECK_EQ(std::string(cplan::to_string(decision.dimension)),
                 std::string(cplan::to_string(expected)));
}

}  // namespace

CPLAN_TEST(contract, validity_covers_policies_and_config_entries) {
  const Scenario scenario = growth_scenario(cplan::ChangeTolerance{});
  const cplan::Plan plan = plan_of(scenario);
  {
    cplan::InvalidationContext context = context_of(scenario);
    context.state.policies.front().value_code = "any-time";
    check_dimension(plan, context, Dimension::topology);
  }
  {
    cplan::InvalidationContext context = context_of(scenario);
    context.state.configs.front().value_code = "1500";
    check_dimension(plan, context, Dimension::topology);
  }
  {
    cplan::InvalidationContext context = context_of(scenario);
    context.state.policies.clear();
    check_dimension(plan, context, Dimension::topology);
    CPLAN_CHECK_EQ(cplan::evaluate_validity(plan, context).removed_entities, 1u);
  }
}

CPLAN_TEST(contract, validity_measures_device_capacity) {
  const Scenario scenario = growth_scenario(capacity_tolerance(100));
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  for (cplan::Device& device : context.state.devices) {
    device.spec.termination_capacity = cplan::CapacityUnits(10000);
  }
  check_dimension(plan, context, Dimension::topology);
  CPLAN_CHECK_EQ(cplan::evaluate_validity(plan, context).capacity_drift.value(), 500u);
}

CPLAN_TEST(contract, validity_enforces_the_topology_drift_tolerance) {
  // A capacity tolerance says nothing about routes, policies or states.
  {
    const Scenario scenario = growth_scenario(capacity_tolerance(500));
    const cplan::Plan plan = plan_of(scenario);
    cplan::InvalidationContext context = context_of(scenario);
    context.state.routes.front().state = cplan::RouteState::inactive;
    check_dimension(plan, context, Dimension::topology);
  }
  {
    const Scenario scenario = growth_scenario(capacity_tolerance(500));
    const cplan::Plan plan = plan_of(scenario);
    cplan::InvalidationContext context = context_of(scenario);
    context.state.links.front().state = cplan::EntityState::removed;
    check_dimension(plan, context, Dimension::topology);
  }
  // A declared topology drift is what tolerates such a change: one of thirteen.
  for (const std::uint32_t permille : {76u, 77u}) {
    cplan::ChangeTolerance tolerance;
    tolerance.topology_drift = cplan::Permille(permille);
    const Scenario scenario = growth_scenario(tolerance);
    const cplan::Plan plan = plan_of(scenario);
    cplan::InvalidationContext context = context_of(scenario);
    context.state.routes.front().state = cplan::RouteState::inactive;
    CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid == (permille == 77u));
  }
}

CPLAN_TEST(contract, validity_never_rounds_a_drift_down) {
  const Scenario scenario = growth_scenario(capacity_tolerance(5));
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  // 200 of 40000 is exactly 5 permille, 236 of 40000 is 5.9.
  context.state.links.front().spec.capacity = cplan::CapacityUnits(10200);
  CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid);
  context.state.links.front().spec.capacity = cplan::CapacityUnits(10236);
  check_dimension(plan, context, Dimension::topology);
}

CPLAN_TEST(contract, validity_never_reads_enormous_growth_as_a_doubling) {
  TopologyOptions options;
  options.link_capacity = cplan::CapacityUnits(10);
  options.demand = cplan::DemandUnits(1);
  const Scenario scenario = growth_scenario(capacity_tolerance(1000), options);
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  context.state.links.front().spec.capacity = cplan::CapacityUnits(50);
  CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid);
  context.state.links.front().spec.capacity = cplan::CapacityUnits(std::uint64_t{1} << 62);
  check_dimension(plan, context, Dimension::topology);
}

CPLAN_TEST(contract, validity_lets_a_demand_tolerance_work_alone) {
  cplan::ChangeTolerance tolerance;
  tolerance.demand_drift = cplan::Permille(500);
  const Scenario scenario = growth_scenario(tolerance);
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  context.state.workloads.front().bindings.front().demand = cplan::DemandUnits(150);
  CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid);
  context.state.workloads.front().bindings.front().demand = cplan::DemandUnits(250);
  check_dimension(plan, context, Dimension::topology);
}

CPLAN_TEST(contract, validity_keeps_exempt_entities_out_of_the_totals) {
  cplan::ChangeTolerance tolerance;
  tolerance.exempt_identities = {"link:l-a1"};
  const Scenario scenario = growth_scenario(tolerance);
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  for (cplan::Link& link : context.state.links) {
    if (link.id.str() == "l-a1") {
      link.spec.capacity = cplan::CapacityUnits(15000);
    }
  }
  CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid);
  for (cplan::Link& link : context.state.links) {
    if (link.id.str() == "l-a2") {
      link.spec.capacity = cplan::CapacityUnits(15000);
    }
  }
  check_dimension(plan, context, Dimension::topology);
}

CPLAN_TEST(contract, validity_ends_inside_an_exclusion_window) {
  Scenario scenario = growth_scenario(cplan::ChangeTolerance{});
  const std::int64_t begin = scenario.state.observed_at.value() + 5000;
  for (cplan::Device& device : scenario.state.devices) {
    if (device.id.str() == "ep-b") {
      device.exclusions.push_back(cplan::ExclusionWindow{
          cplan::WindowId::from_validated("ex-peak"), cplan::TimestampNs(begin),
          cplan::TimestampNs(begin + 1000), "peak-traffic"});
    }
  }
  scenario.target =
      cplan::target_from_state(scenario.state, cplan::TargetRevision(7), "fixture");
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(12000);
  }
  refresh_request(scenario);
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  context.planning_instant = cplan::TimestampNs(begin - 1);
  CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid);
  context.planning_instant = cplan::TimestampNs(begin);
  check_dimension(plan, context, Dimension::planning_instant);
  context.planning_instant = cplan::TimestampNs(begin + 999);
  check_dimension(plan, context, Dimension::planning_instant);
  context.planning_instant = cplan::TimestampNs(begin + 1000);
  CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid);
}

CPLAN_TEST(contract, validity_needs_the_capability_of_every_step) {
  const Scenario scenario = growth_scenario(cplan::ChangeTolerance{});
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  // The runtime of one device lost link changes; the version was not raised.
  for (cplan::CapabilityEvidence& entry : context.evidence.devices) {
    if (entry.device.str() == "mid-1") {
      entry.capabilities = cplan::CapabilitySet(
          entry.capabilities.mask() &
          ~static_cast<std::uint32_t>(cplan::ChangeCapability::link_capacity));
    }
  }
  check_dimension(plan, context, Dimension::capability);

  cplan::InvalidationContext missing = context_of(scenario);
  missing.evidence.devices.clear();
  check_dimension(plan, missing, Dimension::capability);
}

CPLAN_TEST(contract, validity_refuses_evidence_of_another_incarnation) {
  const Scenario scenario = growth_scenario(cplan::ChangeTolerance{});
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  context.evidence.boot_incarnation =
      cplan::BootIncarnation(context.state.boot_incarnation.value() - 1);
  check_dimension(plan, context, Dimension::incarnation);
}

CPLAN_TEST(contract, validity_refuses_an_older_topology_generation) {
  const Scenario scenario = growth_scenario(cplan::ChangeTolerance{});
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  const std::uint64_t generation = context.state.topology_generation.value();
  context.state.topology_generation = cplan::TopologyGeneration(generation + 1);
  CPLAN_CHECK(cplan::evaluate_validity(plan, context).valid);
  context.state.topology_generation = cplan::TopologyGeneration(generation - 1);
  check_dimension(plan, context, Dimension::topology);
}

CPLAN_TEST(contract, validity_names_capability_before_the_governing_policy) {
  const Scenario scenario = growth_scenario(cplan::ChangeTolerance{});
  const cplan::Plan plan = plan_of(scenario);
  cplan::InvalidationContext context = context_of(scenario);
  context.evidence.capability_version =
      cplan::CapabilityVersion(context.evidence.capability_version.value() + 1);
  context.constraints.governing_policy = cplan::PolicyId::from_validated("other-policy");
  check_dimension(plan, context, Dimension::capability);
}
