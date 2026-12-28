// Promises of the constraint set and the evidence, one case for each.

#include <algorithm>

#include "change_planner/model/constraints.hpp"
#include "change_planner/model/evidence.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

CPLAN_TEST(contract, the_order_of_a_declaration_does_not_change_its_digest) {
  Scenario scenario = make_ladder(TopologyOptions{});
  const cplan::Digest constraints = scenario.constraints.digest();
  const cplan::Digest evidence = scenario.evidence.digest();
  std::reverse(scenario.constraints.items.begin(), scenario.constraints.items.end());
  std::reverse(scenario.evidence.devices.begin(), scenario.evidence.devices.end());
  CPLAN_CHECK(scenario.constraints.digest() == constraints);
  CPLAN_CHECK(scenario.evidence.digest() == evidence);
}
