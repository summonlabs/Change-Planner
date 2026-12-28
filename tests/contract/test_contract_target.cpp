// Promises of the target intent: what validate() refuses and what the digest
// stands for.
#include <algorithm>
#include <string>
#include <vector>

#include "change_planner/model/target.hpp"
#include "change_planner/persist/artifact.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

cplan::TargetIntent ladder_target() { return make_ladder(TopologyOptions{}).target; }

}  // namespace

CPLAN_TEST(contract, target_refuses_every_empty_identity) {
  const cplan::TargetIntent target = ladder_target();
  {
    cplan::TargetIntent broken = target;
    broken.links.front().id = cplan::LinkId{};
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::TargetIntent broken = target;
    cplan::DesiredRoute route;
    route.action = cplan::DesiredAction::remove;
    broken.routes.push_back(route);
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::TargetIntent broken = target;
    broken.workloads.front().id = cplan::WorkloadId{};
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::TargetIntent broken = target;
    broken.policies.push_back(cplan::DesiredPolicy{});
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::TargetIntent broken = target;
    broken.devices.front().maintenance_windows.front().id = cplan::WindowId{};
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
}

CPLAN_TEST(contract, target_refuses_a_reserve_above_the_capacity) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.target.links.front().spec.reserved = cplan::CapacityUnits(10001);
  refresh_request(scenario);
  CPLAN_CHECK_ERROR(scenario.request.target.validate(), cplan::ErrorCode::capacity_exceeded);
  const cplan::PlanResult result = run_plan(scenario);
  CPLAN_REQUIRE(!result.ok());
  CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::input_invalid);

  cplan::TargetIntent target = ladder_target();
  target.devices.front().spec.termination_reserved = cplan::CapacityUnits(20001);
  CPLAN_CHECK_ERROR(target.validate(), cplan::ErrorCode::capacity_exceeded);
}

CPLAN_TEST(contract, target_texts_never_make_an_artifact_unreadable) {
  Scenario scenario = make_ladder(TopologyOptions{});
  scenario.target.devices.front().maintenance_windows.front().ticket_code =
      std::string(cplan::kMaxTokenBytes + 1, 't');
  refresh_request(scenario);
  const cplan::PlanResult result = run_plan(scenario);
  if (result.ok()) {
    CPLAN_CHECK_OK(cplan::parse_plan_artifact(cplan::serialize_plan_artifact(result.plan())));
  } else {
    CPLAN_CHECK(result.refusal().code == cplan::RefusalCode::input_invalid);
  }

  const std::string text(cplan::kMaxTokenBytes + 1, 't');
  const cplan::TargetIntent target = ladder_target();
  {
    cplan::TargetIntent broken = target;
    broken.devices.front().spec.profile_code = text;
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::size_limit);
  }
  {
    cplan::TargetIntent broken = target;
    broken.devices.front().exclusions.push_back(
        cplan::ExclusionWindow{cplan::WindowId::from_validated("ex-long"), cplan::TimestampNs(1),
                               cplan::TimestampNs(2), text});
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::size_limit);
  }
  {
    cplan::TargetIntent broken = target;
    broken.workloads.front().contract_code = text;
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::size_limit);
  }
  {
    cplan::TargetIntent broken = target;
    broken.policies.push_back(cplan::DesiredPolicy{
        cplan::DesiredAction::ensure, cplan::PolicyId::from_validated("p-long"),
        cplan::PolicyTarget{cplan::PolicyScope::global, std::string()}, text, true});
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::size_limit);
  }
  {
    cplan::TargetIntent broken = target;
    broken.configs.push_back(cplan::DesiredConfig{
        cplan::DesiredAction::ensure, cplan::DeviceId::from_validated("ep-a"),
        cplan::ConfigKey::from_validated("banner"), text});
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::size_limit);
  }
}

CPLAN_TEST(contract, target_digest_is_the_same_in_any_order) {
  const cplan::TargetIntent target = ladder_target();
  const cplan::Digest expected = target.digest();
  cplan::TargetIntent reversed = target;
  std::reverse(reversed.devices.begin(), reversed.devices.end());
  std::reverse(reversed.links.begin(), reversed.links.end());
  CPLAN_CHECK_EQ(reversed.digest(), expected);
  cplan::TargetIntent nested = target;
  std::reverse(nested.workloads.front().bindings.begin(), nested.workloads.front().bindings.end());
  CPLAN_CHECK_EQ(nested.digest(), expected);
}
