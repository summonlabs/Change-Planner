// Promises of README.md, docs/ARCHITECTURE.md and docs/CLI.md about the planner:
// a plan is found when one exists, a refusal names the true reason, and every
// input that takes part in a decision is looked at.
#include <algorithm>
#include <cstdint>
#include <functional>
#include <set>
#include <string>
#include <vector>

#include "change_planner/model/evaluate.hpp"
#include "change_planner/plan/generate.hpp"
#include "change_planner/plan/graph.hpp"
#include "change_planner/plan/verify.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

namespace {

using cplan_test::evidence_for;
using cplan_test::hard_violation_count;
using cplan_test::make_ladder;
using cplan_test::refresh_request;
using cplan_test::Rng;
using cplan_test::run_plan;
using cplan_test::Scenario;
using cplan_test::TopologyOptions;

cplan::DeviceId device_id(const std::string& text) { return cplan::DeviceId::from_validated(text); }
cplan::RouteId route_id(const std::string& text) { return cplan::RouteId::from_validated(text); }
cplan::WorkloadId workload_id(const std::string& text) {
  return cplan::WorkloadId::from_validated(text);
}

cplan::RouteBinding binding(const std::string& route, bool active, std::uint64_t demand) {
  cplan::RouteBinding value;
  value.route = route_id(route);
  value.active = active;
  value.demand = cplan::DemandUnits(demand);
  return value;
}

cplan::Workload workload(const std::string& id, std::vector<cplan::RouteBinding> bindings) {
  cplan::Workload value;
  value.id = workload_id(id);
  value.bindings = std::move(bindings);
  return value;
}

// Takes the state over: evidence and target follow it, nothing is requested yet.
void adopt_state(Scenario& scenario) {
  scenario.state.canonicalize();
  scenario.evidence = evidence_for(scenario.state);
  scenario.target =
      cplan::target_from_state(scenario.state, cplan::TargetRevision(7), "contract");
}

cplan::DesiredWorkload& desired_workload(Scenario& scenario, const std::string& id) {
  for (cplan::DesiredWorkload& entry : scenario.target.workloads) {
    if (entry.id.str() == id) {
      return entry;
    }
  }
  throw cplan_test::TestAbort();
}

cplan::DesiredDevice& desired_device(Scenario& scenario, const std::string& id) {
  for (cplan::DesiredDevice& entry : scenario.target.devices) {
    if (entry.id.str() == id) {
      return entry;
    }
  }
  throw cplan_test::TestAbort();
}

// A device that carries nothing, so that only its own rules decide about it.
cplan::Device spare_device(const Scenario& scenario, const std::string& id,
                           const std::string& domain) {
  cplan::Device device = *scenario.state.find_device(device_id("mid-1"));
  device.id = device_id(id);
  device.spec.domain = cplan::FailureDomainId::from_validated(domain);
  for (cplan::MaintenanceWindow& window : device.maintenance_windows) {
    window.id = cplan::WindowId::from_validated("mw-" + id);
  }
  return device;
}

struct Move {
  std::string id;
  std::uint64_t before;
  std::uint64_t after;
};

// Workloads that share the links of route r-1 (100 units each) and change their
// demand; the first `contracted` of them must carry `required` units together.
Scenario shared_link(const std::vector<Move>& moves, std::size_t contracted,
                     std::uint64_t required) {
  TopologyOptions options;
  options.link_capacity = cplan::CapacityUnits(100);
  Scenario scenario = make_ladder(options);
  scenario.state.workloads.clear();
  for (const Move& move : moves) {
    scenario.state.workloads.push_back(
        workload(move.id, {binding("r-1", true, move.before)}));
  }
  adopt_state(scenario);
  for (const Move& move : moves) {
    desired_workload(scenario, move.id).bindings = {binding("r-1", true, move.after)};
  }
  if (contracted != 0) {
    cplan::NetworkContract contract;
    contract.id = cplan::ContractId::from_validated("c-shared");
    for (std::size_t i = 0; i < contracted; ++i) {
      contract.workloads.push_back(workload_id(moves[i].id));
    }
    contract.required_units = cplan::CapacityUnits(required);
    scenario.constraints.contracts.push_back(contract);
  }
  refresh_request(scenario);
  return scenario;
}

cplan::EvaluationContext context_of(const Scenario& scenario) {
  return cplan::EvaluationContext{scenario.request.planning_instant, &scenario.request.constraints,
                                  &scenario.request.evidence, &scenario.request.state};
}

// Tries every order of the derived operations, one by one, without any
// shortcut.
bool some_order_is_safe(const Scenario& scenario) {
  const cplan::EvaluationContext context = context_of(scenario);
  auto derived = cplan::derive_operations(scenario.request.state, scenario.request.target, context);
  if (!derived.ok()) {
    return false;
  }
  const std::vector<cplan::Operation> operations = derived.value().operations;
  std::vector<char> used(operations.size(), 0);
  std::function<bool(const cplan::CurrentStateSnapshot&, std::size_t)> search =
      [&](const cplan::CurrentStateSnapshot& state, std::size_t count) {
        if (count == operations.size()) {
          return true;
        }
        for (std::size_t i = 0; i < operations.size(); ++i) {
          if (used[i] != 0) {
            continue;
          }
          bool possible = true;
          for (const cplan::Condition& condition :
               cplan::derive_preconditions(state, operations[i], context)) {
            const auto satisfied = cplan::evaluate_condition(state, condition, context);
            possible = possible && satisfied.ok() && satisfied.value();
          }
          if (!possible) {
            continue;
          }
          const auto applied = cplan::apply_operation(state, operations[i], context);
          if (!applied.ok() || !cplan::state_is_safe(applied.value().state, context)) {
            continue;
          }
          used[i] = 1;
          const bool found = search(applied.value().state, count + 1);
          used[i] = 0;
          if (found) {
            return true;
          }
        }
        return false;
      };
  return search(scenario.request.state, 0);
}

void check_plan(const cplan::PlanResult& result, const Scenario& scenario) {
  if (!result.ok()) {
    cplan_test::report_failure(__FILE__, __LINE__, result.refusal().explain());
    throw cplan_test::TestAbort();
  }
  const cplan::VerificationReport report =
      cplan::verify_plan(result.plan(), scenario.request, true);
  CPLAN_CHECK(report.ok);
}

}  // namespace

