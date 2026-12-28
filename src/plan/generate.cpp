#include "change_planner/plan/generate.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "change_planner/core/checked.hpp"
#include "change_planner/model/evaluate.hpp"
#include "change_planner/plan/graph.hpp"
#include "change_planner/plan/verify.hpp"

namespace cplan {

// ---------------------------------------------------------------------------
// Request and limits
// ---------------------------------------------------------------------------

Result<void> PlanningLimits::validate() const {
  if (max_steps == 0) {
    return Status::error(ErrorCode::invalid_argument, "max_steps must be positive");
  }
  if (max_candidates == 0 || max_candidates > 16) {
    return Status::error(ErrorCode::invalid_argument, "max_candidates must be within 1..16");
  }
  if (max_stage_width == 0 || max_stage_width > 5) {
    return Status::error(ErrorCode::invalid_argument,
                         "max_stage_width must be within 1..5 so that exhaustively verified "
                         "interleavings stay bounded");
  }
  if (max_scheduling_attempts == 0) {
    return Status::error(ErrorCode::invalid_argument, "max_scheduling_attempts must be positive");
  }
  if (max_permutation_checks == 0 || max_states_visited == 0) {
    return Status::error(ErrorCode::invalid_argument,
                         "permutation and state budgets must be positive");
  }
  CPLAN_TRY(checked_factorial(max_stage_width));
  return Status::success();
}

Digest PlanningLimits::digest() const {
  CanonicalEncoder encoder;
  encoder.put_tag("planning-limits");
  encoder.put_u32(max_steps);
  encoder.put_u32(max_candidates);
  encoder.put_u32(max_stage_width);
  encoder.put_u32(max_scheduling_attempts);
  encoder.put_u32(max_core_minimisation_attempts);
  encoder.put_u64(max_permutation_checks);
  encoder.put_u64(max_states_visited);
  encoder.put_bool(allow_window_shift);
  return encoder.digest();
}

Result<void> PlanRequest::validate() const {
  if (plan_id.empty()) {
    return Status::error(ErrorCode::invalid_argument, "plan request has an empty plan identity");
  }
  CPLAN_TRY(state.validate());
  CPLAN_TRY(target.validate());
  CPLAN_TRY(constraints.validate());
  CPLAN_TRY(evidence.validate());
  CPLAN_TRY(limits.validate());
  if (!objective.valid()) {
    return Status::error(ErrorCode::invalid_argument, "plan request objective is invalid");
  }
  return Status::success();
}

ValidityBinding PlanRequest::binding() const {
  ValidityBinding result;
  result.topology_generation = state.topology_generation;
  result.authority = state.authority;
  result.authority_generation = state.authority_generation;
  result.boot_incarnation = state.boot_incarnation;
  result.epoch = state.epoch;
  result.capability_version = evidence.capability_version;
  result.target_revision = target.revision;
  result.topology_digest = state.digest();
  result.target_digest = target.digest();
  result.constraint_digest = constraints.digest();
  result.evidence_digest = evidence.digest();
  result.topology = summarize(state);
  return result;
}

Digest PlanRequest::request_digest() const {
  CanonicalEncoder encoder;
  encoder.put_tag("cplan.request.v1");
  encode_value(encoder, plan_id);
  encode_value(encoder, generation);
  encode_value(encoder, planning_instant);
  encode_value(encoder, state.digest());
  encode_value(encoder, target.digest());
  encode_value(encoder, constraints.digest());
  encode_value(encoder, evidence.digest());
  encode_value(encoder, objective.digest());
  encode_value(encoder, limits.digest());
  lineage.encode(encoder);
  encode_value(encoder, label);
  return encoder.digest();
}

namespace {

// ---------------------------------------------------------------------------
// Scheduling internals
// ---------------------------------------------------------------------------

enum class Strategy : std::uint8_t {
  safety_first = 0,
  unlock_first,
  maintenance_first,
  reverse_canonical,
};

const char* strategy_code(Strategy strategy) {
  switch (strategy) {
    case Strategy::safety_first:
      return "safety-first";
    case Strategy::unlock_first:
      return "unlock-first";
    case Strategy::maintenance_first:
      return "maintenance-first";
    case Strategy::reverse_canonical:
      return "reverse-canonical";
  }
  return "unknown";
}

// Where a step may stand in an ordering without losing a solution.
enum class Placement : std::uint8_t {
  anywhere = 0,
  // Never makes a state less safe: as soon as it can run, it can run first.
  front,
  // Never makes a state safer: it can always wait for every other step.
  back,
};

struct Node {
  Operation operation;
  StepId id;
  std::vector<std::size_t> predecessors;
  std::size_t successors{0};
  Placement placement{Placement::anywhere};
};

// Sets of applied steps from which no ordering reaches the target. The state
// depends on the set of applied steps and not on their order, so a set that was
// searched once never has to be searched again, by no strategy.
class DeadEnds {
 public:
  explicit DeadEnds(std::size_t steps) : words_((steps + 63) / 64) {}

  [[nodiscard]] std::size_t words() const { return words_; }
  [[nodiscard]] bool contains(const std::vector<std::uint64_t>& applied) const {
    return sets_.count(applied) != 0;
  }
  void insert(const std::vector<std::uint64_t>& applied) {
    // Forgetting a set costs time, never correctness.
    if (sets_.size() < kMaximumWords / (words_ + 8)) {
      sets_.insert(applied);
    }
  }

 private:
  static constexpr std::size_t kMaximumWords = std::size_t{1} << 23;

  std::size_t words_;
  std::set<std::vector<std::uint64_t>> sets_;
};

struct FailureInfo {
  bool has_failure{false};
  std::size_t depth{0};
  StepId step;
  Operation operation;
  std::string code;
  std::vector<Violation> violations;
  std::vector<Condition> unsatisfied;

