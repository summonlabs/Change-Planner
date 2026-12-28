// Promises of the application of operations and of their conditions, one case for
// each.

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "change_planner/model/evaluate.hpp"
#include "change_planner/safety/checker.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

cplan::EvaluationContext context_of(const Scenario& scenario) {
  return cplan::EvaluationContext{scenario.request.planning_instant, &scenario.constraints,
                                  &scenario.evidence, &scenario.state};
}

cplan::Device& device(Scenario& scenario, const std::string& id) {
  return *std::find_if(scenario.state.devices.begin(), scenario.state.devices.end(),
                       [&id](const cplan::Device& entry) { return entry.id.str() == id; });
}

cplan::Link& link(Scenario& scenario, const std::string& id) {
  return *std::find_if(scenario.state.links.begin(), scenario.state.links.end(),
                       [&id](const cplan::Link& entry) { return entry.id.str() == id; });
}

cplan::Operation device_operation(cplan::OperationKind kind, const std::string& id) {
  cplan::Operation operation;
  operation.kind = kind;
  operation.device = cplan::DeviceId::from_validated(id);
  return operation;
}

bool applies(const Scenario& scenario, const cplan::Operation& operation) {
  return cplan::apply_operation(scenario.state, operation, context_of(scenario)).ok();
}

bool asks_for(const std::vector<cplan::Condition>& conditions, cplan::ConditionKind kind) {
  return std::any_of(conditions.begin(), conditions.end(),
                     [kind](const cplan::Condition& condition) { return condition.kind == kind; });
}

}  // namespace

CPLAN_TEST(contract, a_removed_device_is_not_changed) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Operation capacity =
      device_operation(cplan::OperationKind::device_set_capacity, "mid-1");
  capacity.capacity = cplan::CapacityUnits(30000);
  cplan::Operation state = device_operation(cplan::OperationKind::device_set_state, "mid-1");
  state.entity_state = cplan::EntityState::present;
  const cplan::Operation windows =
      device_operation(cplan::OperationKind::device_set_windows, "mid-1");
  cplan::Operation config = device_operation(cplan::OperationKind::config_set, "mid-1");
  config.config_key = cplan::ConfigKey::from_validated("mtu");
  config.value_code = "9000";
  for (const cplan::Operation& operation : {capacity, state, windows, config}) {
    CPLAN_CHECK(applies(scenario, operation));
  }
  device(scenario, "mid-1").spec.state = cplan::EntityState::removed;
  for (const cplan::Operation& operation : {capacity, state, windows, config}) {
    CPLAN_CHECK(!applies(scenario, operation));
  }
}

CPLAN_TEST(contract, a_removed_link_is_neither_changed_nor_used) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Operation capacity;
  capacity.kind = cplan::OperationKind::link_set_capacity;
  capacity.link = cplan::LinkId::from_validated("l-1b");
  capacity.capacity = cplan::CapacityUnits(30000);
  cplan::Operation activate;
  activate.kind = cplan::OperationKind::route_set_state;
  activate.route = cplan::RouteId::from_validated("r-1");
  activate.route_state = cplan::RouteState::active;
  cplan::Operation add;
  add.kind = cplan::OperationKind::route_add;
  add.route = cplan::RouteId::from_validated("r-new");
  add.route_spec = scenario.state.routes.front().spec;
  for (const cplan::Operation& operation : {capacity, activate, add}) {
    CPLAN_CHECK(applies(scenario, operation));
  }
  link(scenario, "l-1b").state = cplan::EntityState::removed;
  for (const cplan::Operation& operation : {capacity, activate, add}) {
    CPLAN_CHECK(!applies(scenario, operation));
  }
}

CPLAN_TEST(contract, nothing_is_built_on_a_removed_device) {
  Scenario scenario = make_ladder(TopologyOptions{});
  device(scenario, "mid-1").spec.state = cplan::EntityState::removed;
  cplan::Operation add_link;
  add_link.kind = cplan::OperationKind::link_add;
  add_link.link = cplan::LinkId::from_validated("l-new");
  add_link.link_spec = link(scenario, "l-a1").spec;
  CPLAN_CHECK(!applies(scenario, add_link));
  // The links of the device are still in the snapshot; a path over them is not one.
  cplan::Operation add_route;
  add_route.kind = cplan::OperationKind::route_add;
  add_route.route = cplan::RouteId::from_validated("r-new");
  add_route.route_spec = scenario.state.routes.front().spec;
  CPLAN_CHECK(!applies(scenario, add_route));
}