CPLAN_TEST(contract, finds_an_order_that_every_strategy_misses) {
  // w-p has to grow before w-q may leave (contract), and there is room for that
  // only while neither w-a nor w-z has grown. Whichever end of the canonical
  // order a strategy starts from, it runs into a dead end.
  Scenario scenario = shared_link(
      {{"w-p", 30, 60}, {"w-q", 30, 0}, {"w-a", 0, 20}, {"w-z", 0, 20}}, 2, 60);
  CPLAN_REQUIRE(some_order_is_safe(scenario));
  check_plan(run_plan(scenario), scenario);
}

CPLAN_TEST(contract, every_interleaving_of_every_stage_is_proven) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(link.spec.capacity.value() + 1);
  }
  for (const char* id : {"p-1", "p-2", "p-3"}) {
    scenario.target.policies.push_back(cplan::DesiredPolicy{
        cplan::DesiredAction::ensure, cplan::PolicyId::from_validated(id),
        cplan::PolicyTarget{cplan::PolicyScope::global, std::string()}, "x", true});
  }
  refresh_request(scenario);
  for (std::uint32_t width = 2; width <= 5; ++width) {
    scenario.request.limits.max_stage_width = width;
    const cplan::PlanResult result = run_plan(scenario);
    check_plan(result, scenario);
    for (const cplan::Stage& stage : result.plan().stages) {
      std::uint64_t interleavings = 1;
      for (std::size_t i = 2; i <= stage.steps.size(); ++i) {
        interleavings *= i;
      }
      CPLAN_CHECK_EQ(stage.verified_permutations, interleavings);
      CPLAN_CHECK_EQ(stage.verified_applications, interleavings * stage.steps.size());
    }
  }
}

