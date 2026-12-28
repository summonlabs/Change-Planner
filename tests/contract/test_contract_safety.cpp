// Promises of the safety checker, one case for each.

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "change_planner/safety/checker.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

cplan::EvaluationContext context_of(const Scenario& scenario) {
  return cplan::EvaluationContext{scenario.request.planning_instant, &scenario.constraints,
                                  &scenario.evidence, &scenario.state};
}

bool reports(const Scenario& scenario, const std::string& detail_code) {
  const std::vector<cplan::Violation> violations =
      cplan::check_invariants(scenario.state, context_of(scenario));
  return std::any_of(violations.begin(), violations.end(), [&](const cplan::Violation& violation) {
    return violation.detail_code == detail_code;
  });
}

cplan::ConstraintItem* item_of(Scenario& scenario, cplan::ConstraintKind kind) {
  for (cplan::ConstraintItem& item : scenario.constraints.items) {
    if (item.kind == kind) {
      return &item;
    }
  }
  return nullptr;
}

/// A second obligation of the same kind, which sorts behind the first one.
void add_item(Scenario& scenario, cplan::ConstraintKind kind, std::uint32_t headroom,
              std::uint32_t max_domains) {
  cplan::ConstraintItem item;
  item.id = cplan::ConstraintId::from_validated("z-second");
  item.kind = kind;
  item.headroom = cplan::Permille(headroom);
  item.max_concurrent_changes = 1;
  item.max_domains_in_maintenance = max_domains;
  scenario.constraints.items.push_back(item);
  scenario.constraints.canonicalize();
}

cplan::Device& device(Scenario& scenario, const std::string& id) {
  return *std::find_if(scenario.state.devices.begin(), scenario.state.devices.end(),
                       [&id](const cplan::Device& entry) { return entry.id.str() == id; });
}

cplan::Workload workload_on(const std::string& id, const std::string& route, std::uint64_t demand) {
  cplan::Workload workload;
  workload.id = cplan::WorkloadId::from_validated(id);
  cplan::RouteBinding binding;
  binding.route = cplan::RouteId::from_validated(route);
  binding.active = true;
  binding.demand = cplan::DemandUnits(demand);
  workload.bindings.push_back(binding);
  return workload;
}

}  // namespace

CPLAN_TEST(contract, a_guarantee_counts_the_load_of_every_workload) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.state.workloads.front().requirements.min_guaranteed_capacity =
      cplan::CapacityUnits(5000);
  CPLAN_CHECK(!reports(scenario, "guarantee-shortfall"));
  // 10000 units of capacity, 100 of them used by the first workload.
  scenario.state.workloads.push_back(workload_on("w-2", "r-1", 6000));
  CPLAN_CHECK(reports(scenario, "guarantee-shortfall"));
}

CPLAN_TEST(contract, the_strictest_headroom_item_decides) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.state.workloads.push_back(workload_on("w-2", "r-1", 1500));
  CPLAN_CHECK(!reports(scenario, "link-over-committed"));
  add_item(scenario, cplan::ConstraintKind::capacity_headroom, 900, 1);
  CPLAN_CHECK(reports(scenario, "link-over-committed"));
}

CPLAN_TEST(contract, the_strictest_serialization_item_decides) {
  Scenario scenario = make_ladder(TopologyOptions{});
  item_of(scenario, cplan::ConstraintKind::change_serialization)->max_domains_in_maintenance = 3;
  device(scenario, "mid-1").spec.state = cplan::EntityState::draining;
  device(scenario, "mid-2").spec.state = cplan::EntityState::draining;
  CPLAN_CHECK(!reports(scenario, "too-many-domains-in-change"));
  add_item(scenario, cplan::ConstraintKind::change_serialization, 0, 1);
  CPLAN_CHECK(reports(scenario, "too-many-domains-in-change"));
}

CPLAN_TEST(contract, demand_over_a_forbidden_domain_loads_its_links) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.state.workloads.push_back(workload_on("w-2", "r-2", 15000));
  CPLAN_CHECK(reports(scenario, "link-over-committed"));
  // The workload may not count on the route, but the traffic is there all the same.
  scenario.state.workloads.back().requirements.forbidden_domains = {
      cplan::FailureDomainId::from_validated("dom-c")};
  CPLAN_CHECK(reports(scenario, "link-over-committed"));
}

