// Promises of include/change_planner/plan/graph.hpp and docs/ARCHITECTURE.md
// about the derived operations, their dependencies and their compensation.
#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "change_planner/model/evaluate.hpp"
#include "change_planner/plan/graph.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

namespace {

using cplan_test::evidence_for;
using cplan_test::make_ladder;
using cplan_test::Scenario;
using cplan_test::TopologyOptions;

cplan::EvaluationContext context_of(const Scenario& scenario) {
  return cplan::EvaluationContext{scenario.request.planning_instant, &scenario.constraints,
                                  &scenario.evidence, nullptr};
}

cplan::Operation device_operation(cplan::OperationKind kind, const std::string& id) {
  cplan::Operation operation;
  operation.kind = kind;
  operation.device = cplan::DeviceId::from_validated(id);
  return operation;
}

cplan::Operation route_operation(cplan::OperationKind kind, const std::string& id) {
  cplan::Operation operation;
  operation.kind = kind;
  operation.route = cplan::RouteId::from_validated(id);
  return operation;
}

cplan::Operation workload_operation(cplan::OperationKind kind, const std::string& id) {
  cplan::Operation operation;
  operation.kind = kind;
  operation.workload = cplan::WorkloadId::from_validated(id);
  return operation;
}

bool has_edge(const std::vector<cplan::DependencyEdge>& edges, const cplan::Operation& from,
              const cplan::Operation& to) {
  return std::any_of(edges.begin(), edges.end(), [&](const cplan::DependencyEdge& edge) {
    return edge.from == cplan::step_id_for(from) && edge.to == cplan::step_id_for(to);
  });
}

bool acyclic(const std::vector<cplan::Operation>& operations,
             const std::vector<cplan::DependencyEdge>& edges) {
  std::set<std::string> open;
  for (const cplan::Operation& operation : operations) {
    open.insert(cplan::step_id_for(operation).str());
  }
  bool progress = true;
  while (progress && !open.empty()) {
    progress = false;
    for (const std::string& id : open) {
      const bool waits = std::any_of(edges.begin(), edges.end(), [&](const auto& edge) {
        return edge.to.str() == id && open.count(edge.from.str()) != 0;
      });
      if (!waits) {
        open.erase(id);
        progress = true;
        break;
      }
    }
  }
  return open.empty();
}

// The state without what a compensation cannot give back: the revision counter of
// a configuration value, and the record of an entity that was added and removed.
cplan::CurrentStateSnapshot comparable(cplan::CurrentStateSnapshot state) {
  for (cplan::ConfigEntry& entry : state.configs) {
    entry.revision = cplan::ConfigRevision(0);
  }
  state.devices.erase(std::remove_if(state.devices.begin(), state.devices.end(),
                                     [](const cplan::Device& device) {
                                       return device.spec.state == cplan::EntityState::removed;
                                     }),
                      state.devices.end());
  state.links.erase(std::remove_if(state.links.begin(), state.links.end(),
                                   [](const cplan::Link& link) {
                                     return link.state == cplan::EntityState::removed;
                                   }),
                    state.links.end());
  state.canonicalize();
  return state;
}

}  // namespace

CPLAN_TEST(contract, conflict_edges_never_close_a_cycle) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::Device& device : scenario.state.devices) {
    device.spec.domain = cplan::FailureDomainId::from_validated("dom-all");
  }
  std::vector<cplan::Operation> operations;
  for (const char* id : {"mid-1", "mid-2"}) {
    operations.push_back(device_operation(cplan::OperationKind::device_remove, id));
    operations.push_back(device_operation(cplan::OperationKind::drain_resource, id));
    cplan::Operation clear = device_operation(cplan::OperationKind::config_clear, id);
    clear.config_key = cplan::ConfigKey::from_validated("mtu");
    operations.push_back(clear);
  }
  std::sort(operations.begin(), operations.end());
  auto analysis = cplan::derive_dependencies(scenario.state, operations, context_of(scenario));
  CPLAN_REQUIRE_OK(analysis);
  CPLAN_CHECK(analysis.value().edges.size() >= 8);
  CPLAN_CHECK(acyclic(operations, analysis.value().edges));
}

CPLAN_TEST(contract, configuration_is_cleared_before_its_device_goes) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const cplan::Operation remove = device_operation(cplan::OperationKind::device_remove, "mid-1");
  const cplan::Operation drain = device_operation(cplan::OperationKind::drain_resource, "mid-1");
  cplan::Operation clear = device_operation(cplan::OperationKind::config_clear, "mid-1");
  clear.config_key = cplan::ConfigKey::from_validated("mtu");
  auto analysis = cplan::derive_dependencies(scenario.state, {remove, clear, drain},
                                             context_of(scenario));
  CPLAN_REQUIRE_OK(analysis);
  CPLAN_CHECK(has_edge(analysis.value().edges, clear, remove));
}