CPLAN_TEST(contract, agrees_with_an_exhaustive_search_on_small_cases) {
  // The first three moves are held together by a contract; the names put the
  // other three around them in the canonical order.
  const std::vector<std::string> names = {"w-c", "w-d", "w-e", "w-a", "w-b", "w-f"};
  std::uint32_t possible = 0;
  std::uint32_t impossible = 0;
  std::uint32_t wrong = 0;
  for (std::uint64_t seed = 1; seed <= 150; ++seed) {
    Rng rng(seed * 6151);
    std::vector<Move> moves;
    std::uint64_t before = 0;
    std::uint64_t after = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
      Move move;
      move.id = names[i];
      // Loads that nearly fill the link before and after leave few safe orders.
      move.before = std::min<std::uint64_t>(10ull * rng.next_bounded(5), 100 - before);
      move.after = std::min<std::uint64_t>(10ull * rng.next_bounded(5), 100 - after);
      before += move.before;
      after += move.after;
      moves.push_back(move);
    }
    const std::uint64_t required =
        std::min(moves[0].before + moves[1].before + moves[2].before,
                 moves[0].after + moves[1].after + moves[2].after);
    Scenario scenario = shared_link(moves, 3, required);
    const bool expected = some_order_is_safe(scenario);
    const cplan::PlanResult result = run_plan(scenario);
    if (expected) {
      ++possible;
    } else {
      ++impossible;
    }
    if (result.ok() != expected ||
        (result.ok() && !cplan::verify_plan(result.plan(), scenario.request, true).ok) ||
        (!result.ok() && result.refusal().code != cplan::RefusalCode::no_safe_ordering)) {
      ++wrong;
    }
  }
  CPLAN_CHECK_GT(possible, 10u);
  CPLAN_CHECK_GT(impossible, 5u);
  CPLAN_CHECK_EQ(wrong, 0u);
}

CPLAN_TEST(contract, agrees_with_an_exhaustive_search_when_capacity_moves_too) {
  const std::vector<std::string> names = {"w-c", "w-d", "w-a", "w-f"};
  std::uint32_t possible = 0;
  std::uint32_t impossible = 0;
  std::uint32_t wrong = 0;
  for (std::uint64_t seed = 1; seed <= 150; ++seed) {
    Rng rng(seed * 7877);
    std::vector<Move> moves;
    std::uint64_t before = 0;
    std::uint64_t after = 0;
    for (const std::string& name : names) {
      Move move;
      move.id = name;
      move.before = std::min<std::uint64_t>(10ull * rng.next_bounded(6), 100 - before);
      move.after = 10ull * rng.next_bounded(6);
      before += move.before;
      after += move.after;
      moves.push_back(move);
    }
    const std::uint64_t required =
        std::min(moves[0].before + moves[1].before, moves[0].after + moves[1].after);
    Scenario scenario = shared_link(moves, 2, required);
    // The link and the device end up with little more than the load needs.
    for (cplan::DesiredLink& link : scenario.target.links) {
      if (link.id.str() == "l-a1") {
        link.spec.capacity = cplan::CapacityUnits(after + 10ull * rng.next_bounded(3));
      } else if (link.id.str() == "l-1b") {
        link.spec.capacity = cplan::CapacityUnits(std::max<std::uint64_t>(after, 100));
      }
    }
    desired_device(scenario, "ep-a").spec.termination_capacity =
        cplan::CapacityUnits(after + 10ull * rng.next_bounded(3));
    refresh_request(scenario);
    const bool expected = some_order_is_safe(scenario);
    const cplan::PlanResult result = run_plan(scenario);
    if (expected) {
      ++possible;
    } else {
      ++impossible;
    }
    if (result.ok() != expected ||
        (result.ok() && !cplan::verify_plan(result.plan(), scenario.request, true).ok) ||
        (!result.ok() && result.refusal().code != cplan::RefusalCode::no_safe_ordering)) {
      ++wrong;
    }
  }
  CPLAN_CHECK_GT(possible, 10u);
  CPLAN_CHECK_GT(impossible, 5u);
  CPLAN_CHECK_EQ(wrong, 0u);
}

