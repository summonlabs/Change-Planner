// Promises of the current-state snapshot: what validate() refuses, what the
// digest stands for and what the index reports.
#include <algorithm>
#include <string>
#include <vector>

#include "change_planner/model/state.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

cplan::CurrentStateSnapshot ladder_state() { return make_ladder(TopologyOptions{}).state; }

cplan::Link extra_link(const cplan::CurrentStateSnapshot& state) {
  cplan::Link link = state.links.front();
  link.id = cplan::LinkId::from_validated("l-extra");
  return link;
}

}  // namespace

CPLAN_TEST(contract, state_refuses_every_empty_identity) {
  const cplan::CurrentStateSnapshot state = ladder_state();
  {
    cplan::CurrentStateSnapshot broken = state;
    cplan::Device device = broken.devices.front();
    device.id = cplan::DeviceId{};
    broken.devices.push_back(device);
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    broken.devices.front().spec.domain = cplan::FailureDomainId{};
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    broken.devices.front().maintenance_windows.front().id = cplan::WindowId{};
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    broken.devices.front().exclusions.push_back(cplan::ExclusionWindow{
        cplan::WindowId{}, cplan::TimestampNs(1), cplan::TimestampNs(2), "nameless"});
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    cplan::Link link = extra_link(state);
    link.id = cplan::LinkId{};
    broken.links.push_back(link);
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    cplan::Route route = broken.routes.front();
    route.id = cplan::RouteId{};
    broken.routes.push_back(route);
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    broken.workloads.front().id = cplan::WorkloadId{};
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    broken.policies.push_back(cplan::PolicyObject{});
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
  {
    cplan::CurrentStateSnapshot broken = state;
    cplan::ConfigEntry entry;
    entry.device = broken.devices.front().id;
    broken.configs.push_back(entry);
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
}

CPLAN_TEST(contract, state_refuses_a_route_that_does_not_reach_its_sink) {
  const cplan::CurrentStateSnapshot state = ladder_state();
  const std::vector<std::vector<std::string>> paths = {
      {"l-a1"},                          // ends half way
      {"l-1b", "l-a1"},                  // the right links in the wrong order
      {"l-a1", "l-2b"},                  // two halves that do not meet
      {"l-a1", "l-1b", "l-2b"},          // walks past its sink
  };
  for (const std::vector<std::string>& path : paths) {
    cplan::CurrentStateSnapshot broken = state;
    broken.routes.front().spec.path.clear();
    for (const std::string& hop : path) {
      broken.routes.front().spec.path.push_back(cplan::LinkId::from_validated(hop));
    }
    CPLAN_CHECK_ERROR(broken.validate(), cplan::ErrorCode::invalid_argument);
  }
}

CPLAN_TEST(contract, state_refuses_a_device_reserve_above_its_capacity) {
  cplan::CurrentStateSnapshot state = ladder_state();
  cplan::DeviceSpec& spec = state.devices.front().spec;
  spec.termination_reserved = spec.termination_capacity;
  CPLAN_CHECK_OK(state.validate());
  spec.termination_reserved = cplan::CapacityUnits(spec.termination_capacity.value() + 1);
  CPLAN_CHECK_ERROR(state.validate(), cplan::ErrorCode::capacity_exceeded);
}

CPLAN_TEST(contract, state_refuses_window_texts_it_cannot_read_back) {
  const std::string longest(cplan::kMaxTokenBytes, 'x');
  cplan::CurrentStateSnapshot state = ladder_state();
  state.devices.front().maintenance_windows.front().ticket_code = longest;
  CPLAN_CHECK_OK(state.validate());

  state.devices.front().maintenance_windows.front().ticket_code = longest + "x";
  {
    cplan::CanonicalEncoder encoder;
    state.encode(encoder);
    cplan::CanonicalDecoder decoder(encoder.data());
    const cplan::CurrentStateSnapshot decoded = cplan::CurrentStateSnapshot::decode(decoder);
    CPLAN_CHECK(!decoder.ok());
    CPLAN_CHECK(!(decoded == state));
  }
  CPLAN_CHECK_ERROR(state.validate(), cplan::ErrorCode::size_limit);

  cplan::CurrentStateSnapshot excluded = ladder_state();
  excluded.devices.front().exclusions.push_back(
      cplan::ExclusionWindow{cplan::WindowId::from_validated("ex-long"), cplan::TimestampNs(1),
                             cplan::TimestampNs(2), longest + "x"});
  CPLAN_CHECK_ERROR(excluded.validate(), cplan::ErrorCode::size_limit);
}

CPLAN_TEST(contract, state_digest_is_the_same_in_any_order) {
  cplan::CurrentStateSnapshot state = ladder_state();
  state.links.front().spec.transit_domains = {cplan::FailureDomainId::from_validated("duct-1"),
                                              cplan::FailureDomainId::from_validated("duct-2")};
  state.canonicalize();
  const cplan::Digest expected = state.digest();

  cplan::CurrentStateSnapshot reversed = state;
  std::reverse(reversed.devices.begin(), reversed.devices.end());
  std::reverse(reversed.links.begin(), reversed.links.end());
  std::reverse(reversed.routes.begin(), reversed.routes.end());
  CPLAN_CHECK_EQ(reversed.digest(), expected);

  cplan::CurrentStateSnapshot nested = state;
  std::reverse(nested.workloads.front().bindings.begin(), nested.workloads.front().bindings.end());
  CPLAN_CHECK_EQ(nested.digest(), expected);

  cplan::CurrentStateSnapshot repeated = state;
  std::vector<cplan::FailureDomainId>& domains = repeated.links.front().spec.transit_domains;
  domains.push_back(domains.front());
  CPLAN_CHECK_EQ(repeated.digest(), expected);
}

CPLAN_TEST(contract, state_index_reports_active_bindings_only) {
  cplan::CurrentStateSnapshot state = ladder_state();
  for (cplan::RouteBinding& binding : state.workloads.front().bindings) {
    binding.active = binding.route.str() == "r-1";
  }
  const cplan::StateIndex index(state);
  CPLAN_CHECK_EQ(index.workloads_on_link(cplan::LinkId::from_validated("l-a1")).size(),
                 static_cast<std::size_t>(1));
  CPLAN_CHECK_EQ(index.workloads_on_link(cplan::LinkId::from_validated("l-a2")).size(),
                 static_cast<std::size_t>(0));
  state.workloads.front().bindings.front().active = false;
  CPLAN_CHECK_EQ(index.workloads_on_device(cplan::DeviceId::from_validated("ep-a")).size(),
                 static_cast<std::size_t>(0));
}