CPLAN_TEST(contract, a_device_in_maintenance_comes_back_before_it_drains) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const cplan::Operation drain = device_operation(cplan::OperationKind::drain_resource, "mid-1");
  const cplan::Operation exit = device_operation(cplan::OperationKind::exit_maintenance, "mid-1");
  for (cplan::Device& device : scenario.state.devices) {
    if (device.id.str() == "mid-1") {
      device.spec.state = cplan::EntityState::in_maintenance;
    }
  }
  auto analysis = cplan::derive_dependencies(scenario.state, {drain, exit}, context_of(scenario));
  CPLAN_REQUIRE_OK(analysis);
  CPLAN_CHECK(has_edge(analysis.value().edges, exit, drain));
}

CPLAN_TEST(contract, only_the_releasing_step_precedes_a_route_removal) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Workload other = scenario.state.workloads.front();
  other.id = cplan::WorkloadId::from_validated("w-2");
  other.bindings.resize(1);  // r-1 only
  scenario.state.workloads.push_back(other);

  const cplan::Operation remove = route_operation(cplan::OperationKind::route_remove, "r-2");
  const cplan::Operation release =
      workload_operation(cplan::OperationKind::workload_set_bindings, "w-1");
  const cplan::Operation unrelated =
      workload_operation(cplan::OperationKind::workload_set_bindings, "w-2");
  const cplan::Operation requirements =
      workload_operation(cplan::OperationKind::workload_set_requirements, "w-2");
  auto analysis = cplan::derive_dependencies(
      scenario.state, {remove, release, unrelated, requirements}, context_of(scenario));
  CPLAN_REQUIRE_OK(analysis);
  CPLAN_CHECK(has_edge(analysis.value().edges, release, remove));
  CPLAN_CHECK(!has_edge(analysis.value().edges, unrelated, remove));
  CPLAN_CHECK(!has_edge(analysis.value().edges, requirements, remove));
}

CPLAN_TEST(contract, a_workload_is_rebound_once_however_many_routes_go) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredRoute& route : scenario.target.routes) {
    route.action = cplan::DesiredAction::remove;
  }
  scenario.target.workloads.clear();
  auto derived =
      cplan::derive_operations(scenario.state, scenario.target, context_of(scenario));
  CPLAN_REQUIRE_OK(derived);
  std::size_t rebound = 0;
  for (const cplan::Operation& operation : derived.value().operations) {
    if (operation.kind == cplan::OperationKind::workload_set_bindings) {
      ++rebound;
      CPLAN_CHECK(operation.bindings.empty());
    }
  }
  CPLAN_CHECK_EQ(rebound, static_cast<std::size_t>(1));
}