CPLAN_TEST(contract, removes_two_devices_of_one_domain) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.constraints = cplan::default_constraints(cplan::Permille(0), 2, 1);
  for (const char* id : {"s-1", "s-2"}) {
    cplan::Device spare = spare_device(scenario, id, "dom-s");
    spare.spec.max_concurrent_changes = 2;
    scenario.state.devices.push_back(spare);
  }
  adopt_state(scenario);
  desired_device(scenario, "s-1").action = cplan::DesiredAction::remove;
  desired_device(scenario, "s-2").action = cplan::DesiredAction::remove;
  refresh_request(scenario);
  check_plan(run_plan(scenario), scenario);
}

CPLAN_TEST(contract, moves_a_device_from_maintenance_to_draining) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Device spare = spare_device(scenario, "s-1", "dom-s");
  spare.spec.state = cplan::EntityState::in_maintenance;
  scenario.state.devices.push_back(spare);
  adopt_state(scenario);
  desired_device(scenario, "s-1").spec.state = cplan::EntityState::draining;
  refresh_request(scenario);
  check_plan(run_plan(scenario), scenario);
}

CPLAN_TEST(contract, removes_a_device_together_with_its_configuration) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.state.devices.push_back(spare_device(scenario, "s-1", "dom-s"));
  cplan::ConfigEntry entry;
  entry.device = device_id("s-1");
  entry.key = cplan::ConfigKey::from_validated("mtu");
  entry.value_code = "9000";
  scenario.state.configs.push_back(entry);
  adopt_state(scenario);
  desired_device(scenario, "s-1").action = cplan::DesiredAction::remove;
  scenario.target.configs.front().action = cplan::DesiredAction::remove;
  refresh_request(scenario);
  check_plan(run_plan(scenario), scenario);
}

CPLAN_TEST(contract, configuration_of_a_removed_device_does_not_block_planning) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Device gone = spare_device(scenario, "s-1", "dom-s");
  gone.spec.state = cplan::EntityState::removed;
  scenario.state.devices.push_back(gone);
  cplan::ConfigEntry entry;
  entry.device = device_id("s-1");
  entry.key = cplan::ConfigKey::from_validated("mtu");
  entry.value_code = "9000";
  scenario.state.configs.push_back(entry);
  adopt_state(scenario);
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  CPLAN_CHECK(result.plan().steps.empty());
}

CPLAN_TEST(contract, removes_a_route_together_with_its_workload) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Route route = *scenario.state.find_route(route_id("r-1"));
  route.id = route_id("r-3");
  scenario.state.routes.push_back(route);
  scenario.state.workloads.push_back(workload("w-3", {binding("r-3", true, 10)}));
  adopt_state(scenario);
  desired_workload(scenario, "w-3").action = cplan::DesiredAction::remove;
  for (cplan::DesiredRoute& desired : scenario.target.routes) {
    if (desired.id.str() == "r-3") {
      desired.action = cplan::DesiredAction::remove;
    }
  }
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  check_plan(result, scenario);
  CPLAN_CHECK_EQ(result.plan().steps.size(), static_cast<std::size_t>(2));
}

CPLAN_TEST(contract, removes_two_routes_of_one_workload) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Route route = *scenario.state.find_route(route_id("r-1"));
  std::vector<cplan::RouteBinding> bindings;
  for (const char* id : {"r-3", "r-4", "r-5"}) {
    route.id = route_id(id);
    scenario.state.routes.push_back(route);
    bindings.push_back(binding(id, true, 10));
  }
  scenario.state.workloads.push_back(workload("w-3", bindings));
  adopt_state(scenario);
  scenario.target.workloads.clear();
  for (cplan::DesiredRoute& desired : scenario.target.routes) {
    if (desired.id.str() == "r-3" || desired.id.str() == "r-4") {
      desired.action = cplan::DesiredAction::remove;
    }
  }
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  check_plan(result, scenario);
  CPLAN_CHECK_EQ(result.plan().steps.size(), static_cast<std::size_t>(3));
}