  void record(std::size_t new_depth, const StepId& new_step, const Operation& new_operation,
              std::string new_code, std::vector<Violation> new_violations,
              std::vector<Condition> new_unsatisfied) {
    if (has_failure && depth > new_depth) {
      return;
    }
    if (has_failure && depth == new_depth && !(new_step < step)) {
      return;
    }
    has_failure = true;
    depth = new_depth;
    step = new_step;
    operation = new_operation;
    code = std::move(new_code);
    violations = std::move(new_violations);
    unsatisfied = std::move(new_unsatisfied);
  }
};

struct SearchContext {
  const PlanRequest* request{nullptr};
  EvaluationContext evaluation;
  PlanDiagnostics* diagnostics{nullptr};
  StopToken stop;
  std::vector<Node> nodes;
  Strategy strategy{Strategy::safety_first};
  // Null: follow the strategy without looking back. Otherwise the search is
  // exact and records every dead end here.
  DeadEnds* dead_ends{nullptr};
  std::vector<char> applied;
  std::size_t applied_count{0};
  CurrentStateSnapshot state;
  std::vector<std::size_t> order;
  FailureInfo failure;
  bool cancelled{false};
  bool limit_exceeded{false};
};

bool stop_requested(const SearchContext& context) { return context.stop.stop_requested(); }

std::vector<std::size_t> ready_candidates(const SearchContext& context) {
  std::vector<std::size_t> ready;
  for (std::size_t index = 0; index < context.nodes.size(); ++index) {
    if (context.applied[index] != 0) {
      continue;
    }
    bool satisfied = true;
    for (const std::size_t predecessor : context.nodes[index].predecessors) {
      if (context.applied[predecessor] == 0) {
        satisfied = false;
        break;
      }
    }
    if (satisfied) {
      ready.push_back(index);
    }
  }
  return ready;
}

void sort_ready(const SearchContext& context, std::vector<std::size_t>& ready) {
  const Strategy strategy = context.strategy;
  std::stable_sort(ready.begin(), ready.end(),
                   [&context, strategy](std::size_t lhs, std::size_t rhs) {
                     const Operation& left = context.nodes[lhs].operation;
                     const Operation& right = context.nodes[rhs].operation;
                     const RiskScore left_risk = derive_risk(left);
                     const RiskScore right_risk = derive_risk(right);
                     switch (strategy) {
                       case Strategy::safety_first: {
                         const int left_class =
                             left.requires_maintenance_window() ? 1 : 0;
                         const int right_class =
                             right.requires_maintenance_window() ? 1 : 0;
                         if (left_class != right_class) return left_class < right_class;
                         if (!(left_risk == right_risk)) return left_risk < right_risk;
                         break;
                       }
                       case Strategy::unlock_first: {
                         const std::size_t left_unlock = context.nodes[lhs].successors;
                         const std::size_t right_unlock = context.nodes[rhs].successors;
                         if (left_unlock != right_unlock) return left_unlock > right_unlock;
                         if (!(left_risk == right_risk)) return left_risk < right_risk;
                         break;
                       }
                       case Strategy::maintenance_first: {
                         const int left_class =
                             left.requires_maintenance_window() ? 0 : 1;
                         const int right_class =
                             right.requires_maintenance_window() ? 0 : 1;
                         if (left_class != right_class) return left_class < right_class;
                         if (!(left_risk == right_risk)) return right_risk < left_risk;
                         break;
                       }
                       case Strategy::reverse_canonical:
                         break;
                     }
                     return left < right;
                   });
  if (strategy == Strategy::reverse_canonical) {
    std::reverse(ready.begin(), ready.end());
  }
}

std::vector<std::uint64_t> applied_set(const SearchContext& context) {
  std::vector<std::uint64_t> bits(context.dead_ends->words(), 0);
  for (std::size_t index = 0; index < context.applied.size(); ++index) {
    if (context.applied[index] != 0) {
      bits[index / 64] |= std::uint64_t{1} << (index % 64);
    }
  }
  return bits;
}

// Steps that lose nothing by running first are tried first; steps that lose
// nothing by waiting are offered only when nothing else is left.
void apply_placement(const SearchContext& context, std::vector<std::size_t>& ready) {
  bool only_back_left = true;
  for (std::size_t index = 0; index < context.nodes.size(); ++index) {
    if (context.applied[index] == 0 && context.nodes[index].placement != Placement::back) {
      only_back_left = false;
      break;
    }
  }
  if (!only_back_left) {
    ready.erase(std::remove_if(ready.begin(), ready.end(),
                               [&context](std::size_t index) {
                                 return context.nodes[index].placement == Placement::back;
                               }),
                ready.end());
  }
  std::stable_partition(ready.begin(), ready.end(), [&context](std::size_t index) {
    return context.nodes[index].placement == Placement::front;
  });
}

// Bounded, deterministic search over step orderings. Without a dead-end table it
// follows the strategy and gives up at the first state that no step can leave
// safely, which proves nothing about other orderings. With the table it is an
// exact depth-first search: safety is not a property of single steps, so two
// steps are never assumed to be exchangeable merely because no dependency edge
// joins them.
bool search_order(SearchContext& context) {
  struct Frame {
    std::vector<std::size_t> ready;
    std::size_t next{0};
    bool committed{false};
    std::size_t chosen{0};
    CurrentStateSnapshot entry;  // kept for backtracking only
  };
  const bool exact = context.dead_ends != nullptr;
  std::vector<Frame> stack;
  auto push_frame = [&context, &stack, exact]() {
    Frame frame;
    frame.ready = ready_candidates(context);
    sort_ready(context, frame.ready);
    if (exact) {
      apply_placement(context, frame.ready);
      frame.entry = context.state;
    }
    stack.push_back(std::move(frame));
  };
  if (exact && context.dead_ends->contains(applied_set(context))) {
    return false;
  }
  push_frame();

  while (!stack.empty()) {
    if (context.applied_count == context.nodes.size()) {
      return true;
    }
    Frame& frame = stack.back();
    if (frame.committed) {
      // Everything below the last choice was searched: take the choice back.
      context.applied[frame.chosen] = 0;
      --context.applied_count;
      context.order.pop_back();
      context.state = frame.entry;
      frame.committed = false;
    }
    bool advanced = false;
    while (frame.next < frame.ready.size()) {
      if (stop_requested(context)) {
        context.cancelled = true;
        return false;
      }
      const std::size_t candidate = frame.ready[frame.next];
      ++frame.next;
      if (exact) {
        context.applied[candidate] = 1;
        const bool dead = context.dead_ends->contains(applied_set(context));
        context.applied[candidate] = 0;
        if (dead) {
          continue;
        }
      }
      ++context.diagnostics->states_visited;
      if (context.diagnostics->states_visited > context.request->limits.max_states_visited) {
        context.limit_exceeded = true;
        return false;
      }
      const Operation& operation = context.nodes[candidate].operation;
      const std::vector<Condition> preconditions =
          derive_preconditions(context.state, operation, context.evaluation);
      std::vector<Condition> unsatisfied;
      for (const Condition& condition : preconditions) {
        auto satisfied = evaluate_condition(context.state, condition, context.evaluation);
        if (!satisfied.ok()) {
          context.failure.record(context.applied_count, context.nodes[candidate].id, operation,
                                 satisfied.status().message(), {}, {condition});
          unsatisfied.push_back(condition);
          break;
        }
        if (!satisfied.value()) {
          unsatisfied.push_back(condition);
        }
      }
      if (!unsatisfied.empty()) {
        context.failure.record(context.applied_count, context.nodes[candidate].id, operation,
                               "unsatisfied-precondition", {}, unsatisfied);
        continue;
      }
      auto applied = apply_operation(context.state, operation, context.evaluation);
      if (!applied.ok()) {
        context.failure.record(context.applied_count, context.nodes[candidate].id, operation,
                               applied.status().message(), {}, {});
        continue;
      }
      const std::vector<Violation> violations =
          check_invariants(applied.value().state, context.evaluation);
      ++context.diagnostics->invariant_evaluations;
      std::vector<Violation> hard_violations;
      for (const Violation& violation : violations) {
        if (violation.severity == Severity::violation) {
          hard_violations.push_back(violation);
        }
      }
      if (!hard_violations.empty()) {
        context.failure.record(context.applied_count, context.nodes[candidate].id, operation,
                               "invariant-violation", hard_violations, {});
        continue;
      }
      context.state = applied.value().state;
      context.applied[candidate] = 1;
      ++context.applied_count;
      context.order.push_back(candidate);
      frame.committed = true;
      frame.chosen = candidate;
      if (context.nodes[candidate].placement != Placement::anywhere) {
        // Every solution from here can be rearranged to start with this step.
        frame.next = frame.ready.size();
      }
      push_frame();
      advanced = true;
      break;
    }
    if (advanced) {
      continue;
    }
    if (!exact) {
      return false;
    }
    context.dead_ends->insert(applied_set(context));
    stack.pop_back();
  }
  return false;
}

struct StageCheck {
  bool ok{false};
  std::string message;
  std::vector<Violation> violations;
  std::vector<Condition> unsatisfied;
  StepId failing_step;
  std::uint64_t permutations{0};
  std::uint64_t applications{0};
  bool limit_exceeded{false};
  bool cancelled{false};
};

// Exhaustively verifies that a set of steps, applied in any interleaving from
// the given entry state, keeps every invariant, satisfies every precondition and
// postcondition, and always converges to the same state.
StageCheck verify_stage(const PlanRequest& request, const EvaluationContext& evaluation,
                        const CurrentStateSnapshot& entry_state,
                        std::vector<const Node*> steps, PlanDiagnostics& diagnostics,
                        const StopToken& stop) {
  StageCheck check;
  // The enumeration ends after the last permutation in lexicographic order, so it
  // reaches every one of them only when it starts from the first.
  std::sort(steps.begin(), steps.end(),
            [](const Node* lhs, const Node* rhs) { return lhs->id < rhs->id; });
  std::vector<std::size_t> order(steps.size());
  for (std::size_t i = 0; i < steps.size(); ++i) {
    order[i] = i;
  }

  const auto limit_status = checked_factorial(static_cast<std::uint32_t>(steps.size()));
  if (!limit_status.ok()) {
    check.limit_exceeded = true;
    check.message = limit_status.status().message();
    return check;
  }

  Digest expected;
  bool have_expected = false;
  auto permutation = order;
  std::size_t permutation_index = 0;
  while (true) {
    if (stop.stop_requested()) {
      check.cancelled = true;
      check.message = "planning cancelled";
      return check;
    }
    ++permutation_index;
    ++check.permutations;
    ++diagnostics.permutation_checks;
    if (diagnostics.permutation_checks > request.limits.max_permutation_checks) {
      check.limit_exceeded = true;
      check.message = "permutation verification budget exhausted";
      return check;
    }
    CurrentStateSnapshot state = entry_state;
    for (const std::size_t slot : permutation) {
      const Node& node = *steps[slot];
      const std::vector<Condition> preconditions =
          derive_preconditions(entry_state, node.operation, evaluation);
      for (const Condition& condition : preconditions) {
        auto satisfied = evaluate_condition(state, condition, evaluation);
        if (!satisfied.ok() || !satisfied.value()) {
          check.ok = false;
          check.failing_step = node.id;
          check.unsatisfied.push_back(condition);
          check.message = "precondition does not hold in interleaving " +
                          std::to_string(permutation_index) + ": " + condition.to_string();
          return check;
        }
      }
      auto applied = apply_operation(state, node.operation, evaluation);
      if (!applied.ok()) {
        check.ok = false;
        check.failing_step = node.id;
        check.message = "operation rejected during interleaving " +
                        std::to_string(permutation_index) + ": " + applied.status().to_string();
        return check;
      }
      state = applied.value().state;
      ++check.applications;
      ++diagnostics.states_visited;
      if (diagnostics.states_visited > request.limits.max_states_visited) {
        check.limit_exceeded = true;
        check.message = "state budget exhausted during interleaving verification";
        return check;
      }
      const std::vector<Condition> postconditions =
          derive_postconditions(entry_state, node.operation, evaluation);
      for (const Condition& condition : postconditions) {
        auto satisfied = evaluate_condition(state, condition, evaluation);
        if (!satisfied.ok() || !satisfied.value()) {
          check.ok = false;
          check.failing_step = node.id;
          check.unsatisfied.push_back(condition);
          check.message = "postcondition does not hold in interleaving " +
                          std::to_string(permutation_index) + ": " + condition.to_string();
          return check;
        }
      }
      const std::vector<Violation> violations = check_invariants(state, evaluation);
      ++diagnostics.invariant_evaluations;
      for (const Violation& violation : violations) {
        if (violation.severity == Severity::violation) {
          check.ok = false;
          check.failing_step = node.id;
          check.violations.push_back(violation);
          check.message = "invariant violated in interleaving " +
                          std::to_string(permutation_index) + ": " + violation.to_string();
          return check;
        }
      }
    }
    const Digest digest = state.digest();
    if (!have_expected) {
      expected = digest;
      have_expected = true;
    } else if (!(digest == expected)) {
      check.ok = false;
      check.message =
          "steps are not order independent: interleaving " + std::to_string(permutation_index) +
          " converges to a different state than the canonical order";
      return check;
    }
    if (!std::next_permutation(permutation.begin(), permutation.end())) {
      break;
    }
  }
  check.ok = true;
  return check;
}

struct SchedulerResult {
  bool ok{false};
  bool cancelled{false};
  bool limit_exceeded{false};
  std::vector<Stage> stages;
  std::vector<Step> steps;
  std::vector<std::size_t> linear_order;
  CurrentStateSnapshot final_state;
  FailureInfo failure;
  std::string message;
};

SchedulerResult schedule(const PlanRequest& request, const EvaluationContext& evaluation,
                         const std::vector<Node>& nodes, const std::vector<DependencyEdge>& edges,
                         Strategy strategy, PlanDiagnostics& diagnostics, const StopToken& stop,
                         DeadEnds* dead_ends) {
  SchedulerResult result;

  // Steps joined by a dependency edge must never share a stage: the edge is the
  // recorded reason why they cannot run in parallel.
  std::set<std::pair<std::string, std::string>> linked;
  for (const DependencyEdge& edge : edges) {
    linked.insert({edge.from.str(), edge.to.str()});
    linked.insert({edge.to.str(), edge.from.str()});
  }
  auto batch_conflicts = [&linked](const std::vector<const Node*>& batch, const StepId& candidate) {
    for (const Node* node : batch) {
      if (linked.count({node->id.str(), candidate.str()}) != 0) {
        return true;
      }
    }
    return false;
  };

  SearchContext context;
  context.request = &request;
  context.evaluation = evaluation;
  context.diagnostics = &diagnostics;
  context.stop = stop;
  context.nodes = nodes;
  context.strategy = strategy;
  context.dead_ends = dead_ends;
  context.applied.assign(nodes.size(), 0);
  context.state = request.state;

  if (dead_ends == nullptr) {
    ++diagnostics.scheduling_attempts;
  }
  if (!search_order(context)) {
    result.cancelled = context.cancelled;
    result.limit_exceeded = context.limit_exceeded;
    result.failure = context.failure;
    result.message = context.cancelled ? "planning cancelled"
                                       : (context.limit_exceeded ? "scheduling budget exhausted"
                                                                 : "no safe ordering exists");
    return result;
  }

  // Compress the verified linear order into maximal verified stages.
  CurrentStateSnapshot state = request.state;
  std::vector<const Node*> batch;
  StageIndex stage_index(0);
  std::vector<Stage> stages;
  std::vector<Step> steps;
  std::vector<std::size_t> linear_order = context.order;

  auto flush = [&](std::vector<const Node*>& current, const CurrentStateSnapshot& entry,
                   StageCheck check, const char* rationale) {
    std::vector<StepId> ids;
    ids.reserve(current.size());
    for (const Node* node : current) {
      ids.push_back(node->id);
    }
    std::sort(ids.begin(), ids.end());
    Stage stage;
    stage.index = stage_index;
    stage.steps = ids;
    stage.rationale_code = rationale;
    stage.verified_permutations = check.permutations;
    stage.verified_applications = check.applications;
    for (const Node* node : current) {
      Step step;
      step.id = node->id;
      step.stage = stage_index;
      step.operation = node->operation;
      step.preconditions = derive_preconditions(entry, node->operation, evaluation);
      step.postconditions = derive_postconditions(entry, node->operation, evaluation);
      step.compensation = derive_compensation(entry, node->operation, evaluation);
      step.risk = derive_risk(node->operation);
      step.estimated_duration = derive_duration(node->operation);
      const Device* device = node->operation.device.empty()
                                 ? nullptr
                                 : entry.find_device(node->operation.device);
      if (device != nullptr && node->operation.requires_maintenance_window()) {
        for (const MaintenanceWindow& window : device->maintenance_windows) {
          if (window.contains(request.planning_instant)) {
            step.windows.push_back(window.id);
          }
        }
      }
      step.justification.governing_policy = request.constraints.governing_policy;
      step.justification.governing_policy_digest = request.constraints.governing_policy_digest;
      step.justification.authority_generation = request.state.authority_generation;
      step.justification.rationale_code = step.preconditions.empty() ? "no-precondition"
                                                                    : "statically-verified";
      step.justification.notes.push_back("operation class " +
                                         std::string(to_string(node->operation.operation_class())));
      steps.push_back(std::move(step));
    }
    stages.push_back(std::move(stage));
  };

  // Build the ordered application for the current batch in canonical step order.
  auto apply_batch = [&](std::vector<const Node*>& current, CurrentStateSnapshot& target) {
    std::vector<const Node*> ordered = current;
    std::sort(ordered.begin(), ordered.end(),
              [](const Node* lhs, const Node* rhs) { return lhs->id < rhs->id; });
    for (const Node* node : ordered) {
      auto applied = apply_operation(target, node->operation, evaluation);
      if (!applied.ok()) {
        return applied.status();
      }
      target = applied.value().state;
    }
    return Status::success();
  };

  // A proof that ended at a budget or at a stop request says nothing about the
  // stage: the result must say which of the two it was.
  auto reject = [&result](const StageCheck& check, const char* prefix) {
    result.limit_exceeded = check.limit_exceeded;
    result.cancelled = check.cancelled;
    result.message = check.limit_exceeded || check.cancelled ? check.message
                                                             : prefix + check.message;
  };

  for (const std::size_t index : linear_order) {
    if (batch.size() >= request.limits.max_stage_width) {
      const StageCheck batch_check = verify_stage(request, evaluation, state, batch, diagnostics, stop);
      if (!batch_check.ok) {
        reject(batch_check, "batch verification failed: ");
        return result;
      }
      const CurrentStateSnapshot entry = state;
      const Status apply_status = apply_batch(batch, state);
      if (!apply_status.ok()) {
        result.message = "batch application failed: " + apply_status.to_string();
        return result;
      }
      flush(batch, entry, batch_check,
            batch.size() > 1 ? "stage-width-bound" : "single-step-change");
      stage_index = StageIndex(stage_index.value() + 1);
      batch.clear();
    }
    if (!batch.empty() && batch_conflicts(batch, nodes[index].id)) {
      const StageCheck batch_check = verify_stage(request, evaluation, state, batch, diagnostics, stop);
      if (!batch_check.ok) {
        reject(batch_check, "batch verification failed: ");
        return result;
      }
      const CurrentStateSnapshot entry = state;
      const Status apply_status = apply_batch(batch, state);
      if (!apply_status.ok()) {
        result.message = "batch application failed: " + apply_status.to_string();
        return result;
      }
      flush(batch, entry, batch_check,
            batch.size() > 1 ? "dependency-ordered" : "single-step-change");
      stage_index = StageIndex(stage_index.value() + 1);
      batch.clear();
    }
    std::vector<const Node*> trial = batch;
    trial.push_back(&nodes[index]);
    const StageCheck check = verify_stage(request, evaluation, state, trial, diagnostics, stop);
    if (check.limit_exceeded || check.cancelled) {
      reject(check, "");
      return result;
    }
    if (check.ok) {
      batch = std::move(trial);
      continue;
    }
    if (batch.empty()) {
      result.message = "a step that was safe alone failed stage verification: " + check.message;
      return result;
    }
    const StageCheck batch_check = verify_stage(request, evaluation, state, batch, diagnostics, stop);
    if (!batch_check.ok) {
      reject(batch_check, "batch verification failed: ");
      return result;
    }
    {
      const CurrentStateSnapshot entry = state;
      const Status apply_status = apply_batch(batch, state);
      if (!apply_status.ok()) {
        result.message = "batch application failed: " + apply_status.to_string();
        return result;
      }
      flush(batch, entry, batch_check,
            batch.size() > 1 ? "safety-ordered" : "single-step-change");
    }
    stage_index = StageIndex(stage_index.value() + 1);
    batch.clear();
    batch.push_back(&nodes[index]);
    const StageCheck single = verify_stage(request, evaluation, state, batch, diagnostics, stop);
    if (!single.ok) {
      reject(single, "single-step stage failed verification: ");
      return result;
    }
  }
  if (!batch.empty()) {
    const CurrentStateSnapshot entry = state;
    const StageCheck batch_check = verify_stage(request, evaluation, state, batch, diagnostics, stop);
    if (!batch_check.ok) {
      reject(batch_check, "final batch verification failed: ");
      return result;
    }
    {
      const Status apply_status = apply_batch(batch, state);
      if (!apply_status.ok()) {
        result.message = "final batch application failed: " + apply_status.to_string();
        return result;
      }
    }
    flush(batch, entry, batch_check,
          batch.size() > 1 ? "independent-parallel-group" : "single-step-change");
    stage_index = StageIndex(stage_index.value() + 1);
    batch.clear();
  }

  result.stages = std::move(stages);
  result.steps = std::move(steps);
  result.linear_order = std::move(linear_order);
  result.final_state = std::move(state);
  result.ok = true;
  return result;
}

std::vector<InvariantId> verified_invariants_for(const SafetyConstraints& constraints) {
  std::set<InvariantId> invariants;
  for (const ConstraintItem& item : constraints.items) {
    if (!item.enabled) {
      continue;
    }
    switch (item.kind) {
      case ConstraintKind::connectivity:
        invariants.insert(InvariantId::connectivity);
        break;
      case ConstraintKind::failure_domain_redundancy:
        invariants.insert(InvariantId::failure_domain_redundancy);
        break;
      case ConstraintKind::path_diversity:
        invariants.insert(InvariantId::path_diversity);
        break;
      case ConstraintKind::capacity_headroom:
        invariants.insert(InvariantId::capacity_headroom);
        break;
      case ConstraintKind::maintenance_exclusion:
        invariants.insert(InvariantId::maintenance_exclusion);
        break;
      case ConstraintKind::maintenance_window:
        invariants.insert(InvariantId::maintenance_window);
        break;
      case ConstraintKind::drain_before_maintenance:
        invariants.insert(InvariantId::maintenance_window);
        break;
      case ConstraintKind::change_serialization:
        invariants.insert(InvariantId::change_serialization);
        invariants.insert(InvariantId::service_continuity);
        break;
      case ConstraintKind::workload_contract:
        invariants.insert(InvariantId::workload_contract);
        break;
      case ConstraintKind::capability_evidence:
        invariants.insert(InvariantId::capability_evidence);
        break;
      case ConstraintKind::generation_binding:
        invariants.insert(InvariantId::generation_binding);
        break;
      case ConstraintKind::rollback_metadata:
        break;
    }
  }
  invariants.insert(InvariantId::connectivity);
  return std::vector<InvariantId>(invariants.begin(), invariants.end());
}

CapabilitySet effective_capabilities(const PlanRequest& request, const Device& device) {
  CapabilitySet supported = device.spec.capabilities;
  if (request.constraints.enforced(ConstraintKind::capability_evidence)) {
    const CapabilityEvidence* evidence = request.evidence.find(device.id);
    if (evidence != nullptr) {
      supported = supported.intersect(evidence->capabilities);
    } else {
      supported = CapabilitySet();
    }
  }
  return supported;
}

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
  refusal.justification.checked_invariants = verified_invariants_for(request.constraints);
  if (!message.empty()) {
    refusal.justification.notes.push_back(std::move(message));
  }
  return refusal;
}

RefusalCode map_status(const Status& status) {
  switch (status.code()) {
    case ErrorCode::invalid_argument:
    case ErrorCode::malformed_input:
      return RefusalCode::unsatisfiable_target;
    case ErrorCode::unsupported_capability:
      return RefusalCode::impossible_transition;
    case ErrorCode::unsafe_transition:
    case ErrorCode::conflict:
    case ErrorCode::not_found:
    case ErrorCode::duplicate_identity:
      return RefusalCode::impossible_transition;
    case ErrorCode::capacity_exceeded:
    case ErrorCode::contradictory_constraints:
      return RefusalCode::contradictory_constraints;
    case ErrorCode::cancelled:
      return RefusalCode::cancelled;
    case ErrorCode::limit_exceeded:
    case ErrorCode::size_limit:
      return RefusalCode::search_limit_exceeded;
    case ErrorCode::stale_generation:
    case ErrorCode::stale_authority:
    case ErrorCode::stale_incarnation:
    case ErrorCode::stale_revision:
      return RefusalCode::stale_input;
    default:
      return RefusalCode::internal_verification_failed;
  }
}

struct BindingCheck {
  bool ok{true};
  std::string dimension;
  std::string message;
};

BindingCheck check_generation_binding(const PlanRequest& request) {
  BindingCheck check;
  if (request.target.authority != request.state.authority) {
    check.ok = false;
    check.dimension = "authority";
    check.message = "target intent authority '" + request.target.authority.str() +
                    "' does not match snapshot authority '" + request.state.authority.str() + "'";
    return check;
  }
  if (!(request.target.authority_generation == request.state.authority_generation)) {
    check.ok = false;
    check.dimension = "authority-generation";
    check.message = "target intent authority generation " +
                    std::to_string(request.target.authority_generation.value()) +
                    " does not match snapshot authority generation " +
                    std::to_string(request.state.authority_generation.value());
    return check;
  }
  if (!(request.target.based_on_generation == request.state.topology_generation)) {
    check.ok = false;
    check.dimension = "topology-generation";
    check.message = "target intent is based on topology generation " +
                    std::to_string(request.target.based_on_generation.value()) +
                    " but the snapshot generation is " +
                    std::to_string(request.state.topology_generation.value());
    return check;
  }
  if (!(request.target.based_on_epoch == request.state.epoch)) {
    check.ok = false;
    check.dimension = "epoch";
    check.message = "target intent is based on epoch " +
                    std::to_string(request.target.based_on_epoch.value()) +
                    " but the snapshot epoch is " + std::to_string(request.state.epoch.value());
    return check;
  }
  if (!(request.evidence.topology_generation == request.state.topology_generation)) {
    check.ok = false;
    check.dimension = "capability-evidence-generation";
    check.message = "capability evidence was observed at topology generation " +
                    std::to_string(request.evidence.topology_generation.value()) +
                    " but the snapshot generation is " +
                    std::to_string(request.state.topology_generation.value());
    return check;
  }
  if (!(request.evidence.boot_incarnation == request.state.boot_incarnation)) {
    check.ok = false;
    check.dimension = "boot-incarnation";
    check.message = "capability evidence belongs to boot incarnation " +
                    std::to_string(request.evidence.boot_incarnation.value()) +
                    " but the snapshot belongs to incarnation " +
                    std::to_string(request.state.boot_incarnation.value());
    return check;
  }
  if (request.constraints.enforced(ConstraintKind::generation_binding) &&
      !(request.constraints.authority_generation == request.state.authority_generation)) {
    check.ok = false;
    check.dimension = "constraint-authority-generation";
    check.message = "governing constraints were issued under authority generation " +
                    std::to_string(request.constraints.authority_generation.value()) +
                    " but the snapshot authority generation is " +
                    std::to_string(request.state.authority_generation.value());
    return check;
  }
  return check;
}

// ---------------------------------------------------------------------------
// Attempt: one complete planning pass under the current enforcement settings
// ---------------------------------------------------------------------------

struct Attempt {
  bool success{false};
  Plan plan;
  RefusalCode code{RefusalCode::internal_verification_failed};
  std::string summary;
  std::string message;
  std::vector<Violation> residual;
  std::vector<BlockedStep> blocked;
  std::vector<RejectedAlternative> rejected;
  bool cancelled{false};
  bool limit_exceeded{false};
};

const DesiredRoute* created_route(const PlanRequest& request, const RouteId& id) {
  if (request.state.find_route(id) != nullptr) {
    return nullptr;
  }
  for (const DesiredRoute& desired : request.target.routes) {
    if (desired.id == id && desired.action == DesiredAction::ensure) {
      return &desired;
    }
  }
  return nullptr;
}

// Devices whose runtime must carry the operation out. Operation resolves them
// against the current state; routes and links that this plan creates are resolved
// against the target intent, and the scope of a policy that is unbound against
// the policy that is bound now.
std::vector<DeviceId> executing_devices(const PlanRequest& request, const Operation& operation) {
  Operation resolved = operation;
  if (operation.kind == OperationKind::policy_unbind) {
    if (const PolicyObject* bound = request.state.find_policy(operation.policy)) {
      resolved.policy_target = bound->target;
    }
  }
  std::vector<DeviceId> devices = resolved.capability_subjects(request.state);
  auto add_route = [&request, &devices](const RouteId& id) {
    if (const DesiredRoute* route = created_route(request, id)) {
      devices.push_back(route->spec.source);
      devices.push_back(route->spec.sink);
    }
  };
  for (const RouteBinding& binding : operation.bindings) {
    add_route(binding.route);
  }
  if (operation.kind == OperationKind::policy_bind) {
    if (operation.policy_target.scope == PolicyScope::route) {
      if (const auto id = RouteId::parse(operation.policy_target.identity); id.ok()) {
        add_route(id.value());
      }
    }
    if (operation.policy_target.scope == PolicyScope::link) {
      for (const DesiredLink& desired : request.target.links) {
        if (desired.action == DesiredAction::ensure &&
            desired.id.str() == operation.policy_target.identity &&
            request.state.find_link(desired.id) == nullptr) {
          devices.push_back(desired.spec.endpoint_a);
          devices.push_back(desired.spec.endpoint_b);
        }
      }
    }
  }
  std::sort(devices.begin(), devices.end());
  devices.erase(std::unique(devices.begin(), devices.end()), devices.end());
  return devices;
}

Placement capacity_placement(CapacityUnits old_capacity, CapacityUnits old_reserved,
                             CapacityUnits new_capacity, CapacityUnits new_reserved,
                             bool can_wait) {
  if (new_capacity >= old_capacity && new_reserved <= old_reserved) {
    return Placement::front;
  }
  if (can_wait && new_capacity <= old_capacity && new_reserved >= old_reserved) {
    return Placement::back;
  }
  return Placement::anywhere;
}

// Only what follows from the definitions of the invariants: configuration and
// policies are read by none of them, a new device, link or unbound route carries
// nothing yet, and capacity is only ever an upper bound.
Placement placement_of(const CurrentStateSnapshot& state, const Operation& operation,
                       const std::vector<Operation>& operations) {
  // A step on a device whose windows move, or that leaves the fabric, may be
  // possible early and impossible late.
  auto can_wait = [&operations](const DeviceId& device) {
    for (const Operation& other : operations) {
      if (other.device == device && (other.kind == OperationKind::device_set_windows ||
                                     other.kind == OperationKind::device_remove)) {
        return false;
      }
    }
    return true;
  };
  switch (operation.kind) {
    case OperationKind::config_set:
    case OperationKind::config_clear:
    case OperationKind::policy_bind:
    case OperationKind::policy_unbind:
    case OperationKind::link_add:
    case OperationKind::route_add:
    case OperationKind::route_remove:
      return Placement::front;
    case OperationKind::device_add:
      return operation.device_spec.state == EntityState::present ? Placement::front
                                                                 : Placement::anywhere;
    case OperationKind::device_set_capacity: {
      const Device* device = state.find_device(operation.device);
      if (device == nullptr) {
        return Placement::anywhere;
      }
      return capacity_placement(device->spec.termination_capacity,
                                device->spec.termination_reserved, operation.capacity,
                                operation.device_spec.termination_reserved,
                                can_wait(operation.device));
    }
    case OperationKind::link_set_capacity: {
      const Link* link = state.find_link(operation.link);
      if (link == nullptr) {
        return Placement::anywhere;
      }
      return capacity_placement(link->spec.capacity, link->spec.reserved, operation.capacity,
                                operation.link_spec.reserved,
                                can_wait(link->spec.endpoint_a) && can_wait(link->spec.endpoint_b));
    }
    default:
      return Placement::anywhere;
  }
}

// Proofs that need no search: a step whose window is closed for the whole plan,
// or a final state that breaks an obligation whatever the order was. False means
// "not proven", nothing more.
bool no_ordering_can_exist(const PlanRequest& request, const EvaluationContext& evaluation,
                           const std::vector<Node>& nodes) {
  std::set<DeviceId> moved_windows;
  for (const Node& node : nodes) {
    if (node.operation.kind == OperationKind::device_set_windows) {
      moved_windows.insert(node.operation.device);
    }
  }
  for (const Node& node : nodes) {
    for (const Condition& condition :
         derive_preconditions(request.state, node.operation, evaluation)) {
      if (condition.kind != ConditionKind::maintenance_window_open &&
          condition.kind != ConditionKind::exclusion_inactive) {
        continue;
      }
      const auto device = DeviceId::parse(condition.subject.identity);
      if (!device.ok() || moved_windows.count(device.value()) != 0 ||
          request.state.find_device(device.value()) == nullptr) {
        continue;
      }
      const auto satisfied = evaluate_condition(request.state, condition, evaluation);
      if (satisfied.ok() && !satisfied.value()) {
        return true;
      }
    }
  }
  EvaluationContext ungated = evaluation;
  ungated.constraints = nullptr;
  CurrentStateSnapshot state = request.state;
  std::vector<char> applied(nodes.size(), 0);
  for (std::size_t count = 0; count < nodes.size(); ++count) {
    std::size_t next = nodes.size();
    for (std::size_t index = 0; index < nodes.size() && next == nodes.size(); ++index) {
      const std::vector<std::size_t>& before = nodes[index].predecessors;
      if (applied[index] == 0 &&
          std::all_of(before.begin(), before.end(),
                      [&applied](std::size_t predecessor) { return applied[predecessor] != 0; })) {
        next = index;
      }
    }
    if (next == nodes.size()) {
      return false;
    }
    auto result = apply_operation(state, nodes[next].operation, ungated);
    if (!result.ok()) {
      return false;
    }
    state = std::move(result.value().state);
    applied[next] = 1;
  }
  return !state_is_safe(state, evaluation);
}

// `request` is planned from and canonical; `bound` is the request the plan is
// bound to and verified against.
Attempt run_attempt(const PlanRequest& request, const PlanRequest& bound,
                    PlanDiagnostics& diagnostics, const StopToken& stop,
                    std::uint32_t candidate_count) {
  Attempt attempt;
  const EvaluationContext evaluation{request.planning_instant, &request.constraints,
                                     &request.evidence, &request.state};

  auto derived = derive_operations(request.state, request.target, evaluation);
  if (!derived.ok()) {
    attempt.code = map_status(derived.status());
    attempt.summary = "target-derivation-failed";
    attempt.message = derived.status().to_string();
    return attempt;
  }
  const std::vector<Operation>& operations = derived.value().operations;
  if (operations.size() > request.limits.max_steps) {
    attempt.code = RefusalCode::search_limit_exceeded;
    attempt.summary = "step-budget-exceeded";
    attempt.message = "target requires " + std::to_string(operations.size()) +
                      " operations which exceeds the configured step budget of " +
                      std::to_string(request.limits.max_steps);
    return attempt;
  }
  for (const std::string& note : derived.value().notes) {
    attempt.rejected.push_back(RejectedAlternative{"target-noop", note, InvariantId::connectivity,
                                                   {EntityRef::global()}});
  }

  // Capability gating: an operation whose capability is absent is impossible,
  // not merely unsafe.
  for (const Operation& operation : operations) {
    const ChangeCapability capability = operation.required_capability();
    if (capability == ChangeCapability::none) {
      continue;
    }
    for (const DeviceId& subject : executing_devices(request, operation)) {
      const Device* device = request.state.find_device(subject);
      if (device == nullptr) {
        // The device is created by this plan: its declared target capabilities
        // gate the operation, because no evidence can exist for it yet.
        CapabilitySet declared;
        for (const DesiredDevice& desired : request.target.devices) {
          if (desired.id == subject && desired.action == DesiredAction::ensure) {
            declared = desired.spec.capabilities;
            break;
          }
        }
        if (declared.has(capability)) {
          continue;
        }
        attempt.code = RefusalCode::capability_missing;
        attempt.summary = "capability-unsupported";
        attempt.message = "device '" + subject.str() +
                          "' is created by this plan without declaring capability '" +
                          std::string(to_string(capability)) + "' required by operation '" +
                          operation.to_string() + "'";
        attempt.rejected.push_back(RejectedAlternative{"capability", attempt.message,
                                                       InvariantId::capability_evidence,
                                                       {EntityRef::of(subject)}});
        return attempt;
      }
      const CapabilitySet supported = effective_capabilities(request, *device);
      if (!supported.has(capability)) {
        attempt.code = RefusalCode::capability_missing;
        attempt.summary = "capability-unsupported";
        attempt.message = "device '" + subject.str() + "' does not support capability '" +
                          std::string(to_string(capability)) + "' required by operation '" +
                          operation.to_string() + "'";
        attempt.rejected.push_back(RejectedAlternative{"capability", attempt.message,
                                                       InvariantId::capability_evidence,
                                                       {EntityRef::of(subject)}});
        return attempt;
      }
    }
  }

  const std::vector<Violation> initial = check_invariants(request.state, evaluation);
  ++diagnostics.invariant_evaluations;
  std::vector<Violation> hard_initial;
  for (const Violation& violation : initial) {
    if (violation.severity == Severity::violation) {
      hard_initial.push_back(violation);
    }
  }
  if (!hard_initial.empty()) {
    attempt.code = RefusalCode::unsafe_initial_state;
    attempt.summary = "current-state-unsafe";
    attempt.message =
        "the current authoritative state already violates " +
        std::to_string(hard_initial.size()) +
        " declared obligation(s); the planner never plans from an unsafe state";
    attempt.residual = hard_initial;
    return attempt;
  }

  if (operations.empty()) {
    attempt.success = true;
    attempt.plan.id = request.plan_id;
    attempt.plan.generation = request.generation;
    attempt.plan.lineage = request.lineage;
    attempt.plan.binding = bound.binding();
    attempt.plan.planning_instant = request.planning_instant;
    attempt.plan.request_digest = bound.request_digest();
    attempt.plan.objective = ObjectiveVector{};
    attempt.plan.verified_invariants = verified_invariants_for(request.constraints);
    attempt.plan.justification.governing_policy = request.constraints.governing_policy;
    attempt.plan.justification.governing_policy_digest = request.constraints.governing_policy_digest;
    attempt.plan.justification.authority_generation = request.state.authority_generation;
    attempt.plan.justification.checked_invariants = attempt.plan.verified_invariants;
    attempt.plan.justification.rationale_code = "already-converged";
    attempt.plan.justification.notes.push_back(
        "the authoritative state already satisfies the target intent; no steps are required");
    attempt.plan.label = request.label;
    attempt.summary = "already-converged";
    attempt.message = "no operations required";
    return attempt;
  }

  auto conflicts = derive_dependencies(request.state, operations, evaluation);
  if (!conflicts.ok()) {
    attempt.code = map_status(conflicts.status());
    attempt.summary = "dependency-derivation-failed";
    attempt.message = conflicts.status().to_string();
    return attempt;
  }
  const std::vector<DependencyEdge>& edges = conflicts.value().edges;

  std::vector<Node> nodes;
  nodes.reserve(operations.size());
  std::map<std::string, std::size_t> index_by_step;
  for (std::size_t i = 0; i < operations.size(); ++i) {
    Node node;
    node.operation = operations[i];
    node.id = step_id_for(operations[i]);
    if (!index_by_step.emplace(node.id.str(), i).second) {
      attempt.code = RefusalCode::impossible_transition;
      attempt.summary = "duplicate-operation-identity";
      attempt.message = "two derived operations share the step identity '" + node.id.str() + "'";
      return attempt;
    }
    nodes.push_back(std::move(node));
  }
  for (const DependencyEdge& edge : edges) {
    const auto from = index_by_step.find(edge.from.str());
    const auto to = index_by_step.find(edge.to.str());
    if (from == index_by_step.end() || to == index_by_step.end()) {
      continue;
    }
    nodes[to->second].predecessors.push_back(from->second);
    ++nodes[from->second].successors;
  }

  const std::vector<InvariantId> invariants = verified_invariants_for(request.constraints);
  static constexpr Strategy kStrategies[] = {Strategy::safety_first, Strategy::unlock_first,
                                             Strategy::maintenance_first,
                                             Strategy::reverse_canonical};

  bool have_best = false;
  Plan best_plan;
  ObjectiveVector best_vector;
  FailureInfo best_failure;
  bool saw_limit_exceeded = false;
  bool saw_verification_failure = false;
  std::string limit_summary = "scheduling-budget-exhausted";
  std::string limit_message;
  std::vector<RejectedAlternative> rejected;
  std::string not_reached;
  const std::string no_ordering = ": no safe ordering exists";

  // Schedules, verifies and compares one candidate. False when the run was
  // cancelled.
  auto run_candidate = [&](Strategy strategy, const std::vector<Node>& candidate_nodes,
                           DeadEnds* dead_ends) {
    ++diagnostics.candidates_evaluated;
    SchedulerResult scheduled = schedule(request, evaluation, candidate_nodes, edges, strategy,
                                         diagnostics, stop, dead_ends);
    if (scheduled.cancelled) {
      return false;
    }
    if (scheduled.limit_exceeded) {
      saw_limit_exceeded = true;
      limit_message = scheduled.message;
      rejected.push_back(RejectedAlternative{"candidate-limit",
                                             std::string(strategy_code(strategy)) + ": " +
                                                 scheduled.message,
                                             InvariantId::connectivity, {EntityRef::global()}});
      return true;
    }
    if (!scheduled.ok) {
      if (scheduled.failure.has_failure && !best_failure.has_failure) {
        best_failure = scheduled.failure;
      }
      if (dead_ends == nullptr) {
        rejected.push_back(RejectedAlternative{
            "candidate-unsafe", std::string(strategy_code(strategy)) + ": " + scheduled.message,
            InvariantId::connectivity, {EntityRef::global()}});
      }
      return true;
    }
    // Every difference between the reached state and the target must be gone; a
    // step that changes less than the target asks for is not a plan.
    const auto leftover = derive_operations(scheduled.final_state, request.target, evaluation);
    if (!leftover.ok() || !leftover.value().operations.empty()) {
      not_reached = leftover.ok() ? "the operation set does not reach the target: '" +
                                        leftover.value().operations.front().to_string() +
                                        "' is still required after every step was applied"
                                  : leftover.status().to_string();
      return true;
    }
    std::vector<DependencyEdge> candidate_edges = edges;
    if (dead_ends != nullptr) {
      // The exact search obeys structural prerequisites only. A conflict edge
      // records that two steps must not share a stage; its direction is the
      // order in which they were proven safe.
      std::map<std::string, std::size_t> position;
      for (std::size_t i = 0; i < scheduled.linear_order.size(); ++i) {
        position[candidate_nodes[scheduled.linear_order[i]].id.str()] = i;
      }
      for (DependencyEdge& edge : candidate_edges) {
        if (position[edge.to.str()] < position[edge.from.str()]) {
          std::swap(edge.from, edge.to);
        }
      }
      std::sort(candidate_edges.begin(), candidate_edges.end());
    }

    Plan candidate_plan;
    candidate_plan.id = request.plan_id;
    candidate_plan.generation = request.generation;
    candidate_plan.lineage = request.lineage;
    candidate_plan.binding = bound.binding();
    candidate_plan.planning_instant = request.planning_instant;
    candidate_plan.request_digest = bound.request_digest();
    candidate_plan.stages = scheduled.stages;
    candidate_plan.steps = scheduled.steps;
    candidate_plan.edges = candidate_edges;
    candidate_plan.verified_invariants = invariants;
    candidate_plan.objective =
        evaluate_objective_vector(candidate_plan.stages, candidate_plan.steps, candidate_edges);
    candidate_plan.justification.governing_policy = request.constraints.governing_policy;
    candidate_plan.justification.governing_policy_digest =
        request.constraints.governing_policy_digest;
    candidate_plan.justification.authority_generation = request.state.authority_generation;
    candidate_plan.justification.checked_invariants = invariants;
    candidate_plan.justification.rationale_code = strategy_code(strategy);
    candidate_plan.justification.notes.push_back(
        std::string("candidate ordering produced by strategy ") + strategy_code(strategy));
    candidate_plan.justification.notes.push_back(
        "verified " + std::to_string(scheduled.stages.size()) + " stage(s) over " +
        std::to_string(candidate_plan.steps.size()) + " step(s)");
    candidate_plan.label = request.label;
    for (Step& step : candidate_plan.steps) {
      step.justification.checked_invariants = invariants;
      step.justification.evidence.push_back(EntityRef::global());
    }

    const VerificationReport report = verify_plan(candidate_plan, bound, true);
    if (!report.ok) {
      saw_verification_failure = true;
      rejected.push_back(RejectedAlternative{"candidate-verification-failed",
                                             std::string(strategy_code(strategy)) + ": " +
                                                 report.explain(),
                                             InvariantId::connectivity,
                                             {EntityRef::global()}});
      return true;
    }
    candidate_plan.verification_digest = report.trace_digest;
    candidate_plan.verified_permutations = report.permutations_verified;

    if (!have_best) {
      best_plan = std::move(candidate_plan);
      best_vector = best_plan.objective;
      have_best = true;
      return true;
    }
    const Objective& objective = request.objective;
    if (objective_prefers(objective, candidate_plan.objective, best_vector)) {
      rejected.push_back(RejectedAlternative{
          "objective-loss",
          std::string("previous candidate lost: ") +
              explain_objective_loss(objective, best_vector, candidate_plan.objective),
          InvariantId::connectivity, {EntityRef::global()}});
      best_plan = std::move(candidate_plan);
      best_vector = best_plan.objective;
    } else {
      rejected.push_back(RejectedAlternative{
          "objective-loss",
          std::string(strategy_code(strategy)) + " candidate rejected: " +
              explain_objective_loss(objective, candidate_plan.objective, best_vector),
          InvariantId::connectivity, {EntityRef::global()}});
    }
    return true;
  };
  auto cancelled_attempt = [&attempt]() {
    attempt.cancelled = true;
    attempt.code = RefusalCode::cancelled;
    attempt.summary = "cancelled";
    attempt.message = "planning was cancelled before a plan was published";
    return attempt;
  };

  for (std::uint32_t candidate = 0; candidate < candidate_count && candidate < 4; ++candidate) {
    if (stop.stop_requested()) {
      return cancelled_attempt();
    }
    if (diagnostics.scheduling_attempts >= request.limits.max_scheduling_attempts) {
      // A finished candidate is a verified plan: the budget only ends the search
      // for a better one.
      saw_limit_exceeded = true;
      limit_summary = "scheduling-attempt-budget-exhausted";
      limit_message = "the scheduling attempt budget (" +
                      std::to_string(request.limits.max_scheduling_attempts) +
                      ") was exhausted before a candidate ordering could be completed";
      if (have_best) {
        rejected.push_back(RejectedAlternative{
            "candidate-limit",
            std::string(strategy_code(kStrategies[candidate])) +
                ": the scheduling attempt budget was exhausted before this candidate",
            InvariantId::connectivity, {EntityRef::global()}});
      }
      break;
    }
    if (!run_candidate(kStrategies[candidate], nodes, nullptr)) {
      return cancelled_attempt();
    }
    if (!not_reached.empty()) {
      break;
    }
  }

  // The strategies follow one ordering each. Before the planner claims that no
  // ordering exists, all of them are searched.
  if (!have_best && !saw_limit_exceeded && !saw_verification_failure && not_reached.empty() &&
      !no_ordering_can_exist(request, evaluation, nodes)) {
    std::vector<Node> exact_nodes = nodes;
    for (Node& node : exact_nodes) {
      node.predecessors.clear();
      node.placement = placement_of(request.state, node.operation, operations);
    }
    for (const DependencyEdge& edge : edges) {
      if (edge.reason == DependencyReason::structural_prerequisite) {
        exact_nodes[index_by_step.at(edge.to.str())].predecessors.push_back(
            index_by_step.at(edge.from.str()));
      }
    }
    DeadEnds dead_ends(exact_nodes.size());
    for (std::uint32_t candidate = 0; candidate < candidate_count && candidate < 4; ++candidate) {
      if (!run_candidate(kStrategies[candidate], exact_nodes, &dead_ends)) {
        return cancelled_attempt();
      }
      if (!have_best || saw_limit_exceeded) {
        break;  // proven for every strategy, or out of budget
      }
    }
  }

  if (!have_best && !not_reached.empty()) {
    attempt.code = RefusalCode::unsatisfiable_target;
    attempt.summary = "target-not-reached";
    attempt.message = not_reached;
    attempt.rejected = std::move(rejected);
    return attempt;
  }

  if (!have_best) {
    attempt.limit_exceeded = saw_limit_exceeded;
    if (saw_limit_exceeded) {
      attempt.code = RefusalCode::search_limit_exceeded;
      attempt.summary = limit_summary;
      attempt.message = limit_message;
    } else if (saw_verification_failure) {
      attempt.code = RefusalCode::internal_verification_failed;
      attempt.summary = "plan-verification-failed";
      attempt.message = "a scheduled candidate did not pass the independent verification";
    } else {
      attempt.code = RefusalCode::no_safe_ordering;
      attempt.summary = "no-safe-ordering";
      attempt.message =
          "no ordering of the derived operations keeps every declared "
          "obligation satisfied; the blocked steps are reported with the "
          "obligation that blocks them";
    }
    if (best_failure.has_failure) {
      BlockedStep blocked;
      blocked.id = best_failure.step;
      blocked.operation = best_failure.operation;
      blocked.violations = best_failure.violations;
      blocked.unsatisfied_preconditions = best_failure.unsatisfied;
      blocked.blocking_code = best_failure.code;
      attempt.blocked.push_back(std::move(blocked));
      attempt.residual = best_failure.violations;
    }
    attempt.rejected = std::move(rejected);
    return attempt;
  }

  for (RejectedAlternative& alternative : rejected) {
    // A plan exists, so what a strategy ran into was a dead end of its own.
    const std::size_t at = alternative.detail.rfind(no_ordering);
    if (alternative.code == "candidate-unsafe" && at != std::string::npos) {
      alternative.detail =
          alternative.detail.substr(0, at) + ": this ordering reached a state no step can leave safely";
    }
  }
  for (const RejectedAlternative& alternative : rejected) {
    best_plan.rejected.push_back(alternative);
  }
  attempt.success = true;
  attempt.summary = "plan-generated";
  attempt.message = "plan generated under strategy " + best_plan.justification.rationale_code;
  attempt.plan = std::move(best_plan);
  attempt.rejected = rejected;
  return attempt;
}

// Locates the earliest instant at which no touched device is inside an exclusion
// window and every device touched by a maintenance-class operation has a
// maintenance window open. Only enforced obligations are asked for.
Result<TimestampNs> shift_instant(const PlanRequest& request,
                                  const std::vector<Operation>& operations) {
  const bool exclusions = request.constraints.enforced(ConstraintKind::maintenance_exclusion);
  const bool windows = request.constraints.enforced(ConstraintKind::maintenance_window);
  struct Subject {
    const Device* device{nullptr};
    bool needs_window{false};
    // Windows this plan gives the device; they are open to a later step.
    const std::vector<MaintenanceWindow>* planned{nullptr};
  };
  std::map<DeviceId, Subject> subjects;
  for (const Operation& operation : operations) {
    for (const DeviceId& id : executing_devices(request, operation)) {
      const Device* device = request.state.find_device(id);
      if (device == nullptr) {
        continue;
      }
      Subject& subject = subjects[id];
      subject.device = device;
      if (operation.requires_maintenance_window() && operation.device == id) {
        subject.needs_window = windows;
      }
      if (operation.kind == OperationKind::device_set_windows) {
        subject.planned = &operation.maintenance_windows;
      }
    }
  }

  std::vector<TimestampNs> candidates;
  candidates.push_back(request.planning_instant);
  auto add_candidate = [&candidates, &request](TimestampNs instant) {
    if (instant >= request.planning_instant) {
      candidates.push_back(instant);
    }
  };
  for (const auto& [id, subject] : subjects) {
    for (const MaintenanceWindow& window : subject.device->maintenance_windows) {
      add_candidate(window.begin);
    }
    for (const ExclusionWindow& window : subject.device->exclusions) {
      add_candidate(window.end);
    }
    if (subject.planned != nullptr) {
      for (const MaintenanceWindow& window : *subject.planned) {
        add_candidate(window.begin);
      }
    }
  }
  std::sort(candidates.begin(), candidates.end());
  candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

  auto usable = [&subjects, exclusions](TimestampNs instant, bool with_planned) {
    for (const auto& [id, subject] : subjects) {
      if (exclusions && !change_permitted_at(*subject.device, instant, nullptr)) {
        return false;
      }
      if (!subject.needs_window || maintenance_permitted_at(*subject.device, instant, nullptr)) {
        continue;
      }
      if (!with_planned || subject.planned == nullptr ||
          std::none_of(subject.planned->begin(), subject.planned->end(),
                       [instant](const MaintenanceWindow& window) {
                         return window.contains(instant);
                       })) {
        return false;
      }
    }
    return true;
  };
  for (const bool with_planned : {false, true}) {
    for (const TimestampNs candidate : candidates) {
      if (usable(candidate, with_planned)) {
        return candidate;
      }
    }
  }
  return Status::error(ErrorCode::unsafe_transition,
                       "no instant satisfies the maintenance windows and exclusion windows of "
                       "every device touched by the plan");
}

std::vector<BlockingConstraint> minimise_blocking_core(const PlanRequest& request,
                                                       const Refusal& base,
                                                       PlanDiagnostics& diagnostics,
                                                       const StopToken& stop, bool& undecided) {
  std::vector<BlockingConstraint> blocking;
  std::vector<std::size_t> enabled_slots;
  for (std::size_t i = 0; i < request.constraints.items.size(); ++i) {
    if (request.constraints.items[i].enabled) {
      enabled_slots.push_back(i);
    }
  }
  if (enabled_slots.empty()) {
    return blocking;
  }

  // Nothing when the question was not answered: cancelled, or out of budget.
  auto attempt_with = [&request, &diagnostics, &stop, &undecided](
                          const std::vector<std::size_t>& disabled) -> std::optional<bool> {
    if (stop.stop_requested() || diagnostics.core_minimisation_attempts >=
                                     request.limits.max_core_minimisation_attempts) {
      undecided = true;
      return std::nullopt;
    }
    PlanRequest trial = request;
    for (const std::size_t slot : disabled) {
      trial.constraints.items[slot].enabled = false;
    }
    ++diagnostics.core_minimisation_attempts;
    const Attempt attempt = run_attempt(trial, trial, diagnostics, stop, 1);
    if (!attempt.success &&
        (attempt.cancelled || attempt.code == RefusalCode::search_limit_exceeded)) {
      undecided = true;
      return std::nullopt;
    }
    return attempt.success;
  };

  // Start from every obligation. Relaxing one of them can change which steps are
  // derived, so a failure here still leaves the single obligations to be tried.
  std::vector<std::size_t> disabled = enabled_slots;
  if (!attempt_with(disabled).value_or(false)) {
    disabled.clear();
    for (auto slot = enabled_slots.rbegin(); slot != enabled_slots.rend(); ++slot) {
      if (attempt_with({*slot}).value_or(false)) {
        disabled = {*slot};
        break;
      }
    }
  }
  if (disabled.empty()) {
    return blocking;
  }
  // Irreducibility pass: a disabled item that is not needed to unblock planning
  // is re-enabled, so the reported core is minimal.
  for (std::size_t index = 0; index < disabled.size() && disabled.size() > 1;) {
    std::vector<std::size_t> trial;
    for (std::size_t k = 0; k < disabled.size(); ++k) {
      if (k != index) {
        trial.push_back(disabled[k]);
      }
    }
    if (attempt_with(trial).value_or(false)) {
      disabled = std::move(trial);
      continue;
    }
    ++index;
  }

  for (const std::size_t slot : disabled) {
    const ConstraintItem& item = request.constraints.items[slot];
    BlockingConstraint entry;
    entry.kind = item.kind;
    entry.id = item.id;
    entry.justification_code = item.justification_code;
    switch (item.kind) {
      case ConstraintKind::connectivity:
        entry.invariant = InvariantId::connectivity;
        break;
      case ConstraintKind::failure_domain_redundancy:
        entry.invariant = InvariantId::failure_domain_redundancy;
        break;
      case ConstraintKind::path_diversity:
        entry.invariant = InvariantId::path_diversity;
        break;
      case ConstraintKind::capacity_headroom:
        entry.invariant = InvariantId::capacity_headroom;
        break;
      case ConstraintKind::maintenance_exclusion:
        entry.invariant = InvariantId::maintenance_exclusion;
        break;
      case ConstraintKind::maintenance_window:
      case ConstraintKind::drain_before_maintenance:
        entry.invariant = InvariantId::maintenance_window;
        break;
      case ConstraintKind::change_serialization:
        entry.invariant = InvariantId::change_serialization;
        break;
      case ConstraintKind::workload_contract:
        entry.invariant = InvariantId::workload_contract;
        break;
      case ConstraintKind::capability_evidence:
        entry.invariant = InvariantId::capability_evidence;
        break;
      case ConstraintKind::generation_binding:
        entry.invariant = InvariantId::generation_binding;
        break;
      case ConstraintKind::rollback_metadata:
        entry.invariant = InvariantId::service_continuity;
        break;
    }
    entry.message = "no safe ordering exists while obligation '" + item.id.str() + "' (" +
                    std::string(to_string(item.kind)) + ") is enforced";
    for (const Violation& violation : base.residual_violations) {
      if (violation.invariant == entry.invariant) {
        for (const EntityRef& reference : violation.evidence) {
          entry.evidence.push_back(reference);
        }
      }
    }
    std::sort(entry.evidence.begin(), entry.evidence.end());
    entry.evidence.erase(std::unique(entry.evidence.begin(), entry.evidence.end()),
                         entry.evidence.end());
    blocking.push_back(std::move(entry));
  }
  std::sort(blocking.begin(), blocking.end());
  return blocking;
}

}  // namespace