CPLAN_TEST(contract, a_contract_sees_the_changes_that_took_its_routes_away) {
  Scenario scenario = make_ladder(TopologyOptions{});
  cplan::NetworkContract contract;
  contract.id = cplan::ContractId::from_validated("gold");
  contract.workloads = {scenario.state.workloads.front().id};
  contract.max_simultaneous_domain_maintenance = 1;
  scenario.constraints.contracts.push_back(contract);
  device(scenario, "ep-a").spec.state = cplan::EntityState::draining;
  CPLAN_CHECK(!reports(scenario, "contract-maintenance-concurrency"));
  device(scenario, "ep-b").spec.state = cplan::EntityState::draining;
  CPLAN_CHECK(reports(scenario, "contract-maintenance-concurrency"));
}

CPLAN_TEST(contract, every_path_counts_for_diversity) {
  Scenario scenario = make_ladder(TopologyOptions{});
  // 30 routes over the first path, the only disjoint one is bound last.
  cplan::Workload& workload = scenario.state.workloads.front();
  const cplan::RouteBinding last = workload.bindings.back();
  const cplan::Route first = scenario.state.routes.front();
  workload.bindings.clear();
  for (int i = 0; i < 30; ++i) {
    cplan::Route copy = first;
    copy.id = cplan::RouteId::from_validated("copy-" + std::to_string(10 + i));
    scenario.state.routes.push_back(copy);
    cplan::RouteBinding binding = last;
    binding.route = copy.id;
    workload.bindings.push_back(binding);
  }
  workload.bindings.push_back(last);
  CPLAN_CHECK_EQ(workload.requirements.min_link_disjoint_paths, std::uint32_t{2});
  CPLAN_CHECK(!reports(scenario, "insufficient-diversity"));
  CPLAN_CHECK(!reports(scenario, "diversity-proof-budget-exhausted"));
}

CPLAN_TEST(contract, headroom_holds_for_the_largest_capacity) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const std::uint64_t largest = std::numeric_limits<std::uint64_t>::max();
  for (cplan::Link& link : scenario.state.links) {
    link.spec.capacity = cplan::CapacityUnits(largest);
  }
  item_of(scenario, cplan::ConstraintKind::capacity_headroom)->headroom = cplan::Permille(500);
  scenario.state.workloads.push_back(workload_on("w-2", "r-1", largest / 4 * 3));
  CPLAN_CHECK(reports(scenario, "link-over-committed"));
}

CPLAN_TEST(contract, a_disabled_generation_binding_is_not_enforced) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.evidence.topology_generation = cplan::TopologyGeneration(1);
  scenario.evidence.boot_incarnation = cplan::BootIncarnation(1);
  CPLAN_CHECK(reports(scenario, "topology-generation-mismatch"));
  item_of(scenario, cplan::ConstraintKind::generation_binding)->enabled = false;
  CPLAN_CHECK(!reports(scenario, "topology-generation-mismatch"));
  CPLAN_CHECK(!reports(scenario, "boot-incarnation-mismatch"));
}

CPLAN_TEST(contract, the_next_window_lies_ahead) {
  cplan::Device subject;
  subject.id = cplan::DeviceId::from_validated("d-1");
  cplan::MaintenanceWindow window;
  window.id = cplan::WindowId::from_validated("past");
  window.begin = cplan::TimestampNs(10);
  window.end = cplan::TimestampNs(20);
  subject.maintenance_windows.push_back(window);
  std::string reason;
  CPLAN_CHECK(!cplan::maintenance_permitted_at(subject, cplan::TimestampNs(50), &reason));
  CPLAN_CHECK(reason.find("begins at") == std::string::npos);
  window.id = cplan::WindowId::from_validated("ahead");
  window.begin = cplan::TimestampNs(700);
  window.end = cplan::TimestampNs(800);
  subject.maintenance_windows.push_back(window);
  CPLAN_CHECK(!cplan::maintenance_permitted_at(subject, cplan::TimestampNs(50), &reason));
  CPLAN_CHECK(reason.find("begins at 700") != std::string::npos);
}