CPLAN_TEST(contract, a_device_keeps_its_reserved_capacity) {
  const Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Operation capacity =
      device_operation(cplan::OperationKind::device_set_capacity, "mid-1");
  capacity.device_spec.termination_reserved = cplan::CapacityUnits(5000);
  capacity.capacity = cplan::CapacityUnits(4999);
  CPLAN_CHECK_ERROR(cplan::apply_operation(scenario.state, capacity, context_of(scenario)),
                    cplan::ErrorCode::capacity_exceeded);
  capacity.capacity = cplan::CapacityUnits(5000);
  CPLAN_CHECK(applies(scenario, capacity));
}

CPLAN_TEST(contract, a_new_reserved_floor_takes_effect) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredLink& desired : scenario.target.links) {
    desired.spec.reserved = cplan::CapacityUnits(2000);
  }
  for (cplan::DesiredDevice& desired : scenario.target.devices) {
    desired.spec.termination_reserved = cplan::CapacityUnits(3000);
  }
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  const auto reached = apply_plan(result.plan(), scenario.request);
  CPLAN_REQUIRE_OK(reached);
  for (const cplan::Link& entry : reached.value().links) {
    CPLAN_CHECK_EQ(entry.spec.reserved.value(), std::uint64_t{2000});
  }
  for (const cplan::Device& entry : reached.value().devices) {
    CPLAN_CHECK_EQ(entry.spec.termination_reserved.value(), std::uint64_t{3000});
  }
}

CPLAN_TEST(contract, a_step_asks_only_for_enforced_obligations) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const cplan::Operation remove = device_operation(cplan::OperationKind::device_remove, "mid-1");
  const auto asked = [&] {
    return cplan::derive_preconditions(scenario.state, remove, context_of(scenario));
  };
  CPLAN_CHECK(asks_for(asked(), cplan::ConditionKind::exclusion_inactive));
  CPLAN_CHECK(asks_for(asked(), cplan::ConditionKind::maintenance_window_open));
  CPLAN_CHECK(asks_for(asked(), cplan::ConditionKind::device_drained));
  for (cplan::ConstraintItem& item : scenario.constraints.items) {
    item.enabled = item.kind != cplan::ConstraintKind::maintenance_exclusion &&
                   item.kind != cplan::ConstraintKind::maintenance_window &&
                   item.kind != cplan::ConstraintKind::drain_before_maintenance;
  }
  CPLAN_CHECK(!asks_for(asked(), cplan::ConditionKind::exclusion_inactive));
  CPLAN_CHECK(!asks_for(asked(), cplan::ConditionKind::maintenance_window_open));
  CPLAN_CHECK(!asks_for(asked(), cplan::ConditionKind::device_drained));
  // The operation itself is allowed under these constraints.
  CPLAN_CHECK(applies(scenario, remove));
}

CPLAN_TEST(contract, an_exclusion_window_protects_a_link_named_by_its_identity) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::ExclusionWindow window;
  window.id = cplan::WindowId::from_validated("freeze");
  window.begin = cplan::TimestampNs(1);
  window.end = cplan::TimestampNs(scenario.request.planning_instant.value() + 1000);
  device(scenario, "mid-1").exclusions.push_back(window);
  cplan::Operation capacity;
  capacity.kind = cplan::OperationKind::link_set_capacity;
  capacity.link = cplan::LinkId::from_validated("l-1b");
  capacity.capacity = cplan::CapacityUnits(30000);
  CPLAN_CHECK(!applies(scenario, capacity));
}

CPLAN_TEST(contract, a_plan_can_add_a_route) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::DesiredRoute desired;
  desired.id = cplan::RouteId::from_validated("r-3");
  desired.spec = scenario.state.routes.front().spec;
  desired.state = cplan::RouteState::active;
  scenario.target.routes.push_back(desired);
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  const auto reached = apply_plan(result.plan(), scenario.request);
  CPLAN_REQUIRE_OK(reached);
  CPLAN_CHECK(reached.value().find_route(desired.id) != nullptr);
}

CPLAN_TEST(contract, a_route_can_leave_a_removed_link) {
  Scenario scenario = make_ladder(TopologyOptions{});
  link(scenario, "l-1b").state = cplan::EntityState::removed;
  cplan::Operation move;
  move.kind = cplan::OperationKind::route_set_path;
  move.route = cplan::RouteId::from_validated("r-1");
  move.route_spec = scenario.state.routes.back().spec;
  for (const cplan::Condition& condition :
       cplan::derive_preconditions(scenario.state, move, context_of(scenario))) {
    const auto satisfied =
        cplan::evaluate_condition(scenario.state, condition, context_of(scenario));
    CPLAN_REQUIRE_OK(satisfied);
    CPLAN_CHECK(satisfied.value());
  }
  CPLAN_CHECK(applies(scenario, move));
}