// ---------------------------------------------------------------------------
// Public entry point
// ---------------------------------------------------------------------------

PlanResult generate_plan(const PlanRequest& request, const StopToken& stop) {
  PlanDiagnostics diagnostics;

  {
    const Status status = request.validate();
    if (!status.ok()) {
      return PlanResult::from_refusal(
          make_refusal(request, RefusalCode::input_invalid, "input-invalid", status.to_string()),
          diagnostics);
    }
  }

  const BindingCheck binding = check_generation_binding(request);
  if (!binding.ok) {
    return PlanResult::from_refusal(
        make_refusal(request, RefusalCode::stale_input, "stale-" + binding.dimension,
                     binding.message),
        diagnostics);
  }

  // Planning works on canonical collections; the plan stays bound to the request
  // as it was supplied.
  PlanRequest bound = request;
  PlanRequest effective = request;
  effective.state.canonicalize();
  effective.target.canonicalize();
  effective.constraints.canonicalize();
  effective.evidence.canonicalize();
  if (request.limits.allow_window_shift) {
    auto derived = derive_operations(
        effective.state, effective.target,
        EvaluationContext{effective.planning_instant, &effective.constraints, &effective.evidence,
                          &effective.state});
    if (derived.ok()) {
      auto shifted = shift_instant(effective, derived.value().operations);
      if (!shifted.ok()) {
        return PlanResult::from_refusal(
            make_refusal(bound, RefusalCode::contradictory_constraints,
                         "no-permitted-maintenance-instant", shifted.status().message()),
            diagnostics);
      }
      if (!(shifted.value() == request.planning_instant)) {
        diagnostics.window_shift_applied = true;
      }
      effective.planning_instant = shifted.value();
      bound.planning_instant = shifted.value();
    }
  }

  auto cancelled = [&bound, &diagnostics]() {
    return PlanResult::from_refusal(
        make_refusal(bound, RefusalCode::cancelled, "cancelled",
                     "planning was cancelled before a plan was published"),
        diagnostics);
  };
  Attempt attempt =
      run_attempt(effective, bound, diagnostics, stop, request.limits.max_candidates);
  // Asked once more after the last piece of work, whatever its outcome was: a
  // cancelled run publishes nothing.
  if (attempt.cancelled || stop.stop_requested()) {
    return cancelled();
  }
  if (attempt.success) {
    return PlanResult::from_plan(std::move(attempt.plan), diagnostics);
  }

  Refusal refusal = make_refusal(bound, attempt.code, attempt.summary, attempt.message);
  refusal.blocked_steps = attempt.blocked;
  refusal.residual_violations = attempt.residual;
  refusal.rejected = attempt.rejected;
  const bool search_core = attempt.code == RefusalCode::no_safe_ordering ||
                           attempt.code == RefusalCode::unsafe_initial_state ||
                           attempt.code == RefusalCode::contradictory_constraints;
  bool undecided = false;
  if (search_core) {
    refusal.blocking = minimise_blocking_core(effective, refusal, diagnostics, stop, undecided);
    if (stop.stop_requested()) {
      return cancelled();
    }
  }
  std::sort(refusal.residual_violations.begin(), refusal.residual_violations.end());
  std::sort(refusal.blocked_steps.begin(), refusal.blocked_steps.end(),
            [](const BlockedStep& lhs, const BlockedStep& rhs) { return lhs.id < rhs.id; });
  std::sort(refusal.rejected.begin(), refusal.rejected.end());
  if (search_core && undecided) {
    refusal.justification.notes.push_back(
        refusal.blocking.empty()
            ? "the search for the blocking obligations ended at its budget before it named one"
            : "the search for the blocking obligations ended at its budget; the reported set may "
              "not be minimal");
  } else if (search_core && refusal.blocking.empty()) {
    refusal.justification.notes.push_back(
        "no single declared obligation could be relaxed to obtain a plan; the block is "
        "structural");
  }
  return PlanResult::from_refusal(std::move(refusal), diagnostics);
}

}  // namespace cplan