CPLAN_TEST(contract, a_change_of_the_reserve_is_reached_or_refused) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.target.links.front().spec.reserved = cplan::CapacityUnits(500);
  desired_device(scenario, "mid-1").spec.termination_reserved = cplan::CapacityUnits(700);
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  if (!result.ok()) {
    CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::unsatisfiable_target);
    return;
  }
  auto reached = cplan_test::apply_plan(result.plan(), scenario.request);
  CPLAN_REQUIRE_OK(reached);
  CPLAN_CHECK_EQ(reached.value().find_link(scenario.target.links.front().id)->spec.reserved.value(),
                 static_cast<std::uint64_t>(500));
  CPLAN_CHECK_EQ(
      reached.value().find_device(device_id("mid-1"))->spec.termination_reserved.value(),
      static_cast<std::uint64_t>(700));
}

CPLAN_TEST(contract, capability_gate_covers_routes_the_plan_creates) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::DesiredRoute route;
  for (const cplan::DesiredRoute& entry : scenario.target.routes) {
    if (entry.id.str() == "r-1") {
      route = entry;
    }
  }
  route.id = route_id("r-3");
  scenario.target.routes.push_back(route);
  cplan::DesiredWorkload added;
  added.id = workload_id("w-3");
  added.bindings = {binding("r-3", true, 10)};
  scenario.target.workloads.push_back(added);
  refresh_request(scenario);
  check_plan(run_plan(scenario), scenario);  // control: every device supports it

  for (cplan::CapabilityEvidence& entry : scenario.request.evidence.devices) {
    if (entry.device.str() == "ep-a") {
      entry.capabilities = cplan::CapabilitySet(
          entry.capabilities.mask() &
          ~static_cast<std::uint32_t>(cplan::ChangeCapability::workload_binding));
    }
  }
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(!result.ok());
  CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::capability_missing);
}

CPLAN_TEST(contract, adds_a_device_a_link_a_route_and_a_workload) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::DesiredDevice device = desired_device(scenario, "mid-1");
  device.id = device_id("new-1");
  device.spec.domain = cplan::FailureDomainId::from_validated("dom-new");
  scenario.target.devices.push_back(device);
  cplan::DesiredLink link = scenario.target.links.front();
  link.id = cplan::LinkId::from_validated("l-new");
  link.spec.endpoint_a = device_id("ep-a");
  link.spec.endpoint_b = device_id("new-1");
  scenario.target.links.push_back(link);
  cplan::DesiredRoute route;
  route.id = route_id("r-new");
  route.spec.source = device_id("ep-a");
  route.spec.sink = device_id("new-1");
  route.spec.path = {link.id};
  scenario.target.routes.push_back(route);
  cplan::DesiredWorkload added;
  added.id = workload_id("w-new");
  added.bindings = {binding("r-new", true, 10)};
  added.requirements.require_connectivity = true;
  scenario.target.workloads.push_back(added);
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  check_plan(result, scenario);
  CPLAN_CHECK_EQ(result.plan().steps.size(), static_cast<std::size_t>(4));
}

CPLAN_TEST(contract, capability_gate_covers_the_device_of_an_unbound_policy) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::PolicyObject policy;
  policy.id = cplan::PolicyId::from_validated("p-1");
  policy.target = cplan::PolicyTarget{cplan::PolicyScope::device, "mid-1"};
  policy.value_code = "x";
  scenario.state.policies.push_back(policy);
  adopt_state(scenario);
  scenario.target.policies.front().action = cplan::DesiredAction::remove;
  refresh_request(scenario);
  for (cplan::CapabilityEvidence& entry : scenario.request.evidence.devices) {
    if (entry.device.str() == "mid-1") {
      entry.capabilities = cplan::CapabilitySet(
          entry.capabilities.mask() &
          ~static_cast<std::uint32_t>(cplan::ChangeCapability::policy_bind));
    }
  }
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(!result.ok());
  CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::capability_missing);
}