CPLAN_TEST(contract, an_available_compensation_restores_the_state) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::CurrentStateSnapshot& state = scenario.state;
  cplan::Device drained = state.devices.front();
  drained.id = cplan::DeviceId::from_validated("s-1");
  drained.spec.domain = cplan::FailureDomainId::from_validated("dom-s");
  drained.spec.state = cplan::EntityState::draining;
  for (cplan::MaintenanceWindow& window : drained.maintenance_windows) {
    window.id = cplan::WindowId::from_validated("mw-s-1");
  }
  state.devices.push_back(drained);
  cplan::Device serviced = drained;
  serviced.id = cplan::DeviceId::from_validated("s-2");
  serviced.spec.state = cplan::EntityState::in_maintenance;
  state.devices.push_back(serviced);
  cplan::Route loose = state.routes.front();
  loose.id = cplan::RouteId::from_validated("r-3");
  state.routes.push_back(loose);
  cplan::ConfigEntry config;
  config.device = cplan::DeviceId::from_validated("mid-1");
  config.key = cplan::ConfigKey::from_validated("mtu");
  config.value_code = "1500";
  state.configs.push_back(config);
  cplan::PolicyObject policy;
  policy.id = cplan::PolicyId::from_validated("p-1");
  policy.value_code = "x";
  state.policies.push_back(policy);
  state.canonicalize();
  CPLAN_REQUIRE_OK(state.validate());
  scenario.evidence = evidence_for(state);

  using Kind = cplan::OperationKind;
  std::vector<cplan::Operation> operations;
  cplan::Operation add_device = device_operation(Kind::device_add, "new-1");
  add_device.device_spec = state.devices.front().spec;
  operations.push_back(add_device);
  operations.push_back(device_operation(Kind::device_remove, "s-1"));
  operations.push_back(device_operation(Kind::drain_resource, "mid-1"));
  operations.push_back(device_operation(Kind::enter_maintenance, "s-1"));
  operations.push_back(device_operation(Kind::exit_maintenance, "s-1"));
  operations.push_back(device_operation(Kind::exit_maintenance, "s-2"));
  cplan::Operation capacity = device_operation(Kind::device_set_capacity, "mid-1");
  capacity.capacity = cplan::CapacityUnits(777);
  operations.push_back(capacity);
  operations.push_back(device_operation(Kind::device_set_windows, "mid-1"));
  cplan::Operation set_config = device_operation(Kind::config_set, "mid-1");
  set_config.config_key = config.key;
  set_config.value_code = "9000";
  operations.push_back(set_config);
  cplan::Operation clear_config = device_operation(Kind::config_clear, "mid-1");
  clear_config.config_key = config.key;
  operations.push_back(clear_config);
  cplan::Operation add_link;
  add_link.kind = Kind::link_add;
  add_link.link = cplan::LinkId::from_validated("l-new");
  add_link.link_spec = state.links.front().spec;
  operations.push_back(add_link);
  cplan::Operation remove_link;
  remove_link.kind = Kind::link_remove;
  remove_link.link = state.links.front().id;
  operations.push_back(remove_link);
  cplan::Operation link_capacity;
  link_capacity.kind = Kind::link_set_capacity;
  link_capacity.link = state.links.front().id;
  link_capacity.link_spec = state.links.front().spec;
  link_capacity.link_spec.capacity = cplan::CapacityUnits(12345);
  link_capacity.capacity = cplan::CapacityUnits(12345);
  operations.push_back(link_capacity);
  cplan::Operation add_route = route_operation(Kind::route_add, "r-new");
  add_route.route_spec = loose.spec;
  add_route.route_state = cplan::RouteState::active;
  operations.push_back(add_route);
  operations.push_back(route_operation(Kind::route_remove, "r-3"));
  cplan::Operation state_change = route_operation(Kind::route_set_state, "r-1");
  state_change.route_state = cplan::RouteState::inactive;
  operations.push_back(state_change);
  cplan::Operation path = route_operation(Kind::route_set_path, "r-3");
  path.route_spec = state.find_route(cplan::RouteId::from_validated("r-2"))->spec;
  operations.push_back(path);
  cplan::Operation add_workload = workload_operation(Kind::workload_add, "w-new");
  operations.push_back(add_workload);
  operations.push_back(workload_operation(Kind::workload_remove, "w-1"));
  operations.push_back(workload_operation(Kind::workload_set_bindings, "w-1"));
  operations.push_back(workload_operation(Kind::workload_set_requirements, "w-1"));
  cplan::Operation bind;
  bind.kind = Kind::policy_bind;
  bind.policy = policy.id;
  bind.value_code = "y";
  operations.push_back(bind);
  bind.policy = cplan::PolicyId::from_validated("p-new");
  operations.push_back(bind);
  cplan::Operation unbind;
  unbind.kind = Kind::policy_unbind;
  unbind.policy = policy.id;
  operations.push_back(unbind);

  const cplan::EvaluationContext context = context_of(scenario);
  const cplan::CurrentStateSnapshot before = comparable(state);
  std::size_t available = 0;
  for (const cplan::Operation& operation : operations) {
    const auto applied = cplan::apply_operation(state, operation, context);
    CPLAN_REQUIRE_OK(applied);
    const cplan::Compensation compensation =
        cplan::derive_compensation(state, operation, context);
    if (!compensation.available) {
      CPLAN_CHECK(compensation.kind == cplan::CompensationKind::manual);
      CPLAN_CHECK(!compensation.note_code.empty());
      continue;
    }
    ++available;
    const auto undone =
        cplan::apply_operation(applied.value().state, compensation.inverse, context);
    if (!undone.ok()) {
      cplan_test::report_failure(__FILE__, __LINE__,
                                 operation.to_string() + ": the available compensation is refused: " +
                                     undone.status().to_string());
      continue;
    }
    if (!(comparable(undone.value().state) == before)) {
      cplan_test::report_failure(__FILE__, __LINE__,
                                 operation.to_string() + ": the compensation leaves another state");
    }
  }
  CPLAN_CHECK_GT(available, static_cast<std::size_t>(15));
}

CPLAN_TEST(contract, undoing_requirements_does_not_ask_for_the_old_bindings) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const cplan::EvaluationContext context = context_of(scenario);
  const cplan::Operation lower =
      workload_operation(cplan::OperationKind::workload_set_requirements, "w-1");
  const cplan::Compensation compensation =
      cplan::derive_compensation(scenario.state, lower, context);
  CPLAN_REQUIRE(compensation.available);

  // Another step moved the workload in the meantime.
  cplan::CurrentStateSnapshot later = scenario.state;
  later.workloads.front().bindings.resize(1);
  auto undone = cplan::apply_operation(later, compensation.inverse, context);
  CPLAN_REQUIRE_OK(undone);
  for (const cplan::Condition& condition :
       cplan::derive_postconditions(later, compensation.inverse, context)) {
    const auto satisfied = cplan::evaluate_condition(undone.value().state, condition, context);
    CPLAN_REQUIRE_OK(satisfied);
    CPLAN_CHECK(satisfied.value());
  }
}

CPLAN_TEST(contract, a_declared_risk_never_wraps) {
  cplan::Operation operation = device_operation(cplan::OperationKind::device_remove, "mid-1");
  operation.risk = cplan::RiskScore(std::numeric_limits<std::uint32_t>::max() - 5);
  CPLAN_CHECK_EQ(cplan::derive_risk(operation).value(), std::numeric_limits<std::uint32_t>::max());
}
