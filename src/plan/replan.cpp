#include "change_planner/plan/replan.hpp"

#include <algorithm>
#include <map>
#include <set>

#include "change_planner/core/checked.hpp"
#include "change_planner/model/evaluate.hpp"
#include "change_planner/plan/graph.hpp"
#include "change_planner/plan/invalidate.hpp"

namespace cplan {

const char* to_string(StepOutcome outcome) noexcept {
  switch (outcome) {
    case StepOutcome::succeeded:
      return "succeeded";
    case StepOutcome::failed:
      return "failed";
    case StepOutcome::skipped:
      return "skipped";
    case StepOutcome::unknown:
      return "unknown";
    case StepOutcome::partially_applied:
      return "partially-applied";
  }
  return "unknown";
}

Result<StepOutcome> parse_step_outcome(std::string_view token) {
  if (token == "succeeded") return StepOutcome::succeeded;
  if (token == "failed") return StepOutcome::failed;
  if (token == "skipped") return StepOutcome::skipped;
  if (token == "unknown") return StepOutcome::unknown;
  if (token == "partially-applied") return StepOutcome::partially_applied;
  return Status::error(ErrorCode::malformed_input,
                       "unknown step outcome token: " + std::string(token));
}

Result<void> ObservedExecution::validate() const {
  if (plan_id.empty()) {
    return Status::error(ErrorCode::invalid_argument, "observed execution has no plan identity");
  }
  if (plan_generation.value() == 0) {
    return Status::error(ErrorCode::invalid_argument,
                         "observed execution has no plan generation");
  }
  if (attempt.value() == 0) {
    return Status::error(ErrorCode::invalid_argument,
                         "observed execution attempt numbers start at one");
  }
  CPLAN_TRY(observed_state.validate());
  if (!(observed_state.authority_generation == authority_generation)) {
    return Status::error(ErrorCode::stale_authority,
                         "observed execution authority generation " +
                             std::to_string(authority_generation.value()) +
                             " disagrees with the observed state generation " +
                             std::to_string(observed_state.authority_generation.value()));
  }
  if (!(observed_state.topology_generation == observed_generation)) {
    return Status::error(ErrorCode::stale_generation,
                         "observed execution topology generation " +
                             std::to_string(observed_generation.value()) +
                             " disagrees with the observed state generation " +
                             std::to_string(observed_state.topology_generation.value()));
  }
  std::set<std::string> seen;
  for (const StepObservation& observation : observations) {
    if (observation.step.empty()) {
      return Status::error(ErrorCode::invalid_argument, "observation without a step identity");
    }
    if (!seen.insert(observation.step.str()).second) {
      return Status::error(ErrorCode::duplicate_identity,
                           "duplicate observation for step '" + observation.step.str() + "'");
    }
    if (observation.attempt.value() == 0) {
      return Status::error(ErrorCode::invalid_argument,
                           "observation attempt numbers start at one");
    }
  }
  return Status::success();
}

Digest ObservedExecution::digest() const {
  CanonicalEncoder encoder;
  encoder.put_tag("cplan.observed-execution.v1");
  encode_value(encoder, plan_id);
  encode_value(encoder, plan_generation);
  encode_value(encoder, attempt);
  encode_value(encoder, authority_generation);
  encode_value(encoder, observed_generation);
  encode_value(encoder, boot_incarnation);
  encode_value(encoder, observed_epoch);
  encode_value(encoder, observed_at);
  encode_value(encoder, observed_state.digest());
  std::vector<StepObservation> sorted = observations;
  std::sort(sorted.begin(), sorted.end());
  encoder.put_u32(static_cast<std::uint32_t>(sorted.size()));
  for (const StepObservation& observation : sorted) {
    encode_value(encoder, observation.step);
    encode_value(encoder, observation.attempt);
    encoder.put_u8(static_cast<std::uint8_t>(observation.outcome));
    encode_value(encoder, observation.detail_code);
  }
  return encoder.digest();
}

namespace {

Refusal make_refusal(const PlanRequest& request, RefusalCode code, std::string summary,
                     std::string message) {
  Refusal refusal;
  refusal.code = code;
  refusal.summary_code = std::move(summary);
  refusal.request_digest = request.request_digest();
  refusal.binding = request.binding();
  refusal.justification.governing_policy = request.constraints.governing_policy;
  refusal.justification.governing_policy_digest = request.constraints.governing_policy_digest;
  refusal.justification.authority_generation = request.state.authority_generation;
  refusal.justification.rationale_code = refusal.summary_code;
  if (!message.empty()) {
    refusal.justification.notes.push_back(std::move(message));
  }
  return refusal;
}

// Fences an observed execution against the plan it claims to describe. Every
// identity, generation, attempt and incarnation must line up before the
// observation is allowed to influence a new plan. The inputs that are rebased
// onto the observation must have been valid for it: a rebase moves intent and
// evidence to a newer generation, not to another authority or incarnation.
Result<void> fence_observation(const Plan& prior, const ObservedExecution& observed,
                               const PlanRequest& base_request) {
  if (!(observed.plan_id == prior.id)) {
    return Status::error(ErrorCode::not_found,
                         "observed execution refers to plan '" + observed.plan_id.str() +
                             "' but the supplied plan is '" + prior.id.str() + "'");
  }
  if (!(observed.plan_generation == prior.generation)) {
    return Status::error(ErrorCode::stale_generation,
                         "observed execution describes plan generation " +
                             std::to_string(observed.plan_generation.value()) +
                             " but the supplied plan is generation " +
                             std::to_string(prior.generation.value()));
  }
  if (!(observed.observed_state.authority == prior.binding.authority)) {
    return Status::error(ErrorCode::stale_authority,
                         "observed state belongs to authority '" +
                             observed.observed_state.authority.str() +
                             "' but the plan was computed under authority '" +
                             prior.binding.authority.str() + "'");
  }
  if (!(base_request.target.authority == prior.binding.authority)) {
    return Status::error(ErrorCode::stale_authority,
                         "target intent belongs to authority '" +
                             base_request.target.authority.str() +
                             "' but the plan was computed under authority '" +
                             prior.binding.authority.str() + "'");
  }
  if (observed.authority_generation < prior.binding.authority_generation) {
    return Status::error(ErrorCode::stale_authority,
                         "observed execution was taken under authority generation " +
                             std::to_string(observed.authority_generation.value()) +
                             " which predates the plan authority generation " +
                             std::to_string(prior.binding.authority_generation.value()));
  }
  if (observed.observed_generation < prior.binding.topology_generation) {
    return Status::error(ErrorCode::stale_generation,
                         "observed execution topology generation " +
                             std::to_string(observed.observed_generation.value()) +
                             " predates the plan topology generation " +
                             std::to_string(prior.binding.topology_generation.value()));
  }
  if (!(observed.boot_incarnation == prior.binding.boot_incarnation)) {
    return Status::error(ErrorCode::stale_incarnation,
                         "observed execution belongs to boot incarnation " +
                             std::to_string(observed.boot_incarnation.value()) +
                             " but the plan belongs to incarnation " +
                             std::to_string(prior.binding.boot_incarnation.value()));
  }
  if (!(observed.observed_state.boot_incarnation == prior.binding.boot_incarnation)) {
    return Status::error(ErrorCode::stale_incarnation,
                         "observed state belongs to boot incarnation " +
                             std::to_string(observed.observed_state.boot_incarnation.value()) +
                             " but the plan belongs to incarnation " +
                             std::to_string(prior.binding.boot_incarnation.value()));
  }
  if (!(base_request.evidence.boot_incarnation == prior.binding.boot_incarnation)) {
    return Status::error(ErrorCode::stale_incarnation,
                         "capability evidence belongs to boot incarnation " +
                             std::to_string(base_request.evidence.boot_incarnation.value()) +
                             " but the plan belongs to incarnation " +
                             std::to_string(prior.binding.boot_incarnation.value()));
  }
  if (observed.observed_state.epoch < prior.binding.epoch) {
    return Status::error(ErrorCode::stale_generation,
                         "observed state was taken in epoch " +
                             std::to_string(observed.observed_state.epoch.value()) +
                             " which predates the plan epoch " +
                             std::to_string(prior.binding.epoch.value()));
  }
  // The epoch of the document itself is optional; zero means that it is not stated.
  if (observed.observed_epoch.value() != 0 &&
      !(observed.observed_epoch == observed.observed_state.epoch)) {
    return Status::error(ErrorCode::stale_generation,
                         "observed execution epoch " +
                             std::to_string(observed.observed_epoch.value()) +
                             " disagrees with the observed state epoch " +
                             std::to_string(observed.observed_state.epoch.value()));
  }
  CPLAN_TRY(observed.validate());
  return Status::success();
}

// The compensation of one partially applied step.
struct PlannedCompensation {
  const Step* prior{nullptr};
  Operation operation;
  StepId id;
};

// Whether the effect a compensation would undo is absent from the observed state
// already: nothing was created that could be removed, or nothing was removed that
// could be created again.
bool nothing_to_compensate(const CurrentStateSnapshot& state, const Operation& inverse) {
  const Device* device = state.find_device(inverse.device);
  const Link* link = state.find_link(inverse.link);
  const bool device_exists = device != nullptr && device->spec.state != EntityState::removed;
  const bool link_exists = link != nullptr && link->state != EntityState::removed;
  switch (inverse.kind) {
    case OperationKind::device_add:
      return device_exists;
    case OperationKind::device_remove:
      return !device_exists;
    case OperationKind::link_add:
      return link_exists;
    case OperationKind::link_remove:
      return !link_exists;
    case OperationKind::route_add:
      return state.find_route(inverse.route) != nullptr;
    case OperationKind::route_remove:
      return state.find_route(inverse.route) == nullptr;
    case OperationKind::workload_add:
      return state.find_workload(inverse.workload) != nullptr;
    case OperationKind::workload_remove:
      return state.find_workload(inverse.workload) == nullptr;
    case OperationKind::policy_unbind:
      return state.find_policy(inverse.policy) == nullptr;
    case OperationKind::config_clear:
      return state.find_config(inverse.device, inverse.config_key) == nullptr;
    default:
      return false;
  }
}

// Steps that were observed partially applied and whose compensation is known are
// compensated before the continuation is attempted, the latest stage first.
std::vector<PlannedCompensation> steps_to_compensate(const Plan& prior,
                                                     const ObservedExecution& observed,
                                                     bool compensate_partial) {
  std::vector<PlannedCompensation> result;
  if (!compensate_partial) {
    return result;
  }
  for (const StepObservation& observation : observed.observations) {
    if (observation.outcome != StepOutcome::partially_applied) {
      continue;
    }
    const Step* step = prior.find_step(observation.step);
    if (step == nullptr) {
      continue;
    }
    if (!step->compensation.available ||
        step->compensation.kind != CompensationKind::inverse ||
        nothing_to_compensate(observed.observed_state, step->compensation.inverse)) {
      continue;
    }
    PlannedCompensation planned;
    planned.prior = step;
    planned.operation = step->compensation.inverse;
    planned.operation.reason_code = "compensate:" + step->id.str();
    planned.id = step_id_for(planned.operation);
    result.push_back(std::move(planned));
  }
  std::sort(result.begin(), result.end(),
            [](const PlannedCompensation& lhs, const PlannedCompensation& rhs) {
              if (!(lhs.prior->stage == rhs.prior->stage)) {
                return rhs.prior->stage < lhs.prior->stage;
              }
              return lhs.id < rhs.id;
            });
  return result;
}

struct PrependOutcome {
  bool ok{false};
  Plan plan;
  RefusalCode code{RefusalCode::no_safe_ordering};
  std::string summary{"compensation-unsafe"};
  std::string message;
};

// The state the continuation starts from once every compensation was applied.
// Windows and obligations are not judged here: the instant is not settled yet,
// and prepend_compensations checks them.
Result<CurrentStateSnapshot> compensated_state(const PlanRequest& request,
                                               const std::vector<PlannedCompensation>& compensate) {
  const EvaluationContext evaluation{request.planning_instant, nullptr, &request.evidence,
                                     &request.state};
  CurrentStateSnapshot state = request.state;
  for (const PlannedCompensation& planned : compensate) {
    auto applied = apply_operation(state, planned.operation, evaluation);
    if (!applied.ok()) {
      return Status::error(applied.status().code(),
                           "compensation step '" + planned.id.str() +
                               "' cannot be applied to the observed state: " +
                               applied.status().to_string());
    }
    state = applied.value().state;
  }
  return state;
}

// A device that would execute the compensation and lacks the capability for it.
const Device* unsupported_subject(const PlanRequest& request, const CurrentStateSnapshot& state,
                                  const Operation& operation) {
  const ChangeCapability required = operation.required_capability();
  for (const DeviceId& subject : operation.capability_subjects(state)) {
    const Device* device = state.find_device(subject);
    if (device == nullptr) {
      continue;
    }
    CapabilitySet supported = device->spec.capabilities;
    if (request.constraints.enforced(ConstraintKind::capability_evidence)) {
      const CapabilityEvidence* evidence = request.evidence.find(subject);
      supported = evidence == nullptr ? CapabilitySet()
                                      : supported.intersect(evidence->capabilities);
    }
    if (required != ChangeCapability::none && !supported.has(required)) {
      return device;
    }
  }
  return nullptr;
}

// Inserts verified compensation stages in front of a continuation that was
// planned from the compensated state, re-indexes its stages, binds the result to
// the observed state and re-verifies it as a whole.
PrependOutcome prepend_compensations(const Plan& continuation, const PlanRequest& request,
                                     const std::vector<PlannedCompensation>& compensate) {
  PrependOutcome outcome;
  Plan plan = continuation;
  PlanRequest bound = request;
  bound.planning_instant = continuation.planning_instant;
  plan.binding = bound.binding();
  plan.request_digest = bound.request_digest();

  // Compensations are applied in the reverse order of the stages they undo; those
  // of one stage form a stage again, within the width bound.
  const EvaluationContext evaluation{bound.planning_instant, &bound.constraints, &bound.evidence,
                                     &bound.state};
  std::vector<Stage> stages;
  std::vector<Step> steps;
  CurrentStateSnapshot state = bound.state;
  CurrentStateSnapshot entry = state;
  for (std::size_t position = 0; position < compensate.size(); ++position) {
    const PlannedCompensation& planned = compensate[position];
    if (stages.empty() || stages.back().steps.size() >= bound.limits.max_stage_width ||
        !(compensate[position - 1].prior->stage == planned.prior->stage)) {
      Stage stage;
      stage.index = StageIndex(static_cast<std::uint32_t>(stages.size()));
      stage.rationale_code = "compensate-partially-applied-steps";
      stages.push_back(std::move(stage));
      entry = state;
    }
    if (const Device* device = unsupported_subject(bound, entry, planned.operation)) {
      outcome.code = RefusalCode::capability_missing;
      outcome.summary = "capability-unsupported";
      outcome.message = "device '" + device->id.str() + "' does not support capability '" +
                        std::string(to_string(planned.operation.required_capability())) +
                        "' required by compensation step '" + planned.id.str() + "'";
      return outcome;
    }
    Step step;
    step.id = planned.id;
    step.stage = stages.back().index;
    step.operation = planned.operation;
    step.risk = planned.prior->risk;
    step.estimated_duration = planned.prior->estimated_duration;
    step.preconditions = derive_preconditions(entry, step.operation, evaluation);
    step.postconditions = derive_postconditions(entry, step.operation, evaluation);
    step.compensation = derive_compensation(entry, step.operation, evaluation);
    step.justification = continuation.justification;
    step.justification.rationale_code = "compensate-partial-step";
    step.justification.notes.clear();
    step.justification.notes.push_back("compensates partially applied step '" +
                                       planned.prior->id.str() + "'");
    auto applied = apply_operation(state, step.operation, evaluation);
    if (!applied.ok()) {
      outcome.message = "compensation step '" + step.id.str() +
                        "' cannot be applied to the observed state: " +
                        applied.status().to_string();
      return outcome;
    }
    state = applied.value().state;
    for (const Violation& violation : check_invariants(state, evaluation)) {
      if (violation.severity == Severity::violation) {
        outcome.message = "compensating step '" + step.id.str() +
                          "' would violate a declared obligation: " + violation.to_string();
        return outcome;
      }
    }
    stages.back().steps.push_back(step.id);
    steps.push_back(std::move(step));
  }

  // verify_plan below replays every interleaving of these stages.
  for (Stage& stage : stages) {
    const auto interleavings =
        checked_factorial(static_cast<std::uint32_t>(stage.steps.size()));
    if (!interleavings.ok()) {
      outcome.message = interleavings.status().to_string();
      return outcome;
    }
    stage.verified_permutations = interleavings.value();
    stage.verified_applications = interleavings.value() * stage.steps.size();
  }

  const std::uint32_t shift = static_cast<std::uint32_t>(stages.size());
  for (Stage& stage : plan.stages) {
    stage.index = StageIndex(stage.index.value() + shift);
  }
  for (Step& step : plan.steps) {
    step.stage = StageIndex(step.stage.value() + shift);
  }
  const std::size_t compensations = steps.size();
  plan.stages.insert(plan.stages.begin(), stages.begin(), stages.end());
  plan.steps.insert(plan.steps.begin(), steps.begin(), steps.end());
  for (std::size_t position = 0; position < compensations; ++position) {
    const Step& compensation = plan.steps[position];
    const std::vector<EntityRef> left = compensation.operation.write_set();
    for (const Step& step : plan.steps) {
      if (!(compensation.stage < step.stage)) {
        continue;
      }
      const std::vector<EntityRef> right = step.operation.write_set();
      bool intersects = false;
      for (const EntityRef& reference : left) {
        if (std::find(right.begin(), right.end(), reference) != right.end()) {
          intersects = true;
          break;
        }
      }
      if (intersects) {
        DependencyEdge edge;
        edge.from = compensation.id;
        edge.to = step.id;
        edge.reason = DependencyReason::invariant_ordering;
        edge.detail_code = "compensation-before-retry";
        plan.edges.push_back(edge);
      }
    }
  }
  std::sort(plan.edges.begin(), plan.edges.end());
  plan.edges.erase(std::unique(plan.edges.begin(), plan.edges.end()), plan.edges.end());
  plan.objective = evaluate_objective_vector(plan.stages, plan.steps, plan.edges);

  const Status structure = plan.verify_structure();
  if (!structure.ok()) {
    outcome.message = "compensated plan is structurally invalid: " + structure.to_string();
    return outcome;
  }
  const VerificationReport report = verify_plan(plan, bound, true);
  if (!report.ok) {
    outcome.message = "compensated plan failed verification: " + report.explain();
    return outcome;
  }
  plan.verification_digest = report.trace_digest;
  plan.verified_permutations = report.permutations_verified;
  outcome.plan = std::move(plan);
  outcome.ok = true;
  return outcome;
}

}  // namespace

PlanRequest replan_request_for(const Plan& prior, const ObservedExecution& observed,
                               const PlanRequest& base_request,
                               const ReplanningOptions& options) {
  PlanRequest request = base_request;
  request.state = observed.observed_state;
  request.limits = options.limits;
  // The observed state is the authoritative starting point: the target intent and
  // the capability evidence are rebased onto the observed generation and epoch.
  // The rebase is explicit and recorded, never silent.
  request.target.based_on_generation = observed.observed_state.topology_generation;
  request.target.based_on_epoch = observed.observed_state.epoch;
  request.target.authority = observed.observed_state.authority;
  request.target.authority_generation = observed.observed_state.authority_generation;
  request.evidence.topology_generation = observed.observed_state.topology_generation;
  request.evidence.boot_incarnation = observed.observed_state.boot_incarnation;
  request.lineage.kind = LineageKind::replan;
  request.lineage.parent_plan = prior.id;
  request.lineage.parent_generation = prior.generation;
  request.lineage.observed_attempt = observed.attempt;
  request.lineage.observed_execution_digest = observed.digest();
  request.label = options.label.empty() ? base_request.label : options.label;
  // An exhausted counter never wraps: replan and build_rollback_plan refuse it.
  const auto next_generation = checked_increment(prior.generation);
  request.generation = next_generation.ok() ? next_generation.value() : prior.generation;
  return request;
}

PlanRequest rollback_request_for(const Plan& prior, const ObservedExecution& observed,
                                 const PlanRequest& base_request,
                                 const ReplanningOptions& options) {
  PlanRequest request = replan_request_for(prior, observed, base_request, options);
  const auto next_revision = checked_increment(base_request.target.revision);
  request.target = target_from_state(
      base_request.state, next_revision.ok() ? next_revision.value() : base_request.target.revision,
      "rollback-to-plan-origin");
  // The pre-plan state is the target: what it does not contain is removed again.
  const CurrentStateSnapshot& origin = base_request.state;
  for (const Device& device : observed.observed_state.devices) {
    if (device.spec.state != EntityState::removed && origin.find_device(device.id) == nullptr) {
      DesiredDevice desired;
      desired.action = DesiredAction::remove;
      desired.id = device.id;
      request.target.devices.push_back(std::move(desired));
    }
  }
  for (const Link& link : observed.observed_state.links) {
    if (link.state != EntityState::removed && origin.find_link(link.id) == nullptr) {
      DesiredLink desired;
      desired.action = DesiredAction::remove;
      desired.id = link.id;
      request.target.links.push_back(std::move(desired));
    }
  }
  for (const Route& route : observed.observed_state.routes) {
    if (origin.find_route(route.id) == nullptr) {
      DesiredRoute desired;
      desired.action = DesiredAction::remove;
      desired.id = route.id;
      request.target.routes.push_back(std::move(desired));
    }
  }
  for (const Workload& workload : observed.observed_state.workloads) {
    if (origin.find_workload(workload.id) == nullptr) {
      DesiredWorkload desired;
      desired.action = DesiredAction::remove;
      desired.id = workload.id;
      request.target.workloads.push_back(std::move(desired));
    }
  }
  for (const PolicyObject& policy : observed.observed_state.policies) {
    if (origin.find_policy(policy.id) == nullptr) {
      DesiredPolicy desired;
      desired.action = DesiredAction::remove;
      desired.id = policy.id;
      request.target.policies.push_back(std::move(desired));
    }
  }
  for (const ConfigEntry& entry : observed.observed_state.configs) {
    if (origin.find_config(entry.device, entry.key) == nullptr) {
      DesiredConfig desired;
      desired.action = DesiredAction::remove;
      desired.device = entry.device;
      desired.key = entry.key;
      request.target.configs.push_back(std::move(desired));
    }
  }
  request.target.canonicalize();
  request.target.based_on_generation = observed.observed_state.topology_generation;
  request.target.based_on_epoch = observed.observed_state.epoch;
  request.target.authority = observed.observed_state.authority;
  request.target.authority_generation = observed.observed_state.authority_generation;
  request.lineage.kind = LineageKind::rollback;
  request.label = options.label.empty() ? "rollback" : options.label;
  return request;
}

PlanResult replan(const Plan& prior, const ObservedExecution& observed,
                  const PlanRequest& base_request, const ReplanningOptions& options) {
  PlanDiagnostics diagnostics;
  const Status fence = fence_observation(prior, observed, base_request);
  if (!fence.ok()) {
    return PlanResult::from_refusal(
        make_refusal(base_request, RefusalCode::stale_input, "observation-fenced",
                     fence.to_string()),
        diagnostics);
  }

  auto built = replan_request_for(prior, observed, base_request, options);
  PlanRequest request = std::move(built);
  const auto next_generation = checked_increment(prior.generation);
  if (!next_generation.ok()) {
    return PlanResult::from_refusal(
        make_refusal(request, RefusalCode::search_limit_exceeded, "generation-exhausted",
                     next_generation.status().to_string()),
        diagnostics);
  }

  // The continuation is planned from the state its compensations lead to, so the
  // effect of every compensated step is attempted again.
  const std::vector<PlannedCompensation> compensate =
      steps_to_compensate(prior, observed, options.compensate_partial_steps);
  PlanRequest continuation = request;
  if (!compensate.empty()) {
    const EvaluationContext evaluation{request.planning_instant, &request.constraints,
                                       &request.evidence, &request.state};
    for (const Violation& violation : check_invariants(request.state, evaluation)) {
      if (violation.severity != Severity::violation) {
        continue;
      }
      // An unsafe observed state is refused as such, not as an unsafe compensation.
      PlanResult unsafe = generate_plan(request, StopToken{});
      if (!unsafe.ok()) {
        return unsafe;
      }
      break;
    }
    auto compensated = compensated_state(request, compensate);
    if (!compensated.ok()) {
      return PlanResult::from_refusal(
          make_refusal(request, RefusalCode::no_safe_ordering, "compensation-unsafe",
                       compensated.status().message()),
          diagnostics);
    }
    continuation.state = std::move(compensated.value());
  }

  PlanResult result = generate_plan(continuation, StopToken{});
  diagnostics = result.diagnostics;
  if (!result.ok() && !compensate.empty()) {
    // The caller supplied the observed state, so the refusal is bound to it.
    Refusal refusal = result.refusal();
    refusal.binding = request.binding();
    refusal.request_digest = request.request_digest();
    return PlanResult::from_refusal(std::move(refusal), diagnostics);
  }

  if (result.ok()) {
    result.outcome = [&]() {
      Plan plan = result.plan();
      plan.lineage = request.lineage;
      plan.label = request.label;
      std::size_t succeeded = 0;
      std::size_t failed = 0;
      std::size_t unknown = 0;
      std::size_t partial = 0;
      std::size_t foreign = 0;
      for (const StepObservation& observation : observed.observations) {
        if (prior.find_step(observation.step) == nullptr) {
          // Unknown steps are ignored rather than trusted; they are reported.
          ++foreign;
          continue;
        }
        switch (observation.outcome) {
          case StepOutcome::succeeded:
            ++succeeded;
            break;
          case StepOutcome::failed:
            ++failed;
            break;
          case StepOutcome::unknown:
            ++unknown;
            break;
          case StepOutcome::partially_applied:
            ++partial;
            break;
          case StepOutcome::skipped:
            break;
        }
      }
      plan.justification.notes.push_back(
          "replanned from observed attempt " + std::to_string(observed.attempt.value()) +
          ": " + std::to_string(succeeded) + " step(s) reported succeeded, " +
          std::to_string(failed) + " failed, " + std::to_string(unknown) + " unknown, " +
          std::to_string(partial) + " partially applied");
      if (foreign != 0) {
        plan.justification.notes.push_back(
            "ignored " + std::to_string(foreign) +
            " observation(s) of steps that are not part of the prior plan");
      }
      plan.justification.notes.push_back(
          "no prior step effect is assumed: the continuation was derived from the observed "
          "authoritative state");
      plan.justification.notes.push_back(
          "target intent and capability evidence rebased onto observed topology generation " +
          std::to_string(observed.observed_state.topology_generation.value()) +
          " and epoch " + std::to_string(observed.observed_state.epoch.value()) +
          " (revision " + std::to_string(request.target.revision.value()) + " unchanged)");
      return plan;
    }();
  }

  if (!compensate.empty()) {
    PrependOutcome prepended = prepend_compensations(result.plan(), request, compensate);
    if (!prepended.ok) {
      return PlanResult::from_refusal(
          make_refusal(request, prepended.code, prepended.summary, prepended.message),
          diagnostics);
    }
    prepended.plan.justification.notes.push_back(
        "compensated " + std::to_string(compensate.size()) +
        " partially applied step(s) before continuing");
    PlanResult replanned;
    replanned.outcome = std::move(prepended.plan);
    replanned.diagnostics = diagnostics;
    return replanned;
  }
  return result;
}

PlanResult build_rollback_plan(const Plan& prior, const ObservedExecution& observed,
                               const PlanRequest& base_request,
                               const ReplanningOptions& options) {
  PlanDiagnostics diagnostics;
  const Status fence = fence_observation(prior, observed, base_request);
  if (!fence.ok()) {
    return PlanResult::from_refusal(
        make_refusal(base_request, RefusalCode::stale_input, "observation-fenced",
                     fence.to_string()),
        diagnostics);
  }
  if (!(prior.binding == base_request.binding())) {
    return PlanResult::from_refusal(
        make_refusal(base_request, RefusalCode::stale_input, "rollback-origin-mismatch",
                     "the supplied request does not describe the state the prior plan started "
                     "from, so a rollback target cannot be derived"),
        diagnostics);
  }

  auto built = rollback_request_for(prior, observed, base_request, options);
  PlanRequest request = std::move(built);
  const auto next_generation = checked_increment(prior.generation);
  if (!next_generation.ok()) {
    return PlanResult::from_refusal(
        make_refusal(request, RefusalCode::search_limit_exceeded, "generation-exhausted",
                     next_generation.status().to_string()),
        diagnostics);
  }
  const auto next_revision = checked_increment(base_request.target.revision);
  if (!next_revision.ok()) {
    return PlanResult::from_refusal(
        make_refusal(request, RefusalCode::search_limit_exceeded, "revision-exhausted",
                     next_revision.status().to_string()),
        diagnostics);
  }

  PlanResult result = generate_plan(request, StopToken{});
  if (result.ok()) {
    Plan plan = result.plan();
    plan.lineage = request.lineage;
    plan.label = request.label;
    plan.justification.notes.push_back(
        "rollback plan: returns the fabric to the state prior plan '" + prior.id.str() +
        "' started from, using the compensation metadata of its steps");
    result.outcome = std::move(plan);
  }
  return result;
}

}  // namespace cplan