CPLAN_TEST(contract, window_shift_covers_every_touched_device) {
  TopologyOptions options;
  options.with_exclusions = true;  // excluded until 500 ns after the instant
  Scenario scenario = make_ladder(options);
  cplan::DesiredConfig config;
  config.device = device_id("mid-1");
  config.key = cplan::ConfigKey::from_validated("mtu");
  config.value_code = "9000";
  scenario.target.configs.push_back(config);
  refresh_request(scenario);
  scenario.request.limits.allow_window_shift = true;
  const cplan::PlanResult result = run_plan(scenario);
  check_plan(result, scenario);
  CPLAN_CHECK(result.diagnostics.window_shift_applied);
  CPLAN_CHECK_EQ(result.plan().planning_instant.value(), options.instant.value() + 500);
}

CPLAN_TEST(contract, window_shift_accepts_a_window_the_plan_opens) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Device spare = spare_device(scenario, "s-1", "dom-s");
  const std::vector<cplan::MaintenanceWindow> windows = spare.maintenance_windows;
  spare.maintenance_windows.clear();
  scenario.state.devices.push_back(spare);
  adopt_state(scenario);
  desired_device(scenario, "s-1").maintenance_windows = windows;
  desired_device(scenario, "s-1").spec.state = cplan::EntityState::draining;
  refresh_request(scenario);
  check_plan(run_plan(scenario), scenario);  // control: possible at the requested instant

  scenario.request.limits.allow_window_shift = true;
  const cplan::PlanResult result = run_plan(scenario);
  check_plan(result, scenario);
  CPLAN_CHECK(!result.diagnostics.window_shift_applied);
}

CPLAN_TEST(contract, window_shift_asks_only_for_enforced_obligations) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::Device spare = spare_device(scenario, "s-1", "dom-s");
  spare.maintenance_windows.clear();
  scenario.state.devices.push_back(spare);
  adopt_state(scenario);
  desired_device(scenario, "s-1").spec.state = cplan::EntityState::draining;
  for (cplan::ConstraintItem& item : scenario.constraints.items) {
    if (item.kind == cplan::ConstraintKind::maintenance_window) {
      item.enabled = false;
    }
  }
  refresh_request(scenario);
  scenario.request.limits.allow_window_shift = true;
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_CHECK(result.ok() ||
              result.refusal().summary_code != std::string("no-permitted-maintenance-instant"));
}

CPLAN_TEST(contract, an_exhausted_proof_budget_is_never_called_impossible) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(link.spec.capacity.value() + 1);
  }
  refresh_request(scenario);
  scenario.request.limits.max_candidates = 1;
  std::uint32_t refused = 0;
  for (std::uint64_t budget = 1; budget <= 70; ++budget) {
    scenario.request.limits.max_permutation_checks = budget;
    scenario.request.limits.max_states_visited = 2000000;
    const cplan::PlanResult permutations = run_plan(scenario);
    scenario.request.limits.max_permutation_checks = 2000000;
    scenario.request.limits.max_states_visited = budget * 2;
    const cplan::PlanResult states = run_plan(scenario);
    for (const cplan::PlanResult* result : {&permutations, &states}) {
      if (!result->ok()) {
        ++refused;
        CPLAN_CHECK(result->refusal().code == cplan::RefusalCode::search_limit_exceeded);
      }
    }
  }
  CPLAN_CHECK_GT(refused, 10u);
}

CPLAN_TEST(contract, an_exhausted_attempt_budget_keeps_the_finished_candidate) {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredLink& link : scenario.target.links) {
    link.spec.capacity = cplan::CapacityUnits(link.spec.capacity.value() + 1);
  }
  refresh_request(scenario);
  scenario.request.limits.max_scheduling_attempts = 1;
  const cplan::PlanResult result = run_plan(scenario);
  check_plan(result, scenario);
  CPLAN_CHECK_EQ(result.diagnostics.scheduling_attempts, static_cast<std::uint64_t>(1));
}

