#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "change_planner/cli/io.hpp"
#include "change_planner/core/json.hpp"
#include "tests/support/fixtures.hpp"
#include "tests/support/test_framework.hpp"

using namespace cplan_test;

namespace {

using cplan::JsonValue;

JsonValue example(const std::string& name) {
  auto document = cplan::cli::read_json_file(std::string(CPLAN_EXAMPLE_DATA_DIR) + "/" + name);
  CPLAN_REQUIRE_OK(document);
  return document.value();
}

// A copy of the document in which the member at `path` has another value. A step
// of the path is a member name; in an array it means the first element.
JsonValue replaced(const JsonValue& document, const std::vector<std::string>& path,
                   const JsonValue& value, std::size_t depth = 0) {
  if (depth == path.size()) {
    return value;
  }
  if (document.is_array()) {
    JsonValue::array_type elements = document.elements();
    CPLAN_REQUIRE(!elements.empty());
    elements.front() = replaced(elements.front(), path, value, depth);
    return JsonValue::make_array(std::move(elements));
  }
  JsonValue::object_type members = document.members();
  bool found = false;
  for (auto& member : members) {
    if (member.first == path[depth]) {
      member.second = replaced(member.second, path, value, depth + 1);
      found = true;
    }
  }
  if (!found) {
    CPLAN_REQUIRE(depth + 1 == path.size());
    members.emplace_back(path[depth], value);
  }
  return JsonValue::make_object(std::move(members));
}

JsonValue number(const std::string& text) {
  auto parsed = cplan::parse_json(text);
  CPLAN_REQUIRE_OK(parsed);
  return parsed.value();
}

void check_refused(const JsonValue& request, const std::vector<std::string>& path,
                   const std::string& text) {
  const auto parsed = cplan::cli::parse_plan_request(replaced(request, path, number(text)));
  if (parsed.ok()) {
    report_failure(__FILE__, __LINE__, "accepted " + text + " for '" + path.back() + "'");
    return;
  }
  CPLAN_CHECK_EQ(parsed.status().code(), cplan::ErrorCode::malformed_input);
  CPLAN_CHECK(parsed.status().message().find(path.back()) != std::string::npos);
}

}  // namespace

// CLI.md: a wrong JSON kind or an out-of-range number "is rejected with a precise
// message instead of being defaulted". 1.5 became 1, -1.5 and 1e300 the default.
CPLAN_TEST(contract, a_number_that_is_no_integer_is_refused) {
  const JsonValue request = example("ladder-request.json");
  for (const char* text : {"1.5", "-1.5", "1e300", "0.1", "18446744073709551616.0"}) {
    check_refused(request, {"state", "links", "capacity"}, text);
    check_refused(request, {"state", "workloads", "bindings", "demand"}, text);
    check_refused(request, {"state", "epoch"}, text);
    check_refused(request, {"constraints", "items", "headroom"}, text);
    check_refused(request, {"planningInstant"}, text);
  }

  // The same integer in another spelling is still read.
  const auto exponent = cplan::cli::parse_plan_request(
      replaced(request, {"state", "links", "capacity"}, number("1.5e4")));
  CPLAN_REQUIRE_OK(exponent);
  const std::vector<cplan::Link>& links = exponent.value().state.links;
  CPLAN_CHECK(std::any_of(links.begin(), links.end(), [](const cplan::Link& link) {
    return link.spec.capacity.value() == 15000;
  }));
}

