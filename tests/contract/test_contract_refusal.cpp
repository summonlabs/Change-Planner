// Promises of docs/ARCHITECTURE.md "Refusals" and docs/CLI.md "Planning limits"
// about the obligations a refusal names.
#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include "change_planner/core/canonical.hpp"
#include "change_planner/plan/generate.hpp"
#include "change_planner/plan/refusal.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

namespace {

using cplan_test::make_ladder;
using cplan_test::refresh_request;
using cplan_test::run_plan;
using cplan_test::Scenario;
using cplan_test::TopologyOptions;

// The target breaks two obligations at once: the only workload loses its
// connection, and a second one asks for more than any link carries.
Scenario doubly_blocked() {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredWorkload& workload : scenario.target.workloads) {
    workload.requirements.min_link_disjoint_paths = 0;
    for (cplan::RouteBinding& binding : workload.bindings) {
      binding.active = false;
    }
  }
  cplan::DesiredWorkload heavy;
  heavy.id = cplan::WorkloadId::from_validated("w-heavy");
  cplan::RouteBinding binding;
  binding.route = cplan::RouteId::from_validated("r-1");
  binding.active = true;
  binding.demand = cplan::DemandUnits(1000000);
  heavy.bindings.push_back(binding);
  scenario.target.workloads.push_back(heavy);
  refresh_request(scenario);
  return scenario;
}

Scenario singly_blocked() {
  Scenario scenario = make_ladder(TopologyOptions{});
  for (cplan::DesiredWorkload& workload : scenario.target.workloads) {
    workload.requirements.min_link_disjoint_paths = 0;
    for (cplan::RouteBinding& binding : workload.bindings) {
      binding.active = false;
    }
  }
  refresh_request(scenario);
  return scenario;
}

bool says(const cplan::Refusal& refusal, const std::string& text) {
  return std::any_of(refusal.justification.notes.begin(), refusal.justification.notes.end(),
                     [&text](const std::string& note) {
                       return note.find(text) != std::string::npos;
                     });
}

void disable(Scenario& scenario, const cplan::ConstraintId& id) {
  for (cplan::ConstraintItem& item : scenario.request.constraints.items) {
    if (item.id == id) {
      item.enabled = false;
    }
  }
}

}  // namespace

CPLAN_TEST(contract, two_obligations_that_block_together_are_both_named) {
  const Scenario scenario = doubly_blocked();
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(!result.ok());
  const std::vector<cplan::BlockingConstraint>& blocking = result.refusal().blocking;
  CPLAN_REQUIRE(blocking.size() == 2);
  CPLAN_CHECK(blocking[0].kind == cplan::ConstraintKind::connectivity);
  CPLAN_CHECK(blocking[1].kind == cplan::ConstraintKind::capacity_headroom);
  CPLAN_CHECK(!says(result.refusal(), "structural"));

  // Irreducible: all of them relaxed unblock the plan, all but one do not.
  Scenario relaxed = scenario;
  for (const cplan::BlockingConstraint& entry : blocking) {
    disable(relaxed, entry.id);
  }
  CPLAN_CHECK(run_plan(relaxed).ok());
  for (const cplan::BlockingConstraint& kept : blocking) {
    Scenario partly = scenario;
    for (const cplan::BlockingConstraint& entry : blocking) {
      if (!(entry.id == kept.id)) {
        disable(partly, entry.id);
      }
    }
    CPLAN_CHECK(!run_plan(partly).ok());
  }
}

CPLAN_TEST(contract, a_single_blocking_obligation_is_named_alone) {
  const cplan::PlanResult result = run_plan(singly_blocked());  // control
  CPLAN_REQUIRE(!result.ok());
  CPLAN_REQUIRE(result.refusal().blocking.size() == 1);
  CPLAN_CHECK(result.refusal().blocking.front().kind == cplan::ConstraintKind::connectivity);
}

CPLAN_TEST(contract, the_core_search_keeps_its_budget_and_says_when_it_ended) {
  Scenario scenario = singly_blocked();
  for (const std::uint32_t budget : {0u, 1u, 3u, 5u}) {
    scenario.request.limits.max_core_minimisation_attempts = budget;
    const cplan::PlanResult result = run_plan(scenario);
    CPLAN_REQUIRE(!result.ok());
    CPLAN_CHECK_LE(result.diagnostics.core_minimisation_attempts,
                   static_cast<std::uint64_t>(budget));
    CPLAN_CHECK(!says(result.refusal(), "structural"));
    CPLAN_CHECK(says(result.refusal(), "budget"));
  }
}

CPLAN_TEST(contract, a_structural_block_is_called_structural) {
  // The policy is scoped to a link nobody knows: no obligation is involved.
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.target.policies.push_back(cplan::DesiredPolicy{
      cplan::DesiredAction::ensure, cplan::PolicyId::from_validated("p-ghost"),
      cplan::PolicyTarget{cplan::PolicyScope::link, "ghost"}, "x", true});
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(!result.ok());
  CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::no_safe_ordering);
  CPLAN_CHECK(result.refusal().blocking.empty());
  CPLAN_CHECK(says(result.refusal(), "structural"));
}

CPLAN_TEST(contract, a_global_reference_survives_the_codec) {
  cplan::BlockingConstraint entry;
  entry.id = cplan::ConstraintId::from_validated("default-generation-binding");
  entry.kind = cplan::ConstraintKind::generation_binding;
  entry.evidence.push_back(cplan::EntityRef::global());
  cplan::CanonicalEncoder encoder;
  entry.encode(encoder);
  cplan::CanonicalDecoder decoder(encoder.data());
  const cplan::BlockingConstraint decoded = cplan::BlockingConstraint::decode(decoder);
  CPLAN_CHECK(decoder.ok());
  CPLAN_CHECK(decoder.at_end());
  CPLAN_CHECK(decoded == entry);
}
