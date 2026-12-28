// Promises of the operation vocabulary, one case for each.

#include <string>

#include "change_planner/model/operation.hpp"
#include "tests/support/test_framework.hpp"

CPLAN_TEST(contract, an_operation_names_the_capacity_it_sets) {
  cplan::Operation add;
  add.kind = cplan::OperationKind::device_add;
  add.device = cplan::DeviceId::from_validated("d-1");
  add.device_spec.termination_capacity = cplan::CapacityUnits(20000);
  CPLAN_CHECK(add.to_string().find("capacity=20000") != std::string::npos);
  cplan::Operation change;
  change.kind = cplan::OperationKind::link_set_capacity;
  change.link = cplan::LinkId::from_validated("l-1");
  change.capacity = cplan::CapacityUnits(15000);
  CPLAN_CHECK(change.to_string().find("capacity=15000") != std::string::npos);
}