CPLAN_TEST(contract, a_cancelled_run_publishes_nothing_even_without_steps) {
  cplan::StopSource source;
  source.request_stop();
  Scenario converged = make_ladder(TopologyOptions{});
  const cplan::PlanResult nothing = cplan::generate_plan(converged.request, source.token());
  CPLAN_REQUIRE(!nothing.ok());
  CPLAN_CHECK(nothing.refusal().code == cplan::RefusalCode::cancelled);

  // The same for a run that would be refused for another reason: the search for
  // the blocking obligations did not take place, so nothing may be said about it.
  Scenario unsafe = make_ladder(TopologyOptions{});
  for (cplan::ConstraintItem& item : unsafe.request.constraints.items) {
    item.headroom = cplan::Permille(1000);
  }
  const cplan::PlanResult refused = cplan::generate_plan(unsafe.request, source.token());
  CPLAN_REQUIRE(!refused.ok());
  CPLAN_CHECK(refused.refusal().code == cplan::RefusalCode::cancelled);
}

CPLAN_TEST(contract, the_order_of_a_list_is_no_change) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const std::vector<cplan::FailureDomainId> transit = {
      cplan::FailureDomainId::from_validated("dom-x"),
      cplan::FailureDomainId::from_validated("dom-y")};
  scenario.state.links.front().spec.transit_domains = transit;
  adopt_state(scenario);
  refresh_request(scenario);
  for (cplan::DesiredLink& link : scenario.request.target.links) {
    std::reverse(link.spec.transit_domains.begin(), link.spec.transit_domains.end());
  }
  for (cplan::DesiredWorkload& entry : scenario.request.target.workloads) {
    std::reverse(entry.bindings.begin(), entry.bindings.end());
  }
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(result.ok());
  CPLAN_CHECK(result.plan().steps.empty());
  CPLAN_CHECK(cplan::verify_plan(result.plan(), scenario.request, true).ok);
}

CPLAN_TEST(contract, a_plan_never_says_that_no_order_exists) {
  // The strategies that start with w-a run into a dead end, reverse-canonical
  // does not.
  Scenario scenario = shared_link({{"w-p", 30, 60}, {"w-q", 30, 0}, {"w-a", 0, 20}}, 2, 60);
  const cplan::PlanResult result = run_plan(scenario);
  check_plan(result, scenario);
  CPLAN_CHECK(!result.plan().rejected.empty());
  for (const cplan::RejectedAlternative& alternative : result.plan().rejected) {
    CPLAN_CHECK(alternative.detail.find("no safe ordering exists") == std::string::npos);
  }
}

CPLAN_TEST(contract, a_target_that_builds_on_what_it_removes_is_unsatisfiable) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.state.devices.push_back(spare_device(scenario, "s-1", "dom-s"));
  adopt_state(scenario);
  desired_device(scenario, "s-1").action = cplan::DesiredAction::remove;
  cplan::DesiredLink link = scenario.target.links.front();
  link.id = cplan::LinkId::from_validated("l-new");
  link.spec.endpoint_b = device_id("s-1");
  scenario.target.links.push_back(link);
  refresh_request(scenario);
  const cplan::PlanResult on_device = run_plan(scenario);
  CPLAN_REQUIRE(!on_device.ok());
  CPLAN_CHECK(on_device.refusal().code == cplan::RefusalCode::unsatisfiable_target);

  Scenario unknown = make_ladder(TopologyOptions{});
  desired_workload(unknown, "w-1").bindings.push_back(binding("r-nowhere", false, 0));
  refresh_request(unknown);
  const cplan::PlanResult on_route = run_plan(unknown);
  CPLAN_REQUIRE(!on_route.ok());
  CPLAN_CHECK(on_route.refusal().code == cplan::RefusalCode::unsatisfiable_target);
}