// Numbers above 32 bits were cut to their low half: a requirement of 4294967296
// link-disjoint paths was planned as a requirement of none.
CPLAN_TEST(contract, an_obligation_is_never_cut_to_32_bits) {
  const JsonValue request = example("ladder-request.json");
  const std::vector<std::vector<std::string>> members = {
      {"state", "workloads", "requirements", "minLinkDisjointPaths"},
      {"state", "workloads", "requirements", "minDisjointDomains"},
      {"state", "devices", "maxConcurrentChanges"},
      {"state", "links", "latencyClass"},
      {"constraints", "items", "maxConcurrentChanges"},
      {"constraints", "items", "maxDomainsInMaintenance"},
      {"constraints", "tolerance", "topologyDrift"},
      {"constraints", "tolerance", "capacityDrift"},
      {"constraints", "tolerance", "demandDrift"},
      {"constraints", "tolerance", "maxAddedEntities"},
      {"constraints", "tolerance", "maxRemovedEntities"},
      {"limits", "maxSteps"},
      {"limits", "maxCandidates"},
      {"limits", "maxStageWidth"},
      {"limits", "maxSchedulingAttempts"},
      {"limits", "maxCoreMinimisationAttempts"},
  };
  const JsonValue complete =
      replaced(request, {"constraints", "tolerance"}, JsonValue::make_object({}));
  for (const std::vector<std::string>& path : members) {
    check_refused(complete, path, "4294967297");
  }

  const auto contract = cplan::parse_json(
      R"({"id":"c","governingPolicy":"p","items":[],"contracts":[{"id":"k","minDisjointDomains":4294967296}]})");
  CPLAN_REQUIRE_OK(contract);
  CPLAN_CHECK_ERROR(cplan::cli::parse_constraints_document(contract.value()),
                    cplan::ErrorCode::malformed_input);
  const auto maintenance = cplan::parse_json(
      R"({"id":"c","governingPolicy":"p","items":[],"contracts":[{"id":"k","maxSimultaneousDomainMaintenance":4294967297}]})");
  CPLAN_REQUIRE_OK(maintenance);
  CPLAN_CHECK_ERROR(cplan::cli::parse_constraints_document(maintenance.value()),
                    cplan::ErrorCode::malformed_input);

  const JsonValue observed = example("observed-partial.json");
  CPLAN_CHECK_ERROR(
      cplan::cli::parse_observed_execution(replaced(observed, {"attempt"}, number("4294967297"))),
      cplan::ErrorCode::malformed_input);
  CPLAN_CHECK_ERROR(cplan::cli::parse_observed_execution(
                        replaced(observed, {"observations", "attempt"}, number("4294967298"))),
                    cplan::ErrorCode::malformed_input);

  // The largest number that fits is read as it stands.
  const auto largest = cplan::cli::parse_plan_request(
      replaced(request, {"state", "links", "latencyClass"}, number("4294967295")));
  CPLAN_REQUIRE_OK(largest);
  const std::vector<cplan::Link>& links = largest.value().state.links;
  CPLAN_CHECK(std::any_of(links.begin(), links.end(), [](const cplan::Link& link) {
    return link.spec.latency_class == 4294967295u;
  }));
}

// Instants are signed: 2^63 nanoseconds became an instant before the epoch, so a
// window that never begins was open from the start.
CPLAN_TEST(contract, an_instant_beyond_the_range_is_refused) {
  const JsonValue request = example("ladder-request.json");
  const std::vector<std::vector<std::string>> members = {
      {"planningInstant"},
      {"state", "observedAt"},
      {"state", "devices", "maintenanceWindows", "begin"},
      {"target", "authoredAt"},
      {"evidence", "observedAt"},
  };
  for (const std::vector<std::string>& path : members) {
    check_refused(request, path, "9223372036854775808");
    check_refused(request, path, "18446744073709551615");
  }
  const auto exclusion = cplan::parse_json(
      R"({"topologyGeneration":1,"authority":"a","devices":[{"id":"d","domain":"x",
          "exclusions":[{"id":"w","begin":9223372036854775808,"end":9223372036854775809}]}]})");
  CPLAN_REQUIRE_OK(exclusion);
  CPLAN_CHECK_ERROR(cplan::cli::parse_state_document(exclusion.value()),
                    cplan::ErrorCode::malformed_input);

  const auto latest = cplan::cli::parse_plan_request(
      replaced(request, {"target", "authoredAt"}, number("9223372036854775807")));
  CPLAN_REQUIRE_OK(latest);
  CPLAN_CHECK_EQ(latest.value().target.authored_at.value(), std::int64_t{9223372036854775807});
}

// A plan for an instant before the epoch was shown with the instant 2^64 - 5.
CPLAN_TEST(contract, a_negative_planning_instant_is_shown_as_it_is) {
  cplan::Plan plan;
  plan.id = cplan::PlanId::from_validated("plan-early");
  plan.planning_instant = cplan::TimestampNs(-5);
  const JsonValue document = cplan::cli::plan_summary_to_json(plan);
  const JsonValue* instant = document.find("planningInstant");
  CPLAN_CHECK(instant != nullptr && instant->as_int64(0) == -5);
}
