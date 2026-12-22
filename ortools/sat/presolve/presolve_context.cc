// Copyright 2010-2025 Google LLC
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "ortools/sat/presolve/presolve_context.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/flags/flag.h"
#include "absl/functional/function_ref.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/numeric/bits.h"
#include "absl/numeric/int128.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/arena.h"
#include "google/protobuf/repeated_field.h"
#include "google/protobuf/repeated_ptr_field.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/port/proto_utils.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/lp_utils.h"
#include "ortools/sat/lrat_proof_handler.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_canonical_checker.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/affine_relation.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

ABSL_FLAG(bool, cp_model_debug_postsolve, false,
          "DEBUG ONLY. When set to true, the mapping_model.proto will contain "
          "file:line of the code that created that constraint. This is helpful "
          "for debugging postsolve");

namespace operations_research {
namespace sat {

int SavedLiteral::Get(PresolveContext* context) const {
  return context->GetLiteralRepresentative(ref_);
}

int SavedVariable::Get() const { return var_; }

void LazyConstraintVariableGraph::UpdateLinear1Usage(const ConstraintProto& ct,
                                                     int c) {
  const int old_var = constraint_to_linear1_var_[c];
  if (old_var >= 0) {
    var_to_num_linear1_[old_var]--;
    DCHECK_GE(var_to_num_linear1_[old_var], 0);
  }
  if (ct.constraint_case() == ConstraintProto::ConstraintCase::kLinear &&
      ct.linear().vars().size() == 1) {
    const int var = ct.linear().vars(0);
    constraint_to_linear1_var_[c] = var;
    var_to_num_linear1_[var]++;
  } else {
    constraint_to_linear1_var_[c] = -1;
  }
}

void LazyConstraintVariableGraph::MaybeResizeIntervalData() {
  // Lazy allocation so that we only do that if there are some intervals.
  const int num_constraints = constraint_to_vars_.size();
  if (constraint_to_intervals_.size() != num_constraints) {
    constraint_to_intervals_.resize(num_constraints);
    interval_usage_.resize(num_constraints);
  }
}

void LazyConstraintVariableGraph::AddVariableUsage(int c) {
  DeterministicTimer<{.scale = 8.7e-08, .offset = 8.2e-08}> timer(time_limit_);
  const ConstraintProto& ct = cp_model_.constraints(c);

  constraint_to_vars_[c] = UsedVariables(ct);
  uint64_t work_done = constraint_to_vars_[c].size();
  for (const int v : constraint_to_vars_[c]) {
    DCHECK_LT(v, var_to_constraints_.size());
    DCHECK(!var_was_removed_[v]);
    var_to_constraints_[v].insert(c);
  }

  std::vector<int> used_interval = UsedIntervals(ct);
  if (!used_interval.empty()) {
    MaybeResizeIntervalData();
    constraint_to_intervals_[c].swap(used_interval);
    work_done += constraint_to_intervals_[c].size();
    for (const int i : constraint_to_intervals_[c]) interval_usage_[i]++;
  }

  const ConstraintProto::ConstraintCase type = ct.constraint_case();
  constraint_to_type_[c] = type;
  if (type != ConstraintProto::CONSTRAINT_NOT_SET) {
    DCHECK_LE(static_cast<int>(type), kLargestConstraintType);
    type_to_constraints_[type].push_back(c);
  }

  UpdateLinear1Usage(ct, c);
  timer.Advance(work_done);

#ifdef CHECK_HINT
  //  Crash if the loaded hint is infeasible for this constraint.
  //  This is helpful to debug a wrong presolve that kills a feasible solution.
  if (cp_model_.has_solution_hint() && solution_crush_.SolutionIsLoaded() &&
      !ConstraintIsFeasible(cp_model_, ct, solution_crush_.GetVarValues())) {
    LOG(FATAL) << "Hint infeasible for constraint #" << c << " : "
               << ct.ShortDebugString();
  }
#endif
}

void LazyConstraintVariableGraph::EraseFromVarToConstraint(int var, int c) {
  var_to_constraints_[var].erase(c);
  if (var_to_constraints_[var].size() <= 3) {
    var_with_reduced_small_degree_.Set(var);
  }
}

void LazyConstraintVariableGraph::UpdateConstraintVariableUsage(int c) {
  DCHECK_EQ(constraint_to_vars_.size(), cp_model_.constraints_size());
  DeterministicTimer<{.scale = 8.9e-09, .offset = 3.3e-07}> timer(time_limit_);
  const ConstraintProto& ct = cp_model_.constraints(c);
  uint64_t work_done = 0;

  // We don't optimize the interval usage as this is not super frequent.
  std::vector<int> used_interval = UsedIntervals(ct);
  if (c < constraint_to_intervals_.size() || !used_interval.empty()) {
    MaybeResizeIntervalData();
    work_done += constraint_to_intervals_[c].size() + used_interval.size();
    for (const int i : constraint_to_intervals_[c]) interval_usage_[i]--;
    constraint_to_intervals_[c].swap(used_interval);
    for (const int i : constraint_to_intervals_[c]) interval_usage_[i]++;
  }

  // For the variables, we avoid an erase() followed by an insert() for the
  // variables that didn't change.
  std::vector<int> new_usage = UsedVariables(ct);
  const absl::Span<const int> old_usage = constraint_to_vars_[c];
  const int old_size = old_usage.size();
  work_done += new_usage.size() + old_size;
  int i = 0;
  for (const int var : new_usage) {
    DCHECK(!VariableWasRemoved(var));
    while (i < old_size && old_usage[i] < var) {
      EraseFromVarToConstraint(old_usage[i], c);
      ++i;
    }
    if (i < old_size && old_usage[i] == var) {
      ++i;
    } else {
      var_to_constraints_[var].insert(c);
    }
  }
  for (; i < old_size; ++i) {
    EraseFromVarToConstraint(old_usage[i], c);
  }
  constraint_to_vars_[c].swap(new_usage);

  const ConstraintProto::ConstraintCase old_type = constraint_to_type_[c];
  const ConstraintProto::ConstraintCase new_type = ct.constraint_case();
  if (new_type != old_type) {
    constraint_to_type_[c] = new_type;
    if (old_type != ConstraintProto::CONSTRAINT_NOT_SET) {
      type_constraints_dirty_[old_type] = true;
    }
    if (new_type != ConstraintProto::CONSTRAINT_NOT_SET) {
      DCHECK_LE(static_cast<int>(new_type), kLargestConstraintType);
      type_to_constraints_[new_type].push_back(c);
      type_constraints_dirty_[new_type] = true;
    }
  }

  UpdateLinear1Usage(ct, c);
  timer.Advance(work_done);

#ifdef CHECK_HINT
  // Crash if the loaded hint is infeasible for this constraint.
  // This is helpful to debug a wrong presolve that kills a feasible solution.
  if (cp_model_.has_solution_hint() && solution_crush_.SolutionIsLoaded() &&
      !ConstraintIsFeasible(cp_model_, ct, solution_crush_.GetVarValues())) {
    LOG(FATAL) << "Hint infeasible for constraint #" << c << " : "
               << ct.ShortDebugString();
  }
#endif
}

absl::Span<const int> LazyConstraintVariableGraph::ConstraintsOfType(
    ConstraintProto::ConstraintCase type) {
  DCHECK_NE(type, ConstraintProto::CONSTRAINT_NOT_SET);
  DCHECK_GE(static_cast<int>(type), 0);
  DCHECK_LE(static_cast<int>(type), kLargestConstraintType);
  LazyUpdate();
  std::vector<int>& constraints_of_type = type_to_constraints_[type];
  if (type_constraints_dirty_[type]) {
    int new_size = 0;
    for (const int c : constraints_of_type) {
      if (constraint_to_type_[c] == type) {
        constraints_of_type[new_size++] = c;
      }
    }
    constraints_of_type.resize(new_size);
    gtl::STLSortAndRemoveDuplicates(&constraints_of_type);
    type_constraints_dirty_[type] = false;
  }
  return constraints_of_type;
}

// TODO(user): Also test var_to_constraints_ !!
bool PresolveContext::ConstraintVariableUsageIsConsistent() const {
  if (time_limit_->LimitReached()) return true;

  const int num_vars = working_model_->variables_size();
  std::vector<int> linear1_count(num_vars, 0);
  std::vector<std::vector<int>> expected_by_type(
      static_cast<int>(kLargestConstraintType) + 1);
  for (int c = 0; c < working_model_->constraints_size(); ++c) {
    const ConstraintProto& ct = working_model_->constraints(c);
    if (ct.constraint_case() != ConstraintProto::CONSTRAINT_NOT_SET) {
      expected_by_type[ct.constraint_case()].push_back(c);
    }
    if (graph_.ConstraintToVars(c) != UsedVariables(ct)) {
      LOG(INFO) << "Wrong variables usage for constraint: \n"
                << ProtobufDebugString(ct)
                << " old_size: " << graph_.ConstraintToVars(c).size();
      return false;
    }
    if (ct.constraint_case() == ConstraintProto::kLinear &&
        ct.linear().vars().size() == 1) {
      const int var = ct.linear().vars(0);
      linear1_count[var]++;
      if (graph_.ConstraintToLinear1Var(c) != var) {
        LOG(INFO) << "Wrong variables for linear1: \n"
                  << ProtobufDebugString(ct)
                  << " saved_var: " << graph_.ConstraintToLinear1Var(c);
        return false;
      }
    }
  }
  int num_in_objective = 0;
  for (int v = 0; v < num_vars; ++v) {
    if (linear1_count[v] != graph_.VarToNumLinear1(v)) {
      LOG(INFO) << "Variable " << v << " has wrong linear1 count!"
                << " stored: " << graph_.VarToNumLinear1(v)
                << " actual: " << linear1_count[v];
      return false;
    }
    if (graph_.VarToConstraints(v).contains(kObjectiveConstraint)) {
      ++num_in_objective;
      if (!objective_.Map().contains(v)) {
        LOG(INFO) << "Variable " << v
                  << " is marked as part of the objective but isn't.";
        return false;
      }
    }
  }
  if (num_in_objective != objective_.Map().size()) {
    LOG(INFO) << "Not all variables are marked as part of the objective";
    return false;
  }

  for (int t = 1; t <= static_cast<int>(kLargestConstraintType); ++t) {
    const auto type = static_cast<ConstraintProto::ConstraintCase>(t);
    if (ConstraintCaseName(type) == "kUnknown") continue;
    if (graph_.ConstraintsOfType(type) !=
        absl::MakeConstSpan(expected_by_type[t])) {
      LOG(INFO) << "Inconsistent cached constraints of type "
                << ConstraintCaseName(type);
      return false;
    }
  }

  if (graph_.AssumptionsAreRegistered()) {
    absl::flat_hash_set<int> assumption_vars;
    assumption_vars.reserve(working_model_->assumptions_size());
    for (const int ref : working_model_->assumptions()) {
      assumption_vars.insert(PositiveRef(ref));
    }
    for (int v = 0; v < num_vars; ++v) {
      const bool has_marker =
          graph_.VarToConstraints(v).contains(kAssumptionsConstraint);
      const bool in_assumptions = assumption_vars.contains(v);
      if (has_marker != in_assumptions) {
        LOG(INFO) << "Variable " << v
                  << " has inconsistent kAssumptionsConstraint marker (marker="
                  << has_marker << ", in_assumptions=" << in_assumptions
                  << ").";
        return false;
      }
    }
  }

  return true;
}

PresolveContext::PresolveContext(Model* model, CpModelProto* cp_model,
                                 CpModelProto* mapping,
                                 SolutionCrushProto* solution_crush_proto)
    : mapping_model_(mapping),
      lrat_proof_handler_(model->Mutable<LratProofHandler>()),
      shared_response_manager_(model->Mutable<SharedResponseManager>()),
      automaton_cache_(model->GetOrCreate<SharedAutomatonCache>()),
      logger_(model->GetOrCreate<SolverLogger>()),
      params_(*model->GetOrCreate<SatParameters>()),
      time_limit_(model->GetOrCreate<TimeLimit>()),
      random_(model->GetOrCreate<ModelRandomGenerator>()),
      working_model_(cp_model),
      canonicalization_(cp_model->GetArena()),
      solution_crush_(solution_crush_proto),
      graph_(cp_model, &solution_crush_, time_limit_),
      canonical_checker_(domains_.domains_ptr(),
                         MakeCanonicalCheckerOptions()) {
  for (const ConstraintProto& ct : working_model_->constraints()) {
    if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
      ++num_empty_constraints_;
    }
  }
}

void PresolveContext::ClearStats() {
  num_presolve_operations_ = 0;
  stats_by_rule_name_.clear();
}

int PresolveContext::NewIntVar(const Domain& domain) {
  DCHECK(!domain.IsEmpty());
  IntegerVariableProto* const var = working_model_->add_variables();
  FillDomainInProto(domain, var);
  CHECK_EQ(InitializeNewDomains(), kOk);
  return working_model_->variables_size() - 1;
}

int PresolveContext::NewIntVarWithDefinition(
    const Domain& domain, absl::Span<const std::pair<int, int64_t>> definition,
    bool append_constraint_to_mapping_model) {
  LinearConstraintProto new_linear;
  for (const auto [var, coeff] : definition) {
    new_linear.add_vars(var);
    new_linear.add_coeffs(coeff);
  }
  const std::optional<std::pair<int64_t, int64_t>> bounds =
      ComputeMinMaxActivityIfOverflowSafe(new_linear.vars(),
                                          new_linear.coeffs());
  if (domain.IsEmpty() || !bounds.has_value()) {
    UpdateRuleStats("TODO new_var_definition : possible overflow.");
    return -1;
  }
  LinearOverflowChecker checker;
  checker.sum_min = bounds->first;
  checker.sum_max = bounds->second;
  if (!checker.AddTerm(-1, domain.Min(), domain.Max())) {
    UpdateRuleStats("TODO new_var_definition : possible overflow.");
    return -1;
  }
  if (domain.Size() == 1) {
    UpdateRuleStats("TODO new_var_definition : use boolean equation");
  }

  const int new_var = NewIntVar(domain);

  // Create new linear constraint new_var = definition.
  new_linear.add_vars(new_var);
  new_linear.add_coeffs(-1);
  new_linear.add_domain(0);
  new_linear.add_domain(0);
  DCHECK(!PossibleIntegerOverflow(new_linear.vars(), new_linear.coeffs()));
  if (append_constraint_to_mapping_model) {
    *NewMappingConstraint(__FILE__, __LINE__)->mutable_linear() =
        std::move(new_linear);
  } else {
    AddConstraint([&new_linear](ConstraintProto* new_ct) {
      *new_ct->mutable_linear() = std::move(new_linear);
    });
  }

  solution_crush_.SetVarToLinearExpression(new_var, definition);
  return new_var;
}

int PresolveContext::NewBoolVar(absl::string_view source) {
  UpdateRuleStats(absl::StrCat("new_bool: ", source));
  return NewIntVar(Domain(0, 1));
}

int PresolveContext::NewBoolVarWithClause(absl::Span<const int> clause) {
  const int new_var = NewBoolVar("with clause");
  solution_crush_.SetVarToClause(new_var, clause);
  return new_var;
}

int PresolveContext::NewBoolVarWithConjunction(
    absl::Span<const int> conjunction) {
  const int new_var = NewBoolVar("with conjunction");
  solution_crush_.SetVarToConjunction(new_var, conjunction);
  return new_var;
}

int PresolveContext::GetTrueLiteral() {
  if (!true_literal_is_defined_) {
    true_literal_is_defined_ = true;
    true_literal_ = NewIntVar(Domain(1));
    solution_crush_.SetVarToConjunction(true_literal_, {});
  }
  return true_literal_;
}

int PresolveContext::GetFalseLiteral() { return NegatedRef(GetTrueLiteral()); }

int PresolveContext::AddEnforcedConstraint(
    absl::Span<const int> enforcement_literals,
    absl::FunctionRef<void(ConstraintProto*)> callback) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  tmp_set_literals_.clear();
  tmp_set_literals_.reserve(enforcement_literals.size());
  for (const int lit : enforcement_literals) {
    tmp_set_literals_.push_back(GetLiteralRepresentative(lit));
  }
  return AddConstraint([this, callback](ConstraintProto* new_ct) {
    new_ct->mutable_enforcement_literal()->Assign(tmp_set_literals_.begin(),
                                                  tmp_set_literals_.end());
    callback(new_ct);
  });
}

int PresolveContext::AddEnforcedConstraint(
    const ConstraintProto& ct,
    absl::FunctionRef<void(ConstraintProto*)> callback) {
  return AddEnforcedConstraint(ct.enforcement_literal(), callback);
}

// a => b.
void PresolveContext::AddImplication(int a, int b) {
  if (a == b) return;
  AddConstraint([a, b](ConstraintProto* new_ct) {
    new_ct->add_enforcement_literal(a);
    new_ct->mutable_bool_and()->add_literals(b);
  });
}

bool PresolveContext::AddNeverSeenBeforeImplication(int a, int b) {
  DCHECK_LT(PositiveRef(a), domains_.size());
  DCHECK_LT(PositiveRef(b), domains_.size());
  DCHECK(CanBeUsedAsLiteral(a));
  DCHECK(CanBeUsedAsLiteral(b));
  DCHECK_NE(a, NegatedRef(b));
  if (a == b) return false;
  const std::pair<int, int> key = std::min(
      std::make_pair(a, b), std::make_pair(NegatedRef(b), NegatedRef(a)));
  if (!added_implications_.insert(key).second) return false;
  AddImplication(a, b);
  return true;
}

// b => x in [lb, ub].
void PresolveContext::AddImplyInDomain(int b, int x, const Domain& domain) {
  const Domain restricted = domain.IntersectionWith(DomainOf(x));
  AddConstraint([b, x, &restricted](ConstraintProto* new_ct) {
    // Doing it like this seems to use slightly less memory.
    // TODO(user): Find the best way to create such small proto.
    new_ct->mutable_enforcement_literal()->resize(1, b);
    LinearConstraintProto* mutable_linear = new_ct->mutable_linear();
    mutable_linear->mutable_vars()->resize(1, x);
    mutable_linear->mutable_coeffs()->resize(1, 1);
    FillDomainInProto(restricted, mutable_linear);
  });
}

void PresolveContext::AddImplyInDomain(int b, const LinearExpressionProto& expr,
                                       const Domain& domain) {
  AddConstraint([b, &expr, &domain](ConstraintProto* new_ct) {
    new_ct->mutable_enforcement_literal()->resize(1, b);
    LinearConstraintProto* mutable_linear = new_ct->mutable_linear();
    FillDomainInProto(domain, mutable_linear);
    AddLinearExpressionToLinearConstraint(expr, 1, mutable_linear);
  });
}

bool PresolveContext::DomainIsEmpty(int var) const {
  return domains_.DomainIsEmpty(var);
}

bool PresolveContext::IsFixed(int ref) const { return domains_.IsFixed(ref); }

bool PresolveContext::CanBeUsedAsLiteral(int ref) const {
  return domains_.CanBeUsedAsLiteral(ref);
}

bool PresolveContext::LiteralIsTrue(int lit) const {
  return domains_.LiteralIsTrue(lit);
}

bool PresolveContext::LiteralIsFalse(int lit) const {
  return domains_.LiteralIsFalse(lit);
}

int64_t PresolveContext::MinOf(int var) const { return domains_.MinOf(var); }

int64_t PresolveContext::MaxOf(int var) const { return domains_.MaxOf(var); }

int64_t PresolveContext::FixedValue(int var) const {
  return domains_.FixedValue(var);
}

int64_t PresolveContext::MinOf(const LinearExpressionProto& expr) const {
  int64_t result = expr.offset();
  for (int i = 0; i < expr.vars_size(); ++i) {
    const int64_t coeff = expr.coeffs(i);
    if (coeff > 0) {
      result += coeff * MinOf(expr.vars(i));
    } else {
      result += coeff * MaxOf(expr.vars(i));
    }
  }
  return result;
}

int64_t PresolveContext::MaxOf(const LinearExpressionProto& expr) const {
  int64_t result = expr.offset();
  for (int i = 0; i < expr.vars_size(); ++i) {
    const int64_t coeff = expr.coeffs(i);
    if (coeff > 0) {
      result += coeff * MaxOf(expr.vars(i));
    } else {
      result += coeff * MinOf(expr.vars(i));
    }
  }
  return result;
}

bool PresolveContext::IsFixed(const LinearExpressionProto& expr) const {
  for (int i = 0; i < expr.vars_size(); ++i) {
    if (expr.coeffs(i) != 0 && !IsFixed(expr.vars(i))) return false;
  }
  return true;
}

int64_t PresolveContext::FixedValue(const LinearExpressionProto& expr) const {
  int64_t result = expr.offset();
  for (int i = 0; i < expr.vars_size(); ++i) {
    if (expr.coeffs(i) == 0) continue;
    result += expr.coeffs(i) * FixedValue(expr.vars(i));
  }
  return result;
}

Domain PresolveContext::DomainSuperSetOf(
    const LinearExpressionProto& expr) const {
  Domain result(expr.offset());
  for (int i = 0; i < expr.vars_size(); ++i) {
    result = result
                 .AdditionWith(
                     DomainOf(expr.vars(i)).MultiplicationBy(expr.coeffs(i)))
                 .RelaxIfTooComplex();
  }
  return result;
}

bool PresolveContext::ExpressionIsAffineBoolean(
    const LinearExpressionProto& expr) const {
  if (expr.vars().size() != 1) return false;
  return CanBeUsedAsLiteral(expr.vars(0));
}

int PresolveContext::LiteralForExpressionMax(
    const LinearExpressionProto& expr) const {
  const int var = expr.vars(0);
  return expr.coeffs(0) > 0 ? var : NegatedRef(var);
}

bool PresolveContext::ExpressionIsALiteral(const LinearExpressionProto& expr,
                                           int* literal) const {
  if (expr.vars_size() != 1) return false;
  const int var = expr.vars(0);
  if (MinOf(var) < 0 || MaxOf(var) > 1) return false;

  if (expr.offset() == 0 && expr.coeffs(0) == 1) {
    if (literal != nullptr) *literal = var;
    return true;
  }
  if (expr.offset() == 1 && expr.coeffs(0) == -1) {
    if (literal != nullptr) *literal = NegatedRef(var);
    return true;
  }
  return false;
}

// Note that we only support converted intervals.
bool PresolveContext::IntervalIsConstant(int ct_ref) const {
  const ConstraintProto& proto = working_model_->constraints(ct_ref);
  if (!proto.enforcement_literal().empty()) return false;
  if (!IsFixed(proto.interval().start())) return false;
  if (!IsFixed(proto.interval().size())) return false;
  if (!IsFixed(proto.interval().end())) return false;
  return true;
}

std::string PresolveContext::IntervalDebugString(int ct_ref) const {
  if (IntervalIsConstant(ct_ref)) {
    return absl::StrCat("interval_", ct_ref, "(", StartMin(ct_ref), "..",
                        EndMax(ct_ref), ")");
  } else if (ConstraintIsOptional(ct_ref)) {
    const int literal =
        working_model_->constraints(ct_ref).enforcement_literal(0);
    if (SizeMin(ct_ref) == SizeMax(ct_ref)) {
      return absl::StrCat("interval_", ct_ref, "(lit=", literal, ", ",
                          StartMin(ct_ref), " --(", SizeMin(ct_ref), ")--> ",
                          EndMax(ct_ref), ")");
    } else {
      return absl::StrCat("interval_", ct_ref, "(lit=", literal, ", ",
                          StartMin(ct_ref), " --(", SizeMin(ct_ref), "..",
                          SizeMax(ct_ref), ")--> ", EndMax(ct_ref), ")");
    }
  } else if (SizeMin(ct_ref) == SizeMax(ct_ref)) {
    return absl::StrCat("interval_", ct_ref, "(", StartMin(ct_ref), " --(",
                        SizeMin(ct_ref), ")--> ", EndMax(ct_ref), ")");
  } else {
    return absl::StrCat("interval_", ct_ref, "(", StartMin(ct_ref), " --(",
                        SizeMin(ct_ref), "..", SizeMax(ct_ref), ")--> ",
                        EndMax(ct_ref), ")");
  }
}

int64_t PresolveContext::StartMin(int ct_ref) const {
  const IntervalConstraintProto& interval =
      working_model_->constraints(ct_ref).interval();
  return MinOf(interval.start());
}

int64_t PresolveContext::StartMax(int ct_ref) const {
  const IntervalConstraintProto& interval =
      working_model_->constraints(ct_ref).interval();
  return MaxOf(interval.start());
}

int64_t PresolveContext::EndMin(int ct_ref) const {
  const IntervalConstraintProto& interval =
      working_model_->constraints(ct_ref).interval();
  return MinOf(interval.end());
}

int64_t PresolveContext::EndMax(int ct_ref) const {
  const IntervalConstraintProto& interval =
      working_model_->constraints(ct_ref).interval();
  return MaxOf(interval.end());
}

int64_t PresolveContext::SizeMin(int ct_ref) const {
  const IntervalConstraintProto& interval =
      working_model_->constraints(ct_ref).interval();
  return MinOf(interval.size());
}

int64_t PresolveContext::SizeMax(int ct_ref) const {
  const IntervalConstraintProto& interval =
      working_model_->constraints(ct_ref).interval();
  return MaxOf(interval.size());
}

// Tricky: If this variable is equivalent to another one (but not the
// representative) and appears in just one constraint, then this constraint must
// be the affine defining one. And in this case the code using this function
// should do the proper stuff.
bool PresolveContext::VariableIsUnique(int ref) const {
  const int var = PositiveRef(ref);
  return graph_.VarToConstraints(var).size() == 1;
}

bool PresolveContext::VariableIsUniqueAndRemovable(int ref) const {
  return !params_.keep_all_feasible_solutions_in_presolve() &&
         VariableIsUnique(ref);
}

bool PresolveContext::VariableWithCostIsUnique(int ref) const {
  const int var = PositiveRef(ref);
  return graph_.VarToConstraints(var).size() == 2 &&
         graph_.VarToConstraints(var).contains(kObjectiveConstraint);
}

// Tricky: Same remark as for VariableIsUniqueAndRemovable().
//
// Also if the objective domain is constraining, we can't have a preferred
// direction, so we cannot easily remove such variable.
bool PresolveContext::VariableWithCostIsUniqueAndRemovable(int ref) const {
  const int var = PositiveRef(ref);
  return !params_.keep_all_feasible_solutions_in_presolve() &&
         !objective_.DomainIsConstraining() && VariableWithCostIsUnique(var);
}

// Here, even if the variable is equivalent to others, if its affine defining
// constraints were removed, then it is not needed anymore.
bool PresolveContext::VariableIsNotUsedAnymore(int ref) const {
  return graph_.VarToConstraints(PositiveRef(ref)).empty();
}

void PresolveContext::MarkVariableAsRemoved(int var) {
  DCHECK_GE(var, 0);
  graph_.MarkVariableAsRemoved(var);
}

bool PresolveContext::VariableIsOnlyUsedInEncodingAndMaybeInObjective(
    int var) const {
  CHECK_GE(var, 0);
  if (graph_.VarToNumLinear1(var) == 0) return false;
  return graph_.VarToNumLinear1(var) == graph_.VarToConstraints(var).size() ||
         (graph_.VarToConstraints(var).contains(kObjectiveConstraint) &&
          graph_.VarToNumLinear1(var) + 1 ==
              graph_.VarToConstraints(var).size());
}

bool PresolveContext::VariableIsOnlyUsedInLinear1AndOneExtraConstraint(
    int var) const {
  if (graph_.VarToNumLinear1(var) == 0) return false;
  CHECK_GE(var, 0);
  return graph_.VarToNumLinear1(var) + 1 == graph_.VarToConstraints(var).size();
}

bool PresolveContext::VarCanTakeValue(int var, int64_t value) const {
  DCHECK_GE(var, 0);
  if (!CanonicalizeEncoding(&var, &value)) return false;
  return domains_.DomainOf(var).Contains(value);
}

bool PresolveContext::DomainContains(const LinearExpressionProto& expr,
                                     int64_t value) const {
  CHECK_LE(expr.vars_size(), 1);
  if (IsFixed(expr)) {
    return FixedValue(expr) == value;
  }
  if (value > MaxOf(expr)) return false;
  if (value < MinOf(expr)) return false;

  // We assume expression is validated for overflow initially, and the code
  // below should be overflow safe.
  if ((value - expr.offset()) % expr.coeffs(0) != 0) return false;
  return DomainOf(expr.vars(0))
      .Contains((value - expr.offset()) / expr.coeffs(0));
}

FeasibilityStatus PresolveContext::IntersectDomainWith(int var,
                                                       const Domain& domain,
                                                       bool* domain_modified) {
  if (!domains_.IntersectDomain(var, domain)) {
    return kOk;
  }

  if (domain_modified != nullptr) {
    *domain_modified = true;
  }
  if (domains_.DomainIsEmpty(var)) {
    return NotifyUnsat(
        absl::StrCat("var #", var, " has empty domain after intersecting with ",
                     domain.ToString()));
  }

  solution_crush_.SetOrUpdateVarToDomain(var, domains_.DomainOf(var));

  // Propagate the domain of the representative right away.
  // Note that the recursive call should only be one level deep.
  const AffineRelation::Relation r = GetAffineRelation(var);
  if (r.representative == var) return kOk;
  return IntersectDomainWith(r.representative,
                             DomainOf(var)
                                 .AdditionWith(Domain(-r.offset))
                                 .InverseMultiplicationBy(r.coeff),
                             /*domain_modified=*/nullptr);
}

FeasibilityStatus PresolveContext::IntersectDomainWith(
    const LinearExpressionProto& expr, const Domain& domain,
    bool* domain_modified) {
  if (expr.vars().empty()) {
    if (domain.Contains(expr.offset())) {
      return kOk;
    } else {
      return NotifyUnsat(absl::StrCat(
          ProtobufShortDebugString(expr),
          " has empty domain after intersecting with ", domain.ToString()));
    }
  }
  if (expr.vars().size() == 1) {  // Affine
    return IntersectDomainWith(expr.vars(0),
                               domain.AdditionWith(Domain(-expr.offset()))
                                   .InverseMultiplicationBy(expr.coeffs(0)),
                               domain_modified);
  }

  // We don't do anything for longer expressions for now.
  return kOk;
}

[[nodiscard]] bool PresolveContext::IntersectionOfAffineExprsIsNotEmpty(
    const LinearExpressionProto& a, const LinearExpressionProto& b) {
  const Domain a_var_domain =
      a.vars_size() == 1 ? DomainOf(a.vars(0)) : Domain(0);
  const Domain b_var_domain =
      b.vars_size() == 1 ? DomainOf(b.vars(0)) : Domain(0);
  const int64_t a_coeff = a.vars_size() == 1 ? a.coeffs(0) : 0;
  const int64_t b_coeff = b.vars_size() == 1 ? b.coeffs(0) : 0;
  return DiophantineEquationOfSizeTwoHasSolutionInDomain(
      a_var_domain, a_coeff, b_var_domain, -b_coeff, -a.offset() + b.offset());
}

FeasibilityStatus PresolveContext::SetLiteralToFalse(int lit) {
  const int var = PositiveRef(lit);
  const int64_t value = RefIsPositive(lit) ? 0 : 1;
  return IntersectDomainWith(var, Domain(value));
}

FeasibilityStatus PresolveContext::SetLiteralToTrue(int lit) {
  return SetLiteralToFalse(NegatedRef(lit));
}

bool PresolveContext::ConstraintIsInactive(int index) const {
  const ConstraintProto& ct = working_model_->constraints(index);
  if (ct.constraint_case() ==
      ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET) {
    return true;
  }
  for (const int literal : ct.enforcement_literal()) {
    if (LiteralIsFalse(literal)) return true;
  }
  return false;
}

FeasibilityStatus PresolveContext::MarkConstraintAsFalse(
    ConstraintProto* ct, std::string_view reason) {
  DCHECK(!reason.empty());
  if (!HasEnforcementLiteral(*ct)) {
    return NotifyUnsat(reason);
  }
  // Change the constraint to a bool_or.
  ct->mutable_bool_or()->clear_literals();
  for (const int lit : ct->enforcement_literal()) {
    ct->mutable_bool_or()->add_literals(NegatedRef(lit));
  }
  ct->clear_enforcement_literal();
  UpdateRuleStats(reason);
  return FeasibilityStatus(CanonicalizeConstraint(ct));
}

bool PresolveContext::VariableIsActiveRepresentative(int ref) const {
  const int v = ref >= 0 ? ref : -ref - 1;
  if (domains_.DomainOf(v).IsFixed()) return true;
  if (VariableWasRemoved(v) || !domains_.VariableIsAffineRepresentative(v)) {
    LOG(ERROR) << "Non-representative variable " << v << " ("
               << AffineRelationDebugString(v) << ")";
    return false;
  }
  return true;
}

bool PresolveContext::ConstraintVariablesAreActiveRepresentatives(
    const ConstraintProto& ct) const {
  const auto check_refs = [this](absl::Span<const int> refs,
                                 bool forbid_removed_vars = true) {
    for (const int ref : refs) {
      const int v = ref >= 0 ? ref : -ref - 1;
      DCHECK_LT(v, domains_.size());
      if (!domains_.DomainOf(v).IsFixed() &&
          ((forbid_removed_vars && VariableWasRemoved(v)) ||
           !domains_.VariableIsAffineRepresentative(v))) {
        LOG(ERROR) << "Non-representative variable " << v << " ("
                   << AffineRelationDebugString(v) << ")";
        return false;
      }
    }
    return true;
  };
  if (!check_refs(ct.enforcement_literal())) return false;
  switch (ct.constraint_case()) {
    case ConstraintProto::CONSTRAINT_NOT_SET:
      return true;
    case ConstraintProto::kBoolOr:
      return check_refs(ct.bool_or().literals());
    case ConstraintProto::kBoolAnd:
      return check_refs(ct.bool_and().literals());
    case ConstraintProto::kAtMostOne:
      return check_refs(ct.at_most_one().literals());
    case ConstraintProto::kExactlyOne:
      return check_refs(ct.exactly_one().literals());
    case ConstraintProto::kLinear:
      return check_refs(ct.linear().vars());
    default:
      break;
  }
  GetReferencesUsedByConstraint(ct, &debug_tmp_vars_, &debug_tmp_lits_);
  for (const int ref : debug_tmp_vars_) {
    if (!VariableIsActiveRepresentative(ref)) return false;
  }
  for (const int lit : debug_tmp_lits_) {
    if (!VariableIsActiveRepresentative(lit)) return false;
  }
  if (ct.constraint_case() == ConstraintProto::kRoutes &&
      !ct.routes().dimensions().empty()) {
    // Dimension expressions are not tracked in VarToConstraints, so a
    // dimension variable may already be marked removed (it is cleared during
    // final compaction / mini-model extraction). Non-fixed variables must still
    // be affine representatives.
    for (const RoutesConstraintProto::NodeExpressions& node_exprs :
         ct.routes().dimensions()) {
      for (const LinearExpressionProto& expr : node_exprs.exprs()) {
        if (!check_refs(expr.vars(), /*forbid_removed_vars=*/false)) {
          return false;
        }
      }
    }
  }
  return true;
}

bool PresolveContext::LinearConstraintDoesNotOverflow(
    const ConstraintProto& ct) const {
  if (ct.constraint_case() != ConstraintProto::kLinear) return true;
  const LinearConstraintProto& lin = ct.linear();
  if (absl::c_any_of(lin.vars(),
                     [this](int var) { return domains_.DomainIsEmpty(var); })) {
    return true;
  }
  if (PossibleIntegerOverflow(lin.vars(), lin.coeffs())) {
    LOG(ERROR) << "Possible integer overflow in linear constraint: " << ct;
    return false;
  }
  return true;
}

void PresolveContext::ModifyConstraint(
    int c, absl::FunctionRef<void(ConstraintProto*)> callback) {
  DCHECK_GE(c, 0);
  DCHECK_LT(c, NumConstraints());
  DCHECK_NE(c, canonicalization_.detached_constraint_index);
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);

  const bool was_empty =
      Constraint(c).constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET;
  canonicalization_.active_modified_constraint_index = c;
  callback(working_model_->mutable_constraints(c));
  canonicalization_.active_modified_constraint_index = -1;
  const bool is_empty =
      Constraint(c).constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET;
  num_empty_constraints_ +=
      static_cast<int>(is_empty) - static_cast<int>(was_empty);

  DCHECK(ConstraintVariablesAreActiveRepresentatives(Constraint(c)));
  DCHECK(LinearConstraintDoesNotOverflow(Constraint(c)));
  MarkConstraintForCanonicalization(c);
}

void PresolveContext::ReplaceConstraint(int c, const ConstraintProto& ct) {
  ModifyConstraint(c, [&ct](ConstraintProto* dst) {
    DCHECK_NE(&ct, dst);
    // We could simply do `*dst = ct;` but the current proto implementation will
    // not re-use the same memory location when replacing a linear constraint
    // with another in this case. So we special-case linear and bool_or
    // constraints.
    if (dst->constraint_case() != ct.constraint_case() ||
        (ct.constraint_case() != ConstraintProto::kBoolOr &&
         ct.constraint_case() != ConstraintProto::kLinear)) {
      *dst = ct;
      return;
    }
    if (dst->name() != ct.name()) {
      dst->set_name(ct.name());
    }
    *dst->mutable_enforcement_literal() = ct.enforcement_literal();
    if (ct.constraint_case() == ConstraintProto::kBoolOr) {
      *dst->mutable_bool_or()->mutable_literals() = ct.bool_or().literals();
    } else {
      *dst->mutable_linear() = ct.linear();
    }
  });
}

void PresolveContext::SwapConstraints(int c1, int c2) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  if (c1 == c2) return;
  MutableConstraintInternal(c1)->Swap(MutableConstraintInternal(c2));
  MarkConstraintForCanonicalization(c1);
  MarkConstraintForCanonicalization(c2);
}

void PresolveContext::SetLinearDomain(int c, const Domain& domain) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  DCHECK_EQ(Constraint(c).constraint_case(), ConstraintProto::kLinear);
  DCHECK(!domain.IsEmpty());
  FillDomainInProto(domain, MutableConstraintInternal(c)->mutable_linear());
}

void PresolveContext::SetTypeAndBoolArgument(
    int c, ConstraintProto::ConstraintCase type,
    absl::Span<const int> literals) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  // Copy first, in case `literals` aliases the body of `c`.
  tmp_set_literals_.assign(literals.begin(), literals.end());
  ModifyConstraint(c, [this, type](ConstraintProto* ct) {
    BoolArgumentProto* arg = nullptr;
    switch (type) {
      case ConstraintProto::kBoolOr:
        arg = ct->mutable_bool_or();
        break;
      case ConstraintProto::kBoolAnd:
        arg = ct->mutable_bool_and();
        break;
      case ConstraintProto::kAtMostOne:
        arg = ct->mutable_at_most_one();
        break;
      case ConstraintProto::kExactlyOne:
        arg = ct->mutable_exactly_one();
        break;
      default:
        LOG(FATAL) << "Unsupported constraint type: " << type;
    }
    arg->mutable_literals()->Assign(tmp_set_literals_.begin(),
                                    tmp_set_literals_.end());
  });
}

void PresolveContext::SetEnforcementLiterals(int c,
                                             absl::Span<const int> literals) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  if (absl::MakeSpan(Constraint(c).enforcement_literal()) == literals) return;
  // Copy first, in case `literals` aliases the enforcement of `c`.
  tmp_set_literals_.assign(literals.begin(), literals.end());
  ModifyConstraint(c, [this](ConstraintProto* mutable_ct) {
    mutable_ct->mutable_enforcement_literal()->Assign(tmp_set_literals_.begin(),
                                                      tmp_set_literals_.end());
  });
}

FeasibilityStatus PresolveContext::MarkConstraintAsFalse(
    int c, std::string_view reason) {
  DCHECK(!reason.empty());
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  const ConstraintProto& ct = Constraint(c);
  if (!HasEnforcementLiteral(ct)) {
    return NotifyUnsat(reason);
  }
  tmp_set_literals_.clear();
  for (const int lit : ct.enforcement_literal()) {
    tmp_set_literals_.push_back(NegatedRef(lit));
  }
  {
    ConstraintProto* mutable_ct = MutableConstraintInternal(c);
    if (mutable_ct->constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
      --num_empty_constraints_;
    }
    mutable_ct->mutable_bool_or()->mutable_literals()->Assign(
        tmp_set_literals_.begin(), tmp_set_literals_.end());
    mutable_ct->clear_enforcement_literal();
  }
  UpdateRuleStats(reason);
  return FeasibilityStatus(CanonicalizeModifiedConstraint(c));
}

bool PresolveContext::ConstraintIsOptional(int ct_ref) const {
  const ConstraintProto& ct = working_model_->constraints(ct_ref);
  bool contains_one_free_literal = false;
  for (const int literal : ct.enforcement_literal()) {
    if (LiteralIsFalse(literal)) return false;
    if (!LiteralIsTrue(literal)) contains_one_free_literal = true;
  }
  return contains_one_free_literal;
}

void PresolveContext::UpdateRuleStats(std::string_view name, int num_times) {
  DCHECK(!name.empty());

  // Hack: we don't want to count TODO rules as this is used to decide if
  // we loop again.
  const bool is_todo = name.size() >= 4 && name.substr(0, 4) == "TODO";
  if (!is_todo) num_presolve_operations_ += num_times;

  if (logger_->LoggingIsEnabled()) {
    if (VLOG_IS_ON(1)) {
      int level = is_todo ? 3 : 2;
      if (std::abs(num_presolve_operations_ -
                   params_.debug_max_num_presolve_operations()) <= 100) {
        level = 1;
      }
      VLOG(level) << num_presolve_operations_ << " : " << name;
    }

    stats_by_rule_name_[name] += num_times;
  }
}

bool PresolveContext::HasUnusedAffineVariable() const {
  if (params_.keep_all_feasible_solutions_in_presolve()) return false;

  // We can leave non-optimal stuff around if we reach the time limit.
  if (time_limit_->LimitReached()) return false;

  for (int var = 0; var < working_model_->variables_size(); ++var) {
    if (VariableIsNotUsedAnymore(var)) continue;
    if (IsFixed(var)) continue;
    const auto& constraints = VarToConstraints(var);
    if (constraints.size() == 1 &&
        constraints.contains(kAffineRelationConstraint) &&
        GetAffineRelation(var).representative != var) {
      return true;
    }
  }
  return false;
}

// If a Boolean variable (one with domain [0, 1]) appears in this affine
// equivalence class, then we want its representative to be Boolean. Note that
// this is always possible because a Boolean variable can never be equal to a
// multiple of another if std::abs(coeff) is greater than 1 and if it is not
// fixed to zero. This is important because it allows simply using the same
// representative for any referenced literals.
bool PresolveContext::AddRelation(int x, int y, int64_t c, int64_t o,
                                  AffineRelation* repo) {
  const int rep_x = repo->Get(x).representative;
  const int rep_y = repo->Get(y).representative;
  const auto record_invalidated_representatives = [&](bool added) {
    if (added && repo == &domains_.MutableAffineRelations()) {
      if (repo->Get(rep_x).representative != rep_x) {
        domains_.MarkInvalidatingCanonicality(rep_x);
      }
      if (repo->Get(rep_y).representative != rep_y) {
        domains_.MarkInvalidatingCanonicality(rep_y);
      }
    }
    return added;
  };

  // When the coefficient is larger than one, then if later one variable becomes
  // Boolean, it must be the representative.
  if (std::abs(c) != 1) {
    return record_invalidated_representatives(repo->TryAdd(x, y, c, o));
  }

  CHECK(!graph_.VariableWasRemoved(x));
  CHECK(!graph_.VariableWasRemoved(y));

  // To avoid integer overflow, we always want to use the representative with
  // the smallest domain magnitude. Otherwise we might express a variable in say
  // [0, 3] as ([x, x + 3] - x) for an arbitrary large x, and substituting
  // something like this in a linear expression could break our overflow
  // precondition.
  //
  // Note that if either rep_x or rep_y can be used as a literal, then it will
  // also be the variable with the smallest domain magnitude (1 or 0 if fixed).
  const int64_t m_x = std::max(std::abs(MinOf(rep_x)), std::abs(MaxOf(rep_x)));
  const int64_t m_y = std::max(std::abs(MinOf(rep_y)), std::abs(MaxOf(rep_y)));
  bool allow_rep_x = m_x < m_y;
  bool allow_rep_y = m_y < m_x;
  if (m_x == m_y) {
    // If both magnitudes are the same, we prefer a positive domain.
    // This is important so we don't use [-1, 0] as a representative for [0, 1].
    allow_rep_x = MinOf(rep_x) >= MinOf(rep_y);
    allow_rep_y = MinOf(rep_y) >= MinOf(rep_x);
  }
  if (allow_rep_x && allow_rep_y) {
    // If both representatives are okay, we force the choice to the variable
    // with lower index. This is needed because we have two "equivalence"
    // relations, and we want the same representative in both.
    if (rep_x < rep_y) {
      allow_rep_y = false;
    } else {
      allow_rep_x = false;
    }
  }
  return record_invalidated_representatives(
      repo->TryAdd(x, y, c, o, allow_rep_x, allow_rep_y));
}

FeasibilityStatus PresolveContext::PropagateAffineRelation(int var) {
  DCHECK_GE(var, 0);
  const AffineRelation::Relation r = GetAffineRelation(var);
  if (r.representative == var) return kOk;
  return PropagateAffineRelation(var, r.representative, r.coeff, r.offset);
}

FeasibilityStatus PresolveContext::PropagateAffineRelation(int var, int rep,
                                                           int64_t coeff,
                                                           int64_t offset) {
  DCHECK_GE(var, 0);
  DCHECK_GE(rep, 0);
  DCHECK(!DomainIsEmpty(var));
  DCHECK(!DomainIsEmpty(rep));

  // Propagate domains both ways.
  // var = coeff * rep + offset
  if (IntersectDomainWith(rep, DomainOf(var)
                                   .AdditionWith(Domain(-offset))
                                   .InverseMultiplicationBy(coeff))
          .unsat()) {
    return kUnsat;
  }
  if (IntersectDomainWith(
          var,
          DomainOf(rep).MultiplicationBy(coeff).AdditionWith(Domain(offset)))
          .unsat()) {
    return kUnsat;
  }

  return kOk;
}

void PresolveContext::RemoveAllVariablesFromAffineRelationConstraint() {
  graph_.RemoveAllVariablesFromAffineRelationConstraint();
}

void PresolveContext::AddAffineRelationConstraint(
    int var, const AffineRelation::Relation& r) {
  DCHECK_GE(var, 0);
  DCHECK_NE(var, r.representative);
  DCHECK(!PossibleIntegerOverflow({var, r.representative},
                                  {int64_t{1}, -r.coeff}));
  // Flush any pending newly added constraints and
  // `vars_invalidating_canonicality_` before appending below and resizing
  // `constraints_to_canonicalize`.
  PropagateDirtyStateToConstraints();

  int v0 = var;
  int64_t c0 = 1;
  int v1 = r.representative;
  int64_t c1 = -r.coeff;
  int64_t rhs = r.offset;
  if (v0 > v1) {
    std::swap(v0, v1);
    std::swap(c0, c1);
  }
  if (c0 < 0) {
    c0 = -c0;
    c1 = -c1;
    rhs = -rhs;
  }
  ConstraintProto* ct = working_model_->add_constraints();
  auto* arg = ct->mutable_linear();
  arg->add_vars(v0);
  arg->add_coeffs(c0);
  arg->add_vars(v1);
  arg->add_coeffs(c1);
  arg->add_domain(rhs);
  arg->add_domain(rhs);

  // Leave this constraint unmarked in `constraints_to_canonicalize`: it is
  // already in canonical kLinear form, and `affine_relations_` is still active
  // for subsequent search_strategy / objective / postsolve mapping steps (so
  // canonicalizing it would substitute `var` back to `r.representative` and
  // delete it).
  canonicalization_.constraints_to_canonicalize.Resize(NumConstraints());
}

void PresolveContext::RemoveNonRepresentativeAffineVariableIfUnused(int var) {
  if (!VariableIsUnique(var)) {
    return;
  }
  const AffineRelation::Relation r = GetAffineRelation(var);
  if (var == r.representative) {
    return;
  }
  DCHECK(VarToConstraints(var).contains(kAffineRelationConstraint));
  DCHECK(!VariableIsNotUsedAnymore(r.representative));
  DCHECK(!PossibleIntegerOverflow({var, r.representative},
                                  {int64_t{1}, -r.coeff}));
  // Add relation with current representative to the mapping model.
  ConstraintProto* ct = NewMappingConstraint(__FILE__, __LINE__);
  auto* arg = ct->mutable_linear();
  arg->add_vars(var);
  arg->add_coeffs(1);
  arg->add_vars(r.representative);
  arg->add_coeffs(-r.coeff);
  arg->add_domain(r.offset);
  arg->add_domain(r.offset);
  RemoveVariableFromAffineRelation(var);
}

// We only call that for a non-representative variable that is only used in
// the kAffineRelationConstraint. Such a variable can be ignored and should
// never be seen again in the presolve.
void PresolveContext::RemoveVariableFromAffineRelation(int var) {
  const int rep = GetAffineRelation(var).representative;

  CHECK_GE(var, 0);
  CHECK_NE(var, rep);
  CHECK_EQ(graph_.VarToConstraints(var).size(), 1);
  CHECK(graph_.VarToConstraints(var).contains(kAffineRelationConstraint));
  CHECK(graph_.VarToConstraints(rep).contains(kAffineRelationConstraint));

  graph_.RemoveFromAffineRelation(var);
  domains_.MutableAffineRelations().IgnoreFromClassSize(var);

  // We shouldn't reuse this variable again!
  graph_.MarkVariableAsRemoved(var);

  // If the representative is left alone, we can remove it from the special
  // affine relation constraint too.
  if (domains_.AffineRelations().ClassSize(rep) == 1) {
    graph_.RemoveFromAffineRelation(rep);
  }

  if (VLOG_IS_ON(2)) {
    LOG(INFO) << "Removing affine relation: " << AffineRelationDebugString(var);
  }
}

void PresolveContext::CanonicalizeVariable(int var) {
  DCHECK_GE(var, 0);
  const int rep = GetAffineRelation(var).representative;
  const int64_t min = MinOf(rep);
  if (min == 0 || IsFixed(rep)) return;  // Nothing to do.

  const int new_var = NewIntVar(DomainOf(rep).AdditionWith(Domain(-min)));
  CHECK_EQ(
      StoreAffineRelation(rep, new_var, 1, min, /*debug_no_recursion=*/true),
      kOk);
  UpdateRuleStats("variables: canonicalize domain");
}

bool ScaleFloatingPointObjective(const SatParameters& params,
                                 SolverLogger* logger, CpModelProto* proto) {
  DCHECK(proto->has_floating_point_objective());
  DCHECK(!proto->has_objective());
  const auto& objective = proto->floating_point_objective();
  std::vector<std::pair<int, double>> terms;
  for (int i = 0; i < objective.vars_size(); ++i) {
    DCHECK_GE(objective.vars(i), 0);
    terms.push_back({objective.vars(i), objective.coeffs(i)});
  }
  const double offset = objective.offset();
  const bool maximize = objective.maximize();
  proto->clear_floating_point_objective();

  return ScaleAndSetObjective(params, terms, offset, maximize, proto, logger);
}

bool PresolveContext::ScaleFloatingPointObjective() {
  DCHECK(working_model_->has_floating_point_objective());
  WriteVariableDomainsToProto();

  if (mapping_model_ != nullptr) {
    FloatObjectiveProto* mapping_float_objective =
        mapping_model_->mutable_floating_point_objective();
    const FloatObjectiveProto& working_model_float_objective =
        working_model_->floating_point_objective();
    *mapping_float_objective = working_model_float_objective;
    for (int i = 0; i < working_model_float_objective.vars_size(); ++i) {
      const int var = working_model_float_objective.vars(i);
      mapping_float_objective->add_domain_mins(MinOf(var));
      mapping_float_objective->add_domain_maxs(MaxOf(var));
    }
  }

  if (!::operations_research::sat::ScaleFloatingPointObjective(
          params_, logger_, working_model_)) {
    return false;
  }

  // At this point, we didn't create any new variables, so the integer
  // objective is in terms of the original problem variables. We save it so
  // that we can expose to the user what exact objective we are actually
  // optimizing.
  //
  // Tricky: Note that our initial copy might have tightened the domains
  // of some variables already, so variables fixed to zero that were present
  // in the floating point objective might not even appear here. This needs
  // to be taken into account when computing the true objective lower bound.
  if (mapping_model_ != nullptr) {
    *mapping_model_->mutable_objective() = working_model_->objective();
  }
  return true;
}

FeasibilityStatus PresolveContext::CanonicalizeAffineVariable(int var,
                                                              int64_t coeff,
                                                              int64_t mod,
                                                              int64_t rhs) {
  DCHECK_GE(var, 0);
  CHECK_NE(mod, 0);
  CHECK_NE(coeff, 0);

  const int64_t gcd = std::gcd(coeff, mod);
  if (gcd != 1) {
    if (rhs % gcd != 0) {
      return NotifyUnsat(
          absl::StrCat("Infeasible ", coeff, " * X = ", rhs, " % ", mod));
    }
    coeff /= gcd;
    mod /= gcd;
    rhs /= gcd;
  }

  // We just abort in this case as there is no point introducing a new variable.
  if (std::abs(mod) == 1) return kOk;

  // From var * coeff % mod = rhs
  // We have var = mod * X + offset.
  const int64_t offset = ProductWithModularInverse(coeff, mod, rhs);

  // Let's create a new integer variable and add the affine relation.
  const Domain new_domain =
      DomainOf(var).AdditionWith(Domain(-offset)).InverseMultiplicationBy(mod);
  if (new_domain.IsEmpty()) {
    return NotifyUnsat("Empty domain in CanonicalizeAffineVariable()");
  }
  if (new_domain.IsFixed()) {
    UpdateRuleStats("variables: fixed value due to affine relation");
    return IntersectDomainWith(
        var, new_domain.ContinuousMultiplicationBy(mod).AdditionWith(
                 Domain(offset)));
  }

  // We make sure the new variable has a domain starting at zero to minimize
  // future overflow issues. If it ends up Boolean, it is also nice to be able
  // to use it as such.
  //
  // A potential problem with this is that it messes up the natural variable
  // order chosen by the modeler. We try to correct that when mapping variables
  // at the end of the presolve.
  const int64_t min_value = new_domain.Min();
  const int new_var = NewIntVar(new_domain.AdditionWith(Domain(-min_value)));
  if (!working_model_->variables(var).name().empty()) {
    working_model_->mutable_variables(new_var)->set_name(
        working_model_->variables(var).name());
  }
  CHECK_EQ(StoreAffineRelation(var, new_var, mod, offset + mod * min_value,
                               /*debug_no_recursion=*/true),
           kOk);
  UpdateRuleStats("variables: canonicalize affine domain");
  return kOk;
}

bool PresolveContext::DomainBoundsCanBeAffineCanonicalized(int64_t min_val,
                                                           int64_t max_val) {
  if (min_val > max_val) return false;
  LinearOverflowChecker checker;
  return checker.AddTerm(1, min_val, max_val) &&
         checker.AddTerm(-1, 0, max_val - min_val);
}

bool PresolveContext::CanCanonicalizeDomainWithoutOverflow(int var) const {
  DCHECK_GE(var, 0);
  return !DomainIsEmpty(var) &&
         DomainBoundsCanBeAffineCanonicalized(MinOf(var), MaxOf(var));
}

bool PresolveContext::CanStoreAffineRelationWithoutOverflow(
    int var_x, int var_y, int64_t coeff) const {
  DCHECK_GE(var_x, 0);
  DCHECK_GE(var_y, 0);
  if (coeff == 0 || coeff == std::numeric_limits<int64_t>::min()) return false;
  const AffineRelation::Relation rx = GetAffineRelation(var_x);
  const AffineRelation::Relation ry = GetAffineRelation(var_y);
  if (rx.representative == ry.representative) return true;
  if (rx.coeff == std::numeric_limits<int64_t>::min()) return false;
  int64_t b = 0;
  if (operations_research::MulIntoOverflow(-coeff, ry.coeff, &b) ||
      b == std::numeric_limits<int64_t>::min()) {
    return false;
  }
  int64_t a = rx.coeff;
  const int64_t gcd = std::gcd(std::abs(a), std::abs(b));
  a /= gcd;
  b /= gcd;
  return !PossibleIntegerOverflow({rx.representative, ry.representative},
                                  {a, b});
}

FeasibilityStatus PresolveContext::StoreAffineRelation(
    int var_x, int var_y, int64_t coeff, int64_t offset,
    bool debug_no_recursion) {
  DCHECK_GE(var_x, 0);
  DCHECK_GE(var_y, 0);
  DCHECK_NE(coeff, 0);

  // Sets var_y's value to the solution of
  //   "var_x's value - coeff * var_y's value = offset".
  solution_crush_.SetVarToLinearConstraintSolution(
      /*enforcement_lits=*/{}, 1, {var_x, var_y}, /*default_values=*/{},
      {1, -coeff}, offset);

  // IntersectDomainWith() only propagates upward from a variable to its affine
  // representative (never downward from a representative to its dependent
  // variables), so the representative of var_x or var_y may already be fixed
  // (or tighter) on entry without var_x or var_y reflecting it yet.
  if (PropagateAffineRelation(var_x).unsat()) return kUnsat;
  if (PropagateAffineRelation(var_y).unsat()) return kUnsat;
  if (PropagateAffineRelation(var_x, var_y, coeff, offset).unsat()) {
    return kUnsat;
  }

  if (IsFixed(var_x)) {
    const int64_t lhs = DomainOf(var_x).FixedValue() - offset;
    if (lhs % std::abs(coeff) != 0) {
      return NotifyUnsat();
    }
    UpdateRuleStats("affine: fixed");
    return IntersectDomainWith(var_y, Domain(lhs / coeff));
  }

  if (IsFixed(var_y)) {
    const int64_t value_x = DomainOf(var_y).FixedValue() * coeff + offset;
    UpdateRuleStats("affine: fixed");
    return IntersectDomainWith(var_x, Domain(value_x));
  }

  // If both are already in the same class, we need to make sure the relations
  // are compatible.
  const AffineRelation::Relation rx = GetAffineRelation(var_x);
  const AffineRelation::Relation ry = GetAffineRelation(var_y);
  if (rx.representative == ry.representative) {
    // x = rx.coeff * rep + rx.offset;
    // y = ry.coeff * rep + ry.offset;
    // And x == coeff * ry.coeff * rep + (coeff * ry.offset + offset).
    //
    // So we get the relation a * rep == b with a and b defined here:
    const int64_t a = coeff * ry.coeff - rx.coeff;
    const int64_t b = coeff * ry.offset + offset - rx.offset;
    if (a == 0) {
      if (b != 0) return NotifyUnsat();
      return kOk;
    }
    if (b % a != 0) {
      return NotifyUnsat();
    }
    UpdateRuleStats("affine: unique solution");
    const int64_t unique_value = -b / a;
    if (IntersectDomainWith(rx.representative, Domain(unique_value)).unsat()) {
      return kUnsat;
    }
    if (IntersectDomainWith(var_x, Domain(unique_value * rx.coeff + rx.offset))
            .unsat()) {
      return kUnsat;
    }
    if (IntersectDomainWith(var_y, Domain(unique_value * ry.coeff + ry.offset))
            .unsat()) {
      return kUnsat;
    }
    return kOk;
  }

  // var_x = coeff * var_y + offset;
  // rx.coeff * rep_x + rx.offset =
  //    coeff * (ry.coeff * rep_y + ry.offset) + offset
  //
  // We have a * rep_x + b * rep_y == o
  int64_t a = rx.coeff;
  int64_t b = -coeff * ry.coeff;
  int64_t o = coeff * ry.offset + offset - rx.offset;
  CHECK_NE(a, 0);
  CHECK_NE(b, 0);
  {
    const int64_t gcd = std::gcd(std::abs(a), std::abs(b));
    if (gcd != 1) {
      a /= gcd;
      b /= gcd;
      if (o % gcd != 0) return NotifyUnsat();
      o /= gcd;
    }
  }

  // In this (rare) case, we need to canonicalize one of the variables that will
  // become the representative for both.
  if (std::abs(a) > 1 && std::abs(b) > 1) {
    UpdateRuleStats("affine: created common representative");
    if (CanonicalizeAffineVariable(rx.representative, a, std::abs(b), o)
            .unsat()) {
      return kUnsat;
    }

    // Re-add the relation now that a will resolve to a multiple of b.
    return StoreAffineRelation(var_x, var_y, coeff, offset,
                               /*debug_no_recursion=*/true);
  }

  // Canonicalize from (a * rep_x + b * rep_y = o) to (x = c * y + o).
  int x, y;
  int64_t c;
  bool negate = false;
  if (std::abs(a) == 1) {
    x = rx.representative;
    y = ry.representative;
    c = -b;
    negate = a < 0;
  } else {
    CHECK_EQ(std::abs(b), 1);
    x = ry.representative;
    y = rx.representative;
    c = -a;
    negate = b < 0;
  }
  if (negate) {
    c = -c;
    o = -o;
  }
  CHECK_GE(x, 0);
  CHECK_GE(y, 0);

  // Let's propagate domains first.
  if (IntersectDomainWith(
          y, DomainOf(x).AdditionWith(Domain(-o)).InverseMultiplicationBy(c))
          .unsat()) {
    return kUnsat;
  }
  if (IntersectDomainWith(
          x, DomainOf(y).ContinuousMultiplicationBy(c).AdditionWith(Domain(o)))
          .unsat()) {
    return kUnsat;
  }

  if (IsFixed(x) || IsFixed(y)) {
    DCHECK(IsFixed(x));
    DCHECK(IsFixed(y));
    UpdateRuleStats("affine: fixed");
    if (PropagateAffineRelation(var_x).unsat()) return kUnsat;
    if (PropagateAffineRelation(var_y).unsat()) return kUnsat;
    return kOk;
  }

  // When presolve is disabled, postsolve does not run on `mapping_model_`, so
  // emit the linear equality directly into `working_model_` instead of storing
  // an affine relation (after domain propagation above has already run).
  if (!params_.cp_model_presolve()) {
    DCHECK(!PossibleIntegerOverflow({x, y}, {int64_t{1}, -c}))
        << "x=" << VarDebugString(x) << " y=" << VarDebugString(y) << " c=" << c
        << " o=" << o;
    AddConstraint([x, y, c, o](ConstraintProto* ct) {
      auto* lin = ct->mutable_linear();
      lin->add_vars(x);
      lin->add_coeffs(1);
      lin->add_vars(y);
      lin->add_coeffs(-c);
      lin->add_domain(o);
      lin->add_domain(o);
    });
    return kOk;
  }

  // To avoid corner cases where replacing x by y in a linear expression
  // can cause overflow, we might want to canonicalize y first to avoid
  // cases like x = c * [large_value, ...] - large_value.
  //
  // More precisely, we want the magnitude max(0, max(k * rep)) -
  // min(0, min(k * rep)) of any term k * rep, where rep is the representative
  // of x and y (up to a factor +/-c), to be at most the magnitude of the term
  // it replaces. Then substituting x or y in a linear constraint (and moving
  // the constant term to the constraint bounds) does not break the overflow
  // precondition checked by PossibleIntegerOverflow(). For linear expressions,
  // where the constant term goes to the offset, we also want this constant
  // term to be between 0 and a value of the term it replaces, so that the new
  // partial sums of the offset and the terms are between old ones.
  //  - If std::abs(c) == 1, AddRelation() chooses the representative with the
  //    smallest domain magnitude, which ensures this, except when
  //    |o| > max(|MinOf(x)|, |MaxOf(x)|). In this case y is first shifted like
  //    below.
  //  - Otherwise y becomes the representative, which ensures this iff o is in
  //    [min(0, MinOf(x)), max(0, MaxOf(x))]. If not, y's domain cannot contain
  //    0, and CanonicalizeVariable(y) shifts it to start at 0, which makes o an
  //    end point of x's domain.
  const bool canonicalize_y =
      std::abs(c) == 1
          ? std::abs(o) > std::max(std::abs(MinOf(x)), std::abs(MaxOf(x)))
          : o < std::min(int64_t{0}, MinOf(x)) ||
                o > std::max(int64_t{0}, MaxOf(x));
  if (canonicalize_y) {
    // Both these function recursively call StoreAffineRelation() but shouldn't
    // be able to cascade (CHECKED).
    CHECK(!debug_no_recursion);
    CanonicalizeVariable(y);
    return StoreAffineRelation(x, y, c, o, /*debug_no_recursion=*/true);
  }

  // TODO(user): can we force the rep and remove GetAffineRelation()?
  DCHECK(!PossibleIntegerOverflow({x, y}, {int64_t{1}, -c}))
      << "x=" << VarDebugString(x) << " y=" << VarDebugString(y) << " c=" << c
      << " o=" << o;
  CHECK(AddRelation(x, y, c, o, &domains_.MutableAffineRelations()));
  DCHECK(!CanBeUsedAsLiteral(x) ||
         CanBeUsedAsLiteral(GetLiteralRepresentative(x)));
  DCHECK(!CanBeUsedAsLiteral(y) ||
         CanBeUsedAsLiteral(GetLiteralRepresentative(y)));
  UpdateRuleStats("affine: new relation");

  // Let's propagate again the new relation. We might as well do it as early
  // as possible and not all call sites do it.
  //
  // TODO(user): I am not sure this is needed given the propagation above.
  if (PropagateAffineRelation(var_x).unsat()) return kUnsat;
  if (PropagateAffineRelation(var_y).unsat()) return kUnsat;

  // These maps should only contain representatives, so only need to remap
  // either x or y.
  const int rep = GetAffineRelation(x).representative;

  // The domain didn't change, but this notification allows re-processing any
  // constraint containing these variables. Note that we do not need to
  // retrigger a propagation of the constraint containing a variable whose
  // representative didn't change.
  if (x != rep) domains_.MarkModified(x);
  if (y != rep) domains_.MarkModified(y);

  graph_.AddToAffineRelation(x);
  graph_.AddToAffineRelation(y);
  return kOk;
}

FeasibilityStatus PresolveContext::StoreBooleanEqualityRelation(int ref_a,
                                                                int ref_b) {
  CHECK(!graph_.VariableWasRemoved(PositiveRef(ref_a)));
  CHECK(!graph_.VariableWasRemoved(PositiveRef(ref_b)));
  CHECK(!DomainOf(PositiveRef(ref_a)).IsEmpty());
  CHECK(!DomainOf(PositiveRef(ref_b)).IsEmpty());
  CHECK(CanBeUsedAsLiteral(ref_a));
  CHECK(CanBeUsedAsLiteral(ref_b));

  if (ref_a == ref_b) return kOk;
  if (ref_a == NegatedRef(ref_b)) {
    return NotifyUnsat("boolean variable equal to its negation");
  }

  const int var_a = PositiveRef(ref_a);
  const int var_b = PositiveRef(ref_b);
  if (RefIsPositive(ref_a) == RefIsPositive(ref_b)) {
    // a = b
    return StoreAffineRelation(var_a, var_b, /*coeff=*/1, /*offset=*/0);
  }
  // a = 1 - b
  return StoreAffineRelation(var_a, var_b, /*coeff=*/-1, /*offset=*/1);
}

int PresolveContext::GetLiteralRepresentative(int ref) const {
  CHECK(CanBeUsedAsLiteral(ref));
  const AffineRelation::Relation r = GetAffineRelation(PositiveRef(ref));
  CHECK(CanBeUsedAsLiteral(r.representative));
  CHECK((r.coeff == 1 && r.offset == 0) || (r.coeff == -1 && r.offset == 1));
  return RefIsPositive(ref) == (r.coeff == 1) ? r.representative
                                              : NegatedRef(r.representative);
}

std::string PresolveContext::VarDebugString(int var) const {
  return absl::StrCat("X", var, DomainOf(var).ToString());
}

std::string PresolveContext::AffineRelationDebugString(int var) const {
  const AffineRelation::Relation r = GetAffineRelation(var);
  return absl::StrCat(VarDebugString(var), " = ", r.coeff, " * ",
                      VarDebugString(r.representative), " + ", r.offset);
}

void PresolveContext::ResetAfterCopy() {
  domains_.Reset();
  canonicalization_.Reset();

  graph_.Reset();

  objective_.Reset();
  added_implications_.clear();
  num_empty_constraints_ = 0;
  for (const ConstraintProto& ct : working_model_->constraints()) {
    if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
      ++num_empty_constraints_;
    }
  }
  if (solution_crush_.SolutionIsLoaded()) {
    solution_crush_.StoreSolutionAsHint(*working_model_);
  }
}

// Create the internal structure for any new variables in working_model_.
FeasibilityStatus PresolveContext::InitializeNewDomains() {
  const int new_size = working_model_->variables().size();
  DCHECK_GE(new_size, domains_.size());
  if (domains_.size() == new_size) return kOk;

  const int old_size = domains_.size();
  DeterministicTimer<{.scale = 6.4e-08, .offset = 3.5e-07}> timer(
      time_limit_, new_size - old_size);
  domains_.Resize(new_size);
  graph_.IncreaseNumVars(new_size);

  // We mark the domain as modified so we will look at these new variables
  // during our presolve loop.
  for (int i = old_size; i < new_size; ++i) {
    Domain domain = ReadDomainFromProto(working_model_->variables(i));
    if (domain.IsEmpty()) {
      domains_.SetInitialDomain(i, std::move(domain));
      return NotifyUnsat("empty initial variable domain");
    }
    domains_.SetInitialDomain(i, std::move(domain));
  }

  // We resize the hint too even if not loaded.
  solution_crush_.Resize(new_size);
  return kOk;
}

void PresolveContext::LoadAndClampSolutionHint() {
  const int num_vars = working_model_->variables().size();
  if (working_model_->has_solution_hint() || num_vars == 0) {
    const auto hint_proto = working_model_->solution_hint();
    absl::flat_hash_map<int, int64_t> hint_values;
    int num_changes = 0;
    {
      DeterministicTimer<{.scale = 9.7e-08}> timer(time_limit_,
                                                   hint_proto.vars().size());
      for (int i = 0; i < hint_proto.vars().size(); ++i) {
        const int var = hint_proto.vars(i);
        if (var < 0) break;  // Abort. Shouldn't happen.
        const int64_t hint_value = hint_proto.values(i);
        const int64_t clamped_hint_value =
            DomainOf(var).ClosestValue(hint_value);
        if (clamped_hint_value != hint_value) {
          ++num_changes;
        }
        hint_values[var] = clamped_hint_value;
      }
      if (num_changes > 0) {
        UpdateRuleStats("hint: moved var hint within its domain.", num_changes);
      }
    }
    {
      DeterministicTimer<{.scale = 5.9e-08}> timer(time_limit_, num_vars);
      for (int i = 0; i < num_vars; ++i) {
        if (!hint_values.contains(i) && IsFixed(i)) {
          hint_values[i] = FixedValue(i);
        }
      }
      solution_crush_.LoadSolution(num_vars, hint_values);
    }
  }
}

void PresolveContext::WriteHintToProto() {
  if (!solution_crush_.SolutionIsLoaded()) return;
  const int num_vars = NumVariables();
  DeterministicTimer<{.scale = 2.2e-08, .offset = 1.4e-06}> timer(time_limit_,
                                                                  num_vars);
  for (int i = 0; i < num_vars; ++i) {
    // If the initial hint is incomplete or infeasible, the crushed hint might
    // contain values outside of their respective domains (see SolutionCrush).
    solution_crush_.SetOrUpdateVarToDomain(i, DomainOf(i));
  }
  // If the time limit is reached, the presolved model might still contain
  // non-representative "affine" variables.
  for (int i = 0; i < num_vars; ++i) {
    const auto relation = GetAffineRelation(i);
    if (relation.representative != i) {
      solution_crush_.SetVarToLinearExpression(
          i, {{relation.representative, relation.coeff}}, relation.offset);
    }
  }
  solution_crush_.StoreSolutionAsHint(*working_model_);
}

FeasibilityStatus PresolveContext::CanonicalizeDomainOfSizeTwo(int var) {
  CHECK_GE(var, 0);
  CHECK_EQ(DomainOf(var).Size(), 2);
  DCHECK(CanCanonicalizeDomainWithoutOverflow(var));
  const int64_t var_min = MinOf(var);
  const int64_t var_max = MaxOf(var);

  // Find encoding for min if present.
  std::optional<int> min_encoded;
  if (const std::optional<SavedLiteral> saved =
          encoding_.FindValueEncoding(var, var_min);
      saved.has_value()) {
    const int lit = saved->Get(this);
    if (graph_.VariableWasRemoved(PositiveRef(lit))) {
      encoding_.EraseValueEncoding(var, var_min);
    } else {
      min_encoded = lit;
    }
  }

  // Find encoding for max if present.
  std::optional<int> max_encoded;
  if (const std::optional<SavedLiteral> saved =
          encoding_.FindValueEncoding(var, var_max);
      saved.has_value()) {
    const int lit = saved->Get(this);
    if (graph_.VariableWasRemoved(PositiveRef(lit))) {
      encoding_.EraseValueEncoding(var, var_max);
    } else {
      max_encoded = lit;
    }
  }

  // Insert missing encoding.
  int min_literal;
  int max_literal;
  if (min_encoded.has_value() && max_encoded.has_value()) {
    min_literal = *min_encoded;
    max_literal = *max_encoded;
    if (min_literal != NegatedRef(max_literal)) {
      UpdateRuleStats("variables with 2 values: merge encoding literals");
      if (StoreBooleanEqualityRelation(min_literal, NegatedRef(max_literal))
              .unsat()) {
        return kUnsat;
      }
    }
    min_literal = GetLiteralRepresentative(min_literal);
    max_literal = GetLiteralRepresentative(max_literal);
    if (!IsFixed(min_literal)) CHECK_EQ(min_literal, NegatedRef(max_literal));
  } else if (min_encoded.has_value() && !max_encoded.has_value()) {
    UpdateRuleStats("variables with 2 values: register other encoding");
    min_literal = *min_encoded;
    max_literal = NegatedRef(min_literal);
    encoding_.SetValueEncoding(var, var_max, SavedLiteral(max_literal));
  } else if (!min_encoded.has_value() && max_encoded.has_value()) {
    UpdateRuleStats("variables with 2 values: register other encoding");
    max_literal = *max_encoded;
    min_literal = NegatedRef(max_literal);
    encoding_.SetValueEncoding(var, var_min, SavedLiteral(min_literal));
  } else {
    UpdateRuleStats("variables with 2 values: create encoding literal");
    max_literal = NewBoolVar("var with 2 values");
    solution_crush_.MaybeSetLiteralToValueEncoding(max_literal, var, var_max);
    min_literal = NegatedRef(max_literal);
    encoding_.SetValueEncoding(var, var_min, SavedLiteral(min_literal));
    encoding_.SetValueEncoding(var, var_max, SavedLiteral(max_literal));
  }

  if (IsFixed(min_literal) || IsFixed(max_literal)) {
    CHECK(IsFixed(min_literal));
    CHECK(IsFixed(max_literal));
    UpdateRuleStats("variables with 2 values: fixed encoding");
    if (LiteralIsTrue(min_literal)) {
      return IntersectDomainWith(var, Domain(var_min));
    } else {
      return IntersectDomainWith(var, Domain(var_max));
    }
  }

  // Add affine relation.
  if (GetAffineRelation(var).representative != PositiveRef(min_literal)) {
    UpdateRuleStats("variables with 2 values: new affine relation");
    if (RefIsPositive(max_literal)) {
      return StoreAffineRelation(var, PositiveRef(max_literal),
                                 var_max - var_min, var_min);
    } else {
      return StoreAffineRelation(var, PositiveRef(max_literal),
                                 var_min - var_max, var_max);
    }
  }
  return kOk;
}

FeasibilityStatus PresolveContext::InsertVarValueEncodingInternal(
    int literal, int var, int64_t value, bool add_constraints) {
  DCHECK_GE(var, 0);
  DCHECK(!graph_.VariableWasRemoved(PositiveRef(literal)));
  DCHECK(!graph_.VariableWasRemoved(var));

  // The code below is not 100% correct if this is not the case.
  if (!DomainOf(var).Contains(value)) {
    return SetLiteralToFalse(literal);
  }
  if (DomainOf(var).IsFixed()) {
    return SetLiteralToTrue(literal);
  }
  if (LiteralIsTrue(literal)) {
    return IntersectDomainWith(var, Domain(value));
  }
  if (LiteralIsFalse(literal)) {
    return IntersectDomainWith(var, Domain(value).Complement());
  }

  // If an encoding already exists, make the two Booleans equal.
  const auto [saved_lit, inserted] =
      encoding_.TryInsertValueEncoding(var, value, SavedLiteral(literal));
  if (!inserted) {
    const int previous_literal = saved_lit->Get(this);

    // Tricky and rare: I have only observed this on the LNS of
    // radiation_m18_12_05_sat.fzn. The value was encoded, but maybe we never
    // used the involved variables / constraints, so it was removed (with the
    // encoding constraints) from the model already! We have to be careful.
    if (graph_.VariableWasRemoved(PositiveRef(previous_literal))) {
      *saved_lit = SavedLiteral(literal);
    } else {
      if (literal != previous_literal) {
        UpdateRuleStats(
            "variables: merge equivalent var value encoding literals");
        if (StoreBooleanEqualityRelation(literal, previous_literal).unsat()) {
          return kUnsat;
        }
      }
    }
    return kOk;
  }

  if (params_.cp_model_presolve() && DomainOf(var).Size() == 2 &&
      !CanBeUsedAsLiteral(var) && CanCanonicalizeDomainWithoutOverflow(var)) {
    // TODO(user): There is a bug here if the var == value was not in the
    // domain, it will just be ignored.
    if (CanonicalizeDomainOfSizeTwo(var).unsat()) return kUnsat;

    if (IsFixed(var)) {
      if (FixedValue(var) == value) {
        return SetLiteralToTrue(literal);
      } else {
        return SetLiteralToFalse(literal);
      }
    }

    // We should have a Boolean now.
    CanonicalizeEncoding(&var, &value);
    CHECK(CanBeUsedAsLiteral(var));
  }

  if (DomainOf(var).Size() == 2 && CanBeUsedAsLiteral(var)) {
    if (value == 0) {
      if (StoreBooleanEqualityRelation(literal, NegatedRef(var)).unsat()) {
        return kUnsat;
      }
    } else {
      CHECK_EQ(value, 1);
      if (StoreBooleanEqualityRelation(literal, var).unsat()) return kUnsat;
    }
  } else if (add_constraints) {
    UpdateRuleStats("variables: add encoding constraint");
    AddImplyInDomain(literal, var, Domain(value));
    AddImplyInDomain(NegatedRef(literal), var, Domain(value).Complement());
  }

  return kOk;
}

ChangeStatus PresolveContext::InsertHalfVarValueEncoding(int literal, int var,
                                                         int64_t value,
                                                         bool imply_eq) {
  DCHECK_GE(var, 0);

  // Insert the enforcement literal in the half encoding map.
  const auto [stored_value, inserted] =
      encoding_.TryInsertHalfEncoding(literal, var, value, imply_eq);
  if (!inserted) {
    if (stored_value != value && imply_eq) {
      UpdateRuleStats("variables: detect half reified incompatible value");
      if (SetLiteralToFalse(literal).unsat()) return kUnsat;
      return kModified;
    }
    return kUnchanged;  // Already there.
  }

  int fully_encoded_lit = 0;
  if (HasVarValueEncoding(var, value, &fully_encoded_lit)) {
    if (!imply_eq) {
      fully_encoded_lit = NegatedRef(fully_encoded_lit);
    }
    UpdateRuleStats(
        "variables: half reified value encoding implies fully reified");
    AddImplication(literal, fully_encoded_lit);
    return kModified;
  }

  if (imply_eq) {
    // We are adding b => x=v. Check if we already have ~b => x=u.
    if (const std::optional<int64_t> negated_encoding =
            encoding_.FindHalfEncoding(NegatedRef(literal), var,
                                       /*imply_eq=*/true);
        negated_encoding.has_value()) {
      if (*negated_encoding == value) {
        UpdateRuleStats(
            "variables: both boolean and its negation imply same equality");
        if (IntersectDomainWith(var, Domain(value)).unsat()) {
          return kUnsat;
        }
      } else {
        const int64_t other_value = *negated_encoding;
        const int64_t min_v = std::min(value, other_value);
        const int64_t max_v = std::max(value, other_value);
        if (DomainBoundsCanBeAffineCanonicalized(min_v, max_v)) {
          // b => var == value
          // !b => var == other_value
          // var = (value - other_value) * b + other_value
          UpdateRuleStats(
              "variables: both boolean and its negation fix the same variable");
          const FeasibilityStatus status =
              RefIsPositive(literal)
                  ? StoreAffineRelation(var, literal, value - other_value,
                                        other_value)
                  : StoreAffineRelation(var, NegatedRef(literal),
                                        other_value - value, value);
          if (status.unsat()) return kUnsat;
        } else {
          if (IntersectDomainWith(var, Domain::FromValues({min_v, max_v}))
                  .unsat()) {
            return kUnsat;
          }
          if (IsFixed(var)) {
            const FeasibilityStatus status = FixedValue(var) == value
                                                 ? SetLiteralToTrue(literal)
                                                 : SetLiteralToFalse(literal);
            if (status.unsat()) return kUnsat;
          }
        }
      }
    }
  }
  VLOG(2) << "Collect lit(" << literal << ") implies var(" << var
          << (imply_eq ? ") == " : ") != ") << value;
  UpdateRuleStats("variables: detect half reified value encoding");

  // NOTE(user): We don't expect a lot of literals in these sets, so doing
  // a scan should be okay.
  if (const std::optional<int64_t> opposite_value =
          encoding_.FindHalfEncoding(NegatedRef(literal), var, !imply_eq);
      opposite_value.has_value() && *opposite_value == value) {
    UpdateRuleStats("variables: detect fully reified value encoding");
    const int imply_eq_literal = imply_eq ? literal : NegatedRef(literal);
    if (InsertVarValueEncodingInternal(imply_eq_literal, var, value,
                                       /*add_constraints=*/false)
            .unsat()) {
      return kUnsat;
    }
  }

  return kModified;
}

bool PresolveContext::CanonicalizeEncoding(int* var, int64_t* value) const {
  DCHECK_GE(*var, 0);
  const AffineRelation::Relation r = GetAffineRelation(*var);
  if ((*value - r.offset) % r.coeff != 0) return false;
  *var = r.representative;
  *value = (*value - r.offset) / r.coeff;
  return true;
}

FeasibilityStatus PresolveContext::InsertVarValueEncoding(int literal, int var,
                                                          int64_t value) {
  if (!CanonicalizeEncoding(&var, &value) || !DomainOf(var).Contains(value)) {
    return SetLiteralToFalse(literal);
  }
  literal = GetLiteralRepresentative(literal);
  if (InsertVarValueEncodingInternal(literal, var, value,
                                     /*add_constraints=*/true)
          .unsat()) {
    return kUnsat;
  }

  solution_crush_.MaybeSetLiteralToValueEncoding(literal, var, value);
  return kOk;
}

ChangeStatus PresolveContext::StoreLiteralImpliesVarEqValue(int literal,
                                                            int var,
                                                            int64_t value) {
  DCHECK_GE(var, 0);
  const int original_var = var;
  if (!CanonicalizeEncoding(&var, &value) || !DomainOf(var).Contains(value)) {
    // The literal cannot be true.
    if (SetLiteralToFalse(literal).unsat()) return kUnsat;
    domains_.MarkModified(original_var);
    return kModified;
  }
  literal = GetLiteralRepresentative(literal);
  const ChangeStatus status =
      InsertHalfVarValueEncoding(literal, var, value, /*imply_eq=*/true);
  if (status.modified()) {
    // The domain is not actually modified, but we want to rescan the
    // constraints linked to this variable.
    domains_.MarkModified(var);
    domains_.MarkModified(original_var);
  }
  return status;
}

ChangeStatus PresolveContext::StoreLiteralImpliesVarNeValue(int literal,
                                                            int var,
                                                            int64_t value) {
  DCHECK_GE(var, 0);
  const int original_var = var;
  if (!CanonicalizeEncoding(&var, &value) || !DomainOf(var).Contains(value)) {
    // The constraint is trivial.
    return kUnchanged;
  }
  literal = GetLiteralRepresentative(literal);
  const ChangeStatus status =
      InsertHalfVarValueEncoding(literal, var, value, /*imply_eq=*/false);
  if (status.modified()) {
    // The domain is not actually modified, but we want to rescan the
    // constraints linked to this variable.
    domains_.MarkModified(var);
    domains_.MarkModified(original_var);
  }
  return status;
}

void PresolveContext::AddDeduction(int literal, int var, const Domain& domain) {
  DCHECK_GE(var, 0);
  DCHECK(!VariableWasRemoved(var));
  DCHECK(!VariableWasRemoved(PositiveRef(literal)));
  DCHECK_EQ(literal, GetLiteralRepresentative(literal));
  // TODO(user): Update `deductions_` if `literal` or `var` ceases to be an
  // affine representative later in presolve.
  deductions_.AddDeduction(literal, var, domain);
}

Domain PresolveContext::ImpliedDomain(int literal, int var) const {
  DCHECK_GE(var, 0);
  DCHECK(!VariableWasRemoved(var));
  DCHECK(!VariableWasRemoved(PositiveRef(literal)));
  DCHECK_EQ(literal, GetLiteralRepresentative(literal));
  return deductions_.ImpliedDomain(literal, var);
}

std::vector<std::pair<int, Domain>> PresolveContext::ProcessClauseDeductions(
    absl::Span<const int> clause) {
  DCHECK(absl::c_all_of(clause, [this](int lit) {
    return !VariableWasRemoved(PositiveRef(lit)) &&
           lit == GetLiteralRepresentative(lit);
  }));
  return deductions_.ProcessClause(clause);
}

bool PresolveContext::HasVarValueEncoding(int var, int64_t value,
                                          int* literal) {
  DCHECK_GE(var, 0);
  CHECK(!VariableWasRemoved(var));
  // TODO(user): do instead a DCHECK(VariableIsAffineRepresentative(var))
  if (!CanonicalizeEncoding(&var, &value)) return false;
  DCHECK(DomainOf(var).Contains(value));

  if (CanBeUsedAsLiteral(var)) {
    if (literal != nullptr) {
      *literal = value == 1 ? var : NegatedRef(var);
    }
    return true;
  }

  const std::optional<SavedLiteral> saved =
      encoding_.FindValueEncoding(var, value);
  if (!saved.has_value()) return false;

  const int lit = saved->Get(this);
  if (VariableWasRemoved(PositiveRef(lit))) return false;
  if (literal != nullptr) {
    *literal = lit;
  }
  return true;
}

bool PresolveContext::HasAffineValueEncoding(const LinearExpressionProto& expr,
                                             int64_t value, int* literal) {
  DCHECK_EQ(expr.vars_size(), 1);
  CHECK(DomainContains(expr, value));
  const int64_t var_value = (value - expr.offset()) / expr.coeffs(0);
  return HasVarValueEncoding(expr.vars(0), var_value, literal);
}

bool PresolveContext::IsFullyEncoded(int var) const {
  DCHECK_GE(var, 0);
  const int rep = GetAffineRelation(var).representative;
  const int64_t size = domains_.DomainSize(rep);
  if (size <= 2) return true;
  return size <= encoding_.NumEncodedValues(rep);
}

bool PresolveContext::IsFullyEncoded(const LinearExpressionProto& expr) const {
  CHECK_LE(expr.vars_size(), 1);
  if (IsFixed(expr)) return true;
  return IsFullyEncoded(expr.vars(0));
}

bool PresolveContext::IsMostlyFullyEncoded(int var) const {
  DCHECK_GE(var, 0);
  const int rep = GetAffineRelation(var).representative;
  const int64_t size = domains_.DomainSize(rep);
  if (size <= 2) return true;
  return size <= 2 * encoding_.NumEncodedValues(rep);
}

int64_t PresolveContext::GetValueEncodingSize(int var) const {
  DCHECK_GE(var, 0);
  const int rep = GetAffineRelation(var).representative;
  return encoding_.NumEncodedValues(rep);
}

int PresolveContext::GetOrCreateVarValueEncoding(int var, int64_t value) {
  DCHECK_GE(var, 0);
  CHECK(!VariableWasRemoved(var));
  if (!CanonicalizeEncoding(&var, &value)) return GetFalseLiteral();

  // Returns the false literal if the value is not in the domain.
  if (!domains_.DomainOf(var).Contains(value)) {
    return GetFalseLiteral();
  }

  // Return the literal itself if this was called or canonicalized to a Boolean.
  if (CanBeUsedAsLiteral(var)) {
    return value == 1 ? var : NegatedRef(var);
  }

  // Returns the associated literal if already present.
  if (const std::optional<SavedLiteral> saved =
          encoding_.FindValueEncoding(var, value);
      saved.has_value()) {
    const int lit = saved->Get(this);
    if (graph_.VariableWasRemoved(PositiveRef(lit))) {
      // If the variable was already removed, for now we create a new one.
      // This should be rare hopefully.
      encoding_.EraseValueEncoding(var, value);
    } else {
      return lit;
    }
  }

  // Special case for fixed domains.
  if (domains_.DomainSize(var) == 1) {
    const int true_literal = GetTrueLiteral();
    encoding_.SetValueEncoding(var, value, SavedLiteral(true_literal));
    return true_literal;
  }

  // Special case for domains of size 2.
  const int64_t var_min = MinOf(var);
  const int64_t var_max = MaxOf(var);
  if (domains_.DomainSize(var) == 2) {
    // Checks if the other value is already encoded.
    const int64_t other_value = value == var_min ? var_max : var_min;
    if (const std::optional<SavedLiteral> saved =
            encoding_.FindValueEncoding(var, other_value);
        saved.has_value()) {
      const int literal = NegatedRef(saved->Get(this));
      if (graph_.VariableWasRemoved(PositiveRef(literal))) {
        // If the variable was already removed, for now we create a new one.
        // This should be rare hopefully.
        encoding_.EraseValueEncoding(var, other_value);
      } else {
        // Update the encoding map. The domain could have been reduced to size
        // two after the creation of the first literal.
        encoding_.SetValueEncoding(var, value, SavedLiteral(literal));
        return literal;
      }
    }

    if (var_min == 0 && var_max == 1) {
      const int representative = GetLiteralRepresentative(var);
      encoding_.SetValueEncoding(var, 1, SavedLiteral(representative));
      encoding_.SetValueEncoding(var, 0,
                                 SavedLiteral(NegatedRef(representative)));
      return value == 1 ? representative : NegatedRef(representative);
    } else {
      const int literal = NewBoolVar("integer encoding");
      CHECK_EQ(InsertVarValueEncoding(literal, var, var_max), kOk);
      const int representative = GetLiteralRepresentative(literal);
      return value == var_max ? representative : NegatedRef(representative);
    }
  }

  const int literal = NewBoolVar("integer encoding");
  CHECK_EQ(InsertVarValueEncoding(literal, var, value), kOk);
  return GetLiteralRepresentative(literal);
}

int PresolveContext::GetOrCreateAffineValueEncoding(
    const LinearExpressionProto& expr, int64_t value) {
  DCHECK_LE(expr.vars_size(), 1);
  if (IsFixed(expr)) {
    if (FixedValue(expr) == value) {
      return GetTrueLiteral();
    } else {
      return GetFalseLiteral();
    }
  }

  if ((value - expr.offset()) % expr.coeffs(0) != 0) {
    return GetFalseLiteral();
  }

  return GetOrCreateVarValueEncoding(expr.vars(0),
                                     (value - expr.offset()) / expr.coeffs(0));
}

void DomainState::Reset() {
  domains_.clear();
  modified_.ResetAllToFalse();
  vars_invalidating_canonicality_.ResetAllToFalse();
}

void DomainState::Resize(int num_vars) {
  DCHECK_GE(num_vars, domains_.size());
  domains_.resize(num_vars);
  modified_.Resize(num_vars);
  vars_invalidating_canonicality_.Resize(num_vars);
}

void DomainState::SetInitialDomain(int var, Domain domain) {
  DCHECK_GE(var, 0);
  DCHECK_LT(var, domains_.size());
  modified_.Set(var);
  domains_[var] = std::move(domain);
  if (!domains_[var].IsEmpty() && domains_[var].IsFixed()) {
    vars_invalidating_canonicality_.Set(var);
  }
}

bool DomainState::IntersectDomain(int var, const Domain& domain) {
  DCHECK_GE(var, 0);
  DCHECK_LT(var, domains_.size());
  DCHECK(!domains_[var].IsEmpty());
  if (domains_[var].IsIncludedIn(domain)) return false;
  const bool was_fixed = domains_[var].IsFixed();
  domains_[var] = domains_[var].IntersectionWith(domain);
  modified_.Set(var);
  if (!was_fixed && !domains_[var].IsEmpty() && domains_[var].IsFixed()) {
    vars_invalidating_canonicality_.Set(var);
  }
  return true;
}

bool DomainState::LiteralIsTrue(int lit) const {
  DCHECK(CanBeUsedAsLiteral(lit));
  if (RefIsPositive(lit)) {
    return domains_[lit].Min() == 1;
  } else {
    return domains_[PositiveRef(lit)].Max() == 0;
  }
}

bool DomainState::LiteralIsFalse(int lit) const {
  DCHECK(CanBeUsedAsLiteral(lit));
  if (RefIsPositive(lit)) {
    return domains_[lit].Max() == 0;
  } else {
    return domains_[PositiveRef(lit)].Min() == 1;
  }
}

void DomainState::MarkInvalidatingCanonicality(int var) {
  if (var < vars_invalidating_canonicality_.size()) {
    vars_invalidating_canonicality_.Set(var);
  }
}

std::optional<SavedLiteral> EncodingState::FindValueEncoding(
    int rep, int64_t value) const {
  const auto first_it = var_value_.find(rep);
  if (first_it == var_value_.end()) return std::nullopt;
  const auto it = first_it->second.find(value);
  if (it == first_it->second.end()) return std::nullopt;
  return it->second;
}

void EncodingState::EraseValueEncoding(int rep, int64_t value) {
  const auto it = var_value_.find(rep);
  if (it != var_value_.end()) {
    it->second.erase(value);
  }
}

std::pair<int64_t, bool> EncodingState::TryInsertHalfEncoding(int literal,
                                                              int var,
                                                              int64_t value,
                                                              bool imply_eq) {
  auto& direct_set = imply_eq ? eq_half_ : neq_half_;
  const auto [it, inserted] = direct_set.insert({{literal, var}, value});
  return {it->second, inserted};
}

std::optional<int64_t> EncodingState::FindHalfEncoding(int literal, int var,
                                                       bool imply_eq) const {
  const auto& set = imply_eq ? eq_half_ : neq_half_;
  const auto it = set.find({literal, var});
  if (it == set.end()) return std::nullopt;
  return it->second;
}

void ObjectiveState::Reset() {
  map_.clear();
  overflow_sum_min_ = 0;
  overflow_sum_max_ = 0;
}

int64_t ObjectiveState::AddTermRaw(int var, int64_t delta,
                                   LazyConstraintVariableGraph* graph) {
  proto_is_up_to_date_ = false;
  int64_t& map_ref = map_[var];
  map_ref += delta;
  if (map_ref == 0) {
    RemoveVariable(var, graph);
    return 0;
  }
  graph->AddToObjective(var);
  return map_ref;
}

void ObjectiveState::IntersectDomainWithImplied(const Domain& implied_domain,
                                                bool simplify_domain) {
  domain_ = domain_.IntersectionWith(implied_domain);
  if (simplify_domain) {
    domain_ = domain_.SimplifyUsingImpliedDomain(implied_domain);
  }
}

void ObjectiveState::UpdateDomainIsConstraining(const Domain& implied_domain) {
  domain_is_constraining_ =
      !implied_domain.IntersectionWith(Domain(kint64min, domain_.Max()))
           .IsIncludedIn(domain_);
}

void ObjectiveState::SetSingletonDomain(const Domain& domain) {
  proto_is_up_to_date_ = false;
  domain_ = domain;
  domain_is_constraining_ = false;
}

bool ObjectiveState::UpdateOverflowSums(const DomainState& domains, int var,
                                        int64_t old_coeff, int64_t new_coeff,
                                        int64_t* sum_min,
                                        int64_t* sum_max) const {
  if (AtMinOrMaxInt64(*sum_min) || AtMinOrMaxInt64(*sum_max)) return false;
  const int64_t min_domain = domains.MinOf(var);
  const int64_t max_domain = domains.MaxOf(var);
  const auto old_contributions = LinearOverflowChecker::TermContributions(
      old_coeff, min_domain, max_domain);
  const auto new_contributions = LinearOverflowChecker::TermContributions(
      new_coeff, min_domain, max_domain);
  // Since domains can only shrink, the old contributions are smaller (in
  // absolute value) than when they were added to the sums. Subtracting them
  // thus preserves the fact that the sums are bounds of the actual ones.
  if (!old_contributions.has_value() || !new_contributions.has_value() ||
      AddIntoOverflow(-old_contributions->first, sum_min) ||
      AddIntoOverflow(new_contributions->first, sum_min) ||
      AddIntoOverflow(-old_contributions->second, sum_max) ||
      AddIntoOverflow(new_contributions->second, sum_max) ||
      AtMinOrMaxInt64(*sum_min) || AtMinOrMaxInt64(*sum_max)) {
    *sum_min = kint64min;
    *sum_max = kint64max;
    return false;
  }
  return true;
}

bool ObjectiveState::ComputeOverflowSums(
    const DomainState& domains, std::vector<std::pair<int, int64_t>>* deltas,
    int64_t offset_delta, int64_t* sum_min, int64_t* sum_max) const {
  if (offset_delta == kint64min) return false;
  int64_t new_offset = integer_before_offset_;
  if (AddIntoOverflow(offset_delta, &new_offset)) return false;
  absl::c_sort(*deltas);
  *sum_min = overflow_sum_min_;
  *sum_max = overflow_sum_max_;
  for (int i = 0; i < deltas->size();) {
    const int var = (*deltas)[i].first;
    DCHECK_GE(var, 0);
    int64_t delta = 0;
    for (; i < deltas->size() && (*deltas)[i].first == var; ++i) {
      if (AddIntoOverflow((*deltas)[i].second, &delta)) return false;
    }
    const int64_t old_coeff = Coeff(var);
    int64_t new_coeff = old_coeff;
    if (AddIntoOverflow(delta, &new_coeff)) return false;
    if (!UpdateOverflowSums(domains, var, old_coeff, new_coeff, sum_min,
                            sum_max)) {
      return false;
    }
  }
  const LinearOverflowChecker checker{.sum_min = *sum_min, .sum_max = *sum_max};
  return checker.SumsAreValid() && checker.CheckOffset(new_offset);
}

void ObjectiveState::RecomputeOverflowSums(const DomainState& domains) {
  overflow_sum_min_ = 0;
  overflow_sum_max_ = 0;
  for (const auto [var, coeff] : map_) {
    if (!UpdateOverflowSums(domains, var, 0, coeff, &overflow_sum_min_,
                            &overflow_sum_max_)) {
      return;
    }
  }
}

void ObjectiveState::ReadFromProto(const CpObjectiveProto& obj,
                                   const DomainState& domains,
                                   LazyConstraintVariableGraph* graph,
                                   TimeLimit* time_limit) {
  DeterministicTimer2<{.scale1 = 8.6e-12, .scale2 = 1.7e-07}> timer(time_limit);

  // We do some small canonicalization here.
  proto_is_up_to_date_ = false;

  offset_ = obj.offset();
  scaling_factor_ = obj.scaling_factor();
  if (scaling_factor_ == 0.0) {
    scaling_factor_ = 1.0;
  }

  integer_before_offset_ = obj.integer_before_offset();
  integer_after_offset_ = obj.integer_after_offset();
  integer_scaling_factor_ = obj.integer_scaling_factor();
  if (integer_scaling_factor_ == 0) {
    integer_scaling_factor_ = 1;
  }

  if (!obj.domain().empty()) {
    // We might relax this in CanonicalizeObjective() when we will compute
    // the possible objective domain from the domains of the variables.
    domain_is_constraining_ = true;
    domain_ = ReadDomainFromProto(obj);
  } else {
    domain_is_constraining_ = false;
    domain_ = Domain::AllValues();
  }

  int64_t fixed_terms = 0;

  map_.clear();
  uint64_t work_done = 0;
  for (int i = 0; i < obj.vars_size(); ++i) {
    const int var = obj.vars(i);
    const int64_t coeff = obj.coeffs(i);
    DCHECK_GE(var, 0);

    // We remove fixed terms as we read the objective. This can help a lot on
    // LNS problems with a large proportion of fixed terms.
    if (domains.IsFixed(var)) {
      fixed_terms += domains.FixedValue(var) * coeff;
      continue;
    }
    ++work_done;

    map_[var] += coeff;
    if (map_[var] == 0) {
      RemoveVariable(var, graph);
    } else {
      graph->AddToObjective(var);
    }
  }

  // Because of the model validation, the objective should satisfy our overflow
  // preconditions, and we make sure it stays this way.
  RecomputeOverflowSums(domains);

  if (fixed_terms != 0) {
    CHECK(AddToOffset(fixed_terms));
  }
  timer.Advance(obj.vars_size(), work_done);
}

bool ObjectiveState::RestrictDomain(const Domain& domain) {
  if (domain_.IsIncludedIn(domain)) return false;
  domain_ = domain_.IntersectionWith(domain);
  // This is defensive, we will recompute it on canonicalize.
  domain_is_constraining_ = true;
  proto_is_up_to_date_ = false;
  return true;
}

void ObjectiveState::DivideByGcd(int64_t gcd) {
  DCHECK_GT(gcd, 1);
  for (auto& entry : map_) {
    entry.second /= gcd;
  }
  domain_ = domain_.InverseMultiplicationBy(gcd);
  if (domain_.IsEmpty()) return;

  // If the objective domain is now fixed to a single value `v`, the original
  // objective value is constant. Collapse `integer_scaling_factor_` back to 1
  // and shift the offsets directly instead of multiplying the scaling factors
  // by `gcd` (which could overflow `int64_t` when
  // `integer_scaling_factor_ * gcd > kint64max / 2`, a case that can only occur
  // when the domain width is `< gcd` and thus leaves at most one value).
  if (domain_.IsFixed()) {
    const int64_t v = domain_.FixedValue();
    const int64_t old_v = v * gcd;
    offset_ += static_cast<double>(old_v - v);
    integer_before_offset_ = PostsolveValue(old_v) - v;
    integer_scaling_factor_ = 1;
    integer_after_offset_ = 0;
    return;
  }

  offset_ /= static_cast<double>(gcd);
  scaling_factor_ *= static_cast<double>(gcd);

  // We update the integer offsets accordingly.
  //
  // We compute the old "a * scaling_factor_ + b" offset and rewrite
  // it in terms of the new "scaling_factor_".
  const absl::int128 offset = absl::int128(integer_before_offset_) *
                                  absl::int128(integer_scaling_factor_) +
                              absl::int128(integer_after_offset_);
  DCHECK_LE(gcd, (kint64max / 2) / integer_scaling_factor_);
  integer_scaling_factor_ *= gcd;
  integer_before_offset_ =
      static_cast<int64_t>(offset / absl::int128(integer_scaling_factor_));
  integer_after_offset_ =
      static_cast<int64_t>(offset % absl::int128(integer_scaling_factor_));
}

void ObjectiveState::FixToConstant(LazyConstraintVariableGraph* graph) {
  DCHECK(domain_.IsFixed());
  const int64_t v = domain_.FixedValue();
  proto_is_up_to_date_ = false;
  for (const auto [var, coeff] : map_) {
    graph->RemoveFromObjective(var);
  }
  map_.clear();
  overflow_sum_min_ = 0;
  overflow_sum_max_ = 0;

  offset_ += static_cast<double>(v);
  integer_before_offset_ = PostsolveValue(v);
  integer_scaling_factor_ = 1;
  integer_after_offset_ = 0;
  domain_ = Domain(0);
  domain_is_constraining_ = false;
}

void ObjectiveState::RemoveVariable(int var,
                                    LazyConstraintVariableGraph* graph) {
  DCHECK_GE(var, 0);
  proto_is_up_to_date_ = false;
  map_.erase(var);
  graph->RemoveFromObjective(var);
}

void ObjectiveState::AddToVariable(int var, int64_t value,
                                   const DomainState& domains,
                                   LazyConstraintVariableGraph* graph) {
  CHECK_GE(var, 0);
  proto_is_up_to_date_ = false;
  int64_t& map_ref = map_[var];
  const int64_t old_coeff = map_ref;
  map_ref += value;
  UpdateOverflowSums(domains, var, old_coeff, map_ref, &overflow_sum_min_,
                     &overflow_sum_max_);
  if (map_ref == 0) {
    RemoveVariable(var, graph);
  } else {
    graph->AddToObjective(var);
  }
}

bool ObjectiveState::AddToOffset(int64_t delta) {
  if (delta == kint64min) return false;
  proto_is_up_to_date_ = false;
  const int64_t temp = CapAdd(integer_before_offset_, delta);
  if (temp == kint64min) return false;
  if (temp == kint64max) return false;
  integer_before_offset_ = temp;

  // Tricky: The objective domain is without the offset, so we need to shift it.
  offset_ += static_cast<double>(delta);
  domain_ = domain_.AdditionWith(Domain(-delta));
  return true;
}

bool ObjectiveState::ExploitExactlyOne(absl::Span<const int> exactly_one,
                                       const DomainState& domains,
                                       LazyConstraintVariableGraph* graph,
                                       TimeLimit* time_limit) {
  if (map_.empty()) return false;
  if (exactly_one.empty()) return false;

  DeterministicTimer<{.scale = 2.5e-08, .offset = 1.4e-08}> timer(time_limit);
  int64_t min_coeff = kint64max;
  for (int i = 0; i < exactly_one.size(); ++i) {
    const int ref = exactly_one[i];
    const auto it = map_.find(PositiveRef(ref));
    if (it == map_.end()) {
      timer.Advance(i + 1);
      return false;
    }

    const int64_t coeff = it->second;
    if (RefIsPositive(ref)) {
      min_coeff = std::min(min_coeff, coeff);
    } else {
      // Objective = coeff * var = coeff * (1 - ref);
      min_coeff = std::min(min_coeff, -coeff);
    }
  }
  timer.Advance(exactly_one.size());

  return ShiftCostInExactlyOne(exactly_one, min_coeff, domains, graph);
}

bool ObjectiveState::ShiftCostInExactlyOne(absl::Span<const int> exactly_one,
                                           int64_t shift,
                                           const DomainState& domains,
                                           LazyConstraintVariableGraph* graph) {
  if (shift == 0) return true;
  if (shift == kint64min) return false;

  // We have to be careful because shifting costs like this might increase the
  // min/max possible activity of the sum, and violate our overflow
  // preconditions, as checked by PossibleIntegerOverflow() in
  // ValidateObjective().
  tmp_deltas_.clear();
  int64_t offset = shift;
  for (const int ref : exactly_one) {
    tmp_deltas_.push_back(
        {PositiveRef(ref), RefIsPositive(ref) ? -shift : shift});
    if (!RefIsPositive(ref)) {
      if (AddIntoOverflow(-shift, &offset)) return false;
    }
  }
  if (offset == kint64min) return false;
  int64_t new_sum_min;
  int64_t new_sum_max;
  if (!ComputeOverflowSums(domains, &tmp_deltas_, offset, &new_sum_min,
                           &new_sum_max)) {
    return false;
  }
  // Note that the domain never includes the offset, so we need to update it.
  if (offset != 0 && !AddToOffset(offset)) return false;
  overflow_sum_min_ = new_sum_min;
  overflow_sum_max_ = new_sum_max;

  proto_is_up_to_date_ = false;
  for (const int ref : exactly_one) {
    const int var = PositiveRef(ref);

    // The value will be zero if it wasn't present.
    int64_t& map_ref = map_[var];
    if (map_ref == 0) {
      graph->AddToObjective(var);
    }
    if (RefIsPositive(ref)) {
      map_ref -= shift;
      if (map_ref == 0) {
        RemoveVariable(var, graph);
      }
    } else {
      // Term = coeff * (1 - X) = coeff  - coeff * X;
      // So -coeff -> -coeff  -shift
      // And Term = coeff + shift - shift - (coeff + shift) * X
      //          = (coeff + shift) * (1 - X) - shift;
      map_ref += shift;
      if (map_ref == 0) {
        RemoveVariable(var, graph);
      }
    }
  }

  // When we shift the cost using an exactly one, our objective implied bounds
  // might be more or less precise. If the objective domain is not constraining
  // (and thus just constraining the upper bound), we relax it to make sure it
  // stays "non constraining".
  //
  // TODO(user): This is a bit hacky, find a nicer way.
  if (!domain_is_constraining_ && !domain_.IsEmpty() &&
      domain_.Max() < kint64max) {
    // Keep `old(v) >= -kint64max / 2` and
    // `old(domain_.Max()) - old(v) <= kint64max / 2` so that
    // `PostsolveInnerObjectiveValue()` cannot overflow and any subsequent
    // `DivideByGcd()` with `integer_scaling_factor_ * gcd > kint64max / 2`
    // leaves at most one value in `domain_`.
    const int64_t min_old =
        std::max(-kint64max / 2, PostsolveValue(domain_.Max()) - kint64max / 2);
    const int64_t num = min_old - integer_after_offset_;
    const int64_t ceil_div = num / integer_scaling_factor_ +
                             (num % integer_scaling_factor_ > 0 ? 1 : 0);
    const int64_t new_min =
        std::min(domain_.Min(), CapSub(ceil_div, integer_before_offset_));
    domain_ = Domain(new_min, domain_.Max());
  }

  return true;
}

void ObjectiveState::WriteToProto(CpModelProto* working_model,
                                  TimeLimit* time_limit) const {
  if (proto_is_up_to_date_) return;
  proto_is_up_to_date_ = true;

  DeterministicTimer<{.scale = 2.4e-08, .offset = 2.0e-06}> timer(time_limit,
                                                                  map_.size());
  // We need to sort the entries to be deterministic.
  // Note that --cpu_profile shows it is slightly faster to only compare keys.
  tmp_entries_.clear();
  tmp_entries_.reserve(map_.size());
  for (const auto& entry : map_) {
    tmp_entries_.push_back(entry);
  }
  {
    const uint64_t n = tmp_entries_.size();
    DeterministicTimer<{.scale = 6.1e-09, .offset = 2.1e-08}> timer(
        time_limit, n * absl::bit_width(n));
    absl::c_sort(tmp_entries_, [](const std::pair<int, int64_t>& a,
                                  const std::pair<int, int64_t>& b) {
      return a.first < b.first;
    });
  }

  CpObjectiveProto* mutable_obj = working_model->mutable_objective();
  mutable_obj->set_offset(offset_);
  mutable_obj->set_scaling_factor(scaling_factor_);
  mutable_obj->set_integer_before_offset(integer_before_offset_);
  mutable_obj->set_integer_after_offset(integer_after_offset_);
  if (integer_scaling_factor_ == 1) {
    mutable_obj->set_integer_scaling_factor(0);  // Default.
  } else {
    mutable_obj->set_integer_scaling_factor(integer_scaling_factor_);
  }
  FillDomainInProto(domain_, mutable_obj);
  mutable_obj->clear_vars();
  mutable_obj->clear_coeffs();
  for (const auto& entry : tmp_entries_) {
    mutable_obj->add_vars(entry.first);
    mutable_obj->add_coeffs(entry.second);
  }
}

void PresolveContext::ReadObjectiveFromProto() {
  objective_.ReadFromProto(working_model_->objective(), domains_, &graph_,
                           time_limit_);
}

FeasibilityStatus PresolveContext::RestrictObjectiveDomain(
    const Domain& domain) {
  if (!objective_.RestrictDomain(domain)) return kOk;

  UpdateRuleStats("objective: restricted objective domain");
  if (objective_.ObjectiveDomain().IsEmpty()) {
    return NotifyUnsat(
        "Constraint parallel to the objective makes the objective domain "
        "empty");
  }
  return kOk;
}

FeasibilityStatus PresolveContext::CanonicalizeOneObjectiveVariable(int var) {
  const auto it = objective_.Map().find(var);
  if (it == objective_.Map().end()) return kOk;
  const int64_t coeff = it->second;

  // If a variable only appears in the objective, we can fix it!
  // Note that we don't care if it was in affine relation, because if none
  // of the relations are left, then we can still fix it.
  if (params_.cp_model_presolve() &&
      !params_.keep_all_feasible_solutions_in_presolve() &&
      !objective_.DomainIsConstraining() &&
      graph_.VarToConstraints(var).size() == 1 &&
      graph_.VarToConstraints(var).contains(kObjectiveConstraint)) {
    UpdateRuleStats("objective: variable not used elsewhere");
    if (coeff > 0) {
      if (IntersectDomainWith(var, Domain(MinOf(var))).unsat()) {
        return kUnsat;
      }
    } else {
      if (IntersectDomainWith(var, Domain(MaxOf(var))).unsat()) {
        return kUnsat;
      }
    }
  }

  if (IsFixed(var)) {
    objective_.UpdateOverflowSumsForTerm(domains_, var, coeff, 0);
    AddToObjectiveOffset(coeff * MinOf(var));
    RemoveVariableFromObjective(var);
    return kOk;
  }

  const AffineRelation::Relation r = GetAffineRelation(var);
  if (r.representative == var) return kOk;

  const int64_t old_rep_coeff = ObjectiveCoeff(r.representative);
  RemoveVariableFromObjective(var);

  // After we removed the variable from the objective it might have become an
  // unused affine variable. Add it to the list of variables to check so we
  // reprocess it.
  domains_.MarkModified(var);

  // Do the substitution.
  AddToObjectiveOffset(coeff * r.offset);
  const int64_t new_coeff =
      objective_.AddTermRaw(r.representative, coeff * r.coeff, &graph_);

  // Process new term.
  if (new_coeff != 0 && IsFixed(r.representative)) {
    RemoveVariableFromObjective(r.representative);
    AddToObjectiveOffset(new_coeff * MinOf(r.representative));
  }

  // Keep the objective overflow sums up to date. Note that the substitution
  // cannot be refused here, so we do not check the result.
  objective_.UpdateOverflowSumsForTerm(domains_, var, coeff, 0);
  objective_.UpdateOverflowSumsForTerm(domains_, r.representative,
                                       old_rep_coeff,
                                       ObjectiveCoeff(r.representative));
  return kOk;
}

FeasibilityStatus PresolveContext::CanonicalizeObjective(bool simplify_domain) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  objective_.MarkProtoStale();

  // We replace each entry by its affine representative.
  // Note that the non-deterministic loop is fine, but because we iterate
  // on the map while modifying it, it is safer to do a copy rather than to
  // try to handle that in one pass.
  {
    DeterministicTimer<{.scale = 2.0e-07}> timer(time_limit_,
                                                 objective_.Map().size());
    auto& entries = objective_.tmp_entries();
    entries.clear();
    for (const auto& entry : objective_.Map()) {
      entries.push_back(entry);
    }

    // TODO(user): This is a bit duplicated with the presolve linear code.
    // We also do not propagate back any domain restriction from the objective
    // to the variables if any.
    for (const auto& entry : entries) {
      if (CanonicalizeOneObjectiveVariable(entry.first).unsat()) {
        return kUnsat;
      }
    }
  }

  DeterministicTimer<{.scale = 1.5e-07}> timer(time_limit_,
                                               objective_.Map().size());
  // We only compute the min/max activity.
  // This doesn't require to sort to be deterministic, and should be good
  // enough in most situations.
  int64_t min_activity = 0;
  int64_t max_activity = 0;
  int64_t gcd(0);
  for (const auto [var, coeff] : objective_.Map()) {
    const Domain d = DomainOf(var);
    gcd = std::gcd(gcd, std::abs(coeff));
    if (coeff > 0) {
      min_activity += d.Min() * coeff;
      max_activity += d.Max() * coeff;
    } else {
      min_activity += d.Max() * coeff;
      max_activity += d.Min() * coeff;
    }
  }
  Domain implied_domain(min_activity, max_activity);

  // This is the new domain.
  // Note that the domain never includes the offset.
  objective_.IntersectDomainWithImplied(implied_domain, simplify_domain);

  // Maybe divide by GCD.
  if (gcd > 1) {
    objective_.DivideByGcd(gcd);
    if (objective_.ObjectiveDomain().IsEmpty()) {
      return NotifyUnsat("empty objective domain");
    }

    // It is important to update the implied_domain for the "is constraining"
    // test below.
    implied_domain = implied_domain.InverseMultiplicationBy(gcd);
  }

  if (objective_.ObjectiveDomain().IsEmpty()) {
    return NotifyUnsat("empty objective domain");
  }

  // If the objective domain is fixed to a single value, extract the linear
  // equality constraint (or fix the variable if singleton) and collapse the
  // objective to a constant.
  if (params_.cp_model_presolve() && objective_.ObjectiveDomain().IsFixed() &&
      !objective_.Map().empty()) {
    const int64_t fixed_value = objective_.ObjectiveDomain().FixedValue();
    if (objective_.Map().size() == 1) {
      const auto [var, coeff] = *objective_.Map().begin();
      DCHECK_EQ(std::abs(coeff), 1);
      if (IntersectDomainWith(var, Domain(coeff * fixed_value)).unsat()) {
        return kUnsat;
      }
      UpdateRuleStats("objective: fixed singleton objective domain");
    } else {
      auto& entries = objective_.tmp_entries();
      entries.assign(objective_.Map().begin(), objective_.Map().end());
      absl::c_sort(entries);
      const int64_t sign = entries[0].second < 0 ? -1 : 1;
      AddConstraint([&entries, sign, fixed_value](ConstraintProto* new_ct) {
        LinearConstraintProto* lin = new_ct->mutable_linear();
        for (const auto [var, coeff] : entries) {
          lin->add_vars(var);
          lin->add_coeffs(sign * coeff);
        }
        lin->add_domain(sign * fixed_value);
        lin->add_domain(sign * fixed_value);
      });
      UpdateRuleStats("objective: fixed objective domain extracted as linear");
    }
    objective_.FixToConstant(&graph_);
    return kOk;
  }

  // Recompute the objective overflow sums after canonicalizing variables and
  // dividing by GCD. This also makes them exact again.
  objective_.RecomputeOverflowSums(domains_);

  // Detect if the objective domain does not limit the "optimal" objective
  // value. If this is true, then we can apply any reduction that reduces the
  // objective value without any issues.
  objective_.UpdateDomainIsConstraining(implied_domain);
  if (objective_.DomainIsConstraining()) {
    VLOG(3) << "objective domain is constraining: size: "
            << objective_.Map().size()
            << ", implied: " << implied_domain.ToString()
            << " objective: " << objective_.ObjectiveDomain().ToString();
  }
  return kOk;
}

FeasibilityStatus PresolveContext::RecomputeSingletonObjectiveDomain() {
  CHECK_EQ(objective_.Map().size(), 1);
  const int var = objective_.Map().begin()->first;
  const int64_t coeff = objective_.Map().begin()->second;

  // Transfer all the info to the domain of var.
  if (IntersectDomainWith(
          var, objective_.ObjectiveDomain().InverseMultiplicationBy(coeff))
          .unsat()) {
    return kUnsat;
  }

  // Recompute a correct and non-constraining objective domain.
  objective_.SetSingletonDomain(
      DomainOf(var).ContinuousMultiplicationBy(coeff));
  return kOk;
}

void PresolveContext::RemoveVariableFromObjective(int var) {
  objective_.RemoveVariable(var, &graph_);
}

void PresolveContext::AddToObjective(int var, int64_t value) {
  CHECK_GE(var, 0);
  if (!domains_.empty()) {
    DCHECK(VariableIsActiveRepresentative(var));
  }
  objective_.AddToVariable(var, value, domains_, &graph_);
}

void PresolveContext::AddLiteralToObjective(int ref, int64_t value) {
  if (RefIsPositive(ref)) {
    AddToObjective(ref, value);
  } else {
    AddToObjectiveOffset(value);
    AddToObjective(PositiveRef(ref), -value);
  }
}

bool PresolveContext::AddToObjectiveOffset(int64_t delta) {
  return objective_.AddToOffset(delta);
}

bool PresolveContext::CanSubstituteEncodedVariableInObjective(
    int var, int64_t base_value, absl::Span<const int64_t> encoded_values) {
  CHECK_GE(var, 0);
  const auto it = objective_.Map().find(var);
  if (it == objective_.Map().end()) return true;

  const int64_t coeff_in_objective = it->second;
  if (coeff_in_objective == kint64min || base_value == kint64min) return false;
  const int64_t multiplier = -coeff_in_objective;

  auto& deltas = objective_.tmp_deltas();
  deltas.clear();
  deltas.push_back({var, -coeff_in_objective});
  int64_t rhs_value = -base_value;
  int64_t fresh_min_sum = 0;
  int64_t fresh_max_sum = 0;
  const bool is_size_two = DomainOf(var).Size() == 2;
  const int64_t var_min = MinOf(var);
  const int64_t var_max = MaxOf(var);

  for (const int64_t value : encoded_values) {
    const int64_t coeff = CapSub(value, base_value);
    if (AtMinOrMaxInt64(coeff)) return false;
    if (coeff == 0) continue;

    int64_t product = 0;
    if (operations_research::MulIntoOverflow(coeff, multiplier, &product)) {
      return false;
    }

    int lit = 0;
    bool has_lit = HasVarValueEncoding(var, value, &lit);
    if (!has_lit && is_size_two) {
      const int64_t other_value = value == var_min ? var_max : var_min;
      if (HasVarValueEncoding(var, other_value, &lit)) {
        lit = NegatedRef(lit);
        has_lit = true;
      }
    }

    if (has_lit) {
      if (RefIsPositive(lit)) {
        deltas.push_back({lit, -product});
      } else {
        if (SubIntoOverflow(rhs_value, coeff, &rhs_value)) return false;
        deltas.push_back({PositiveRef(lit), product});
      }
    } else {
      // GetOrCreateVarValueEncoding() will create a new Boolean in [0, 1] with
      // zero existing objective coefficient. For a size-2 domain, it encodes
      // var_max positively and var_min as its negation.
      const bool is_negated = is_size_two && value == var_min;
      if (is_negated && SubIntoOverflow(rhs_value, coeff, &rhs_value)) {
        return false;
      }
      const int64_t obj_delta = is_negated ? product : -product;
      const auto contributions =
          LinearOverflowChecker::TermContributions(obj_delta, 0, 1);
      if (!contributions.has_value() ||
          AddIntoOverflow(contributions->first, &fresh_min_sum) ||
          AddIntoOverflow(contributions->second, &fresh_max_sum)) {
        return false;
      }
    }
  }

  int64_t offset_delta = 0;
  if (operations_research::MulIntoOverflow(rhs_value, multiplier,
                                           &offset_delta) ||
      AtMinOrMaxInt64(offset_delta)) {
    return false;
  }
  int64_t new_offset = objective_.IntegerBeforeOffset();
  if (AddIntoOverflow(offset_delta, &new_offset)) return false;

  int64_t sum_min = 0;
  int64_t sum_max = 0;
  if (!objective_.ComputeOverflowSums(domains_, &deltas, offset_delta, &sum_min,
                                      &sum_max)) {
    return false;
  }
  if (AddIntoOverflow(fresh_min_sum, &sum_min) ||
      AddIntoOverflow(fresh_max_sum, &sum_max) || AtMinOrMaxInt64(sum_min) ||
      AtMinOrMaxInt64(sum_max)) {
    return false;
  }
  const LinearOverflowChecker checker{.sum_min = sum_min, .sum_max = sum_max};
  return checker.SumsAreValid() && checker.CheckOffset(new_offset);
}

ChangeStatus PresolveContext::SubstituteVariableInObjective(
    int var_in_equality, int64_t coeff_in_equality,
    const ConstraintProto& equality,
    bool substitution_does_not_change_objective_domain) {
  CHECK(equality.enforcement_literal().empty());
  CHECK_GE(var_in_equality, 0);

  // We can only "easily" substitute if the objective coefficient is a multiple
  // of the one in the constraint.
  const int64_t coeff_in_objective = objective_.Map().at(var_in_equality);
  if (coeff_in_objective == kint64min) return kUnchanged;
  CHECK_NE(coeff_in_equality, 0);
  CHECK_EQ(coeff_in_objective % coeff_in_equality, 0);

  const int64_t multiplier = coeff_in_objective / coeff_in_equality;

  // Abort if the new objective might violate our overflow preconditions, as
  // checked by PossibleIntegerOverflow() in ValidateObjective().
  auto& deltas = objective_.tmp_deltas();
  deltas.clear();
  deltas.push_back({var_in_equality, -coeff_in_objective});
  for (int i = 0; i < equality.linear().vars().size(); ++i) {
    const int var = equality.linear().vars(i);
    if (var == var_in_equality) continue;
    const int64_t coeff = equality.linear().coeffs(i);
    int64_t delta;
    if (operations_research::MulIntoOverflow(coeff, multiplier, &delta)) {
      return kUnchanged;
    }
    deltas.push_back({var, -delta});
  }
  // Compute the objective offset change.
  const Domain rhs = ReadDomainFromProto(equality.linear());
  DCHECK_EQ(rhs.Min(), rhs.Max());
  CHECK(!rhs.IsEmpty());
  int64_t offset_delta = 0;
  if (operations_research::MulIntoOverflow(rhs.Min(), multiplier,
                                           &offset_delta)) {
    return kUnchanged;
  }

  int64_t new_sum_min;
  int64_t new_sum_max;
  if (!objective_.ComputeOverflowSums(domains_, &deltas, offset_delta,
                                      &new_sum_min, &new_sum_max)) {
    return kUnchanged;
  }

  // We also need to make sure the integer_offset will not overflow.
  if (!AddToObjectiveOffset(offset_delta)) return kUnchanged;
  objective_.MarkProtoStale();
  objective_.SetOverflowSums(new_sum_min, new_sum_max);

  // Perform the substitution.
  for (int i = 0; i < equality.linear().vars().size(); ++i) {
    const int var = equality.linear().vars(i);
    const int64_t coeff = equality.linear().coeffs(i);
    if (var == var_in_equality) continue;
    DCHECK(VariableIsActiveRepresentative(var));
    objective_.AddTermRaw(var, -coeff * multiplier, &graph_);
  }
  RemoveVariableFromObjective(var_in_equality);

  // If the objective is small enough, recompute the value of
  // DomainIsConstraining(), otherwise we just assume it to be true. This uses
  // the updated objective map.
  if (objective_.Map().size() < 256) {
    Domain implied_domain(0);

    // We need to sort the entries to be deterministic.
    auto& entries = objective_.tmp_entries();
    entries.clear();
    for (const auto& entry : objective_.Map()) {
      entries.push_back(entry);
    }
    absl::c_sort(entries);
    for (const auto& entry : entries) {
      const int var = entry.first;
      const int64_t coeff = entry.second;
      implied_domain =
          implied_domain.AdditionWith(DomainOf(var).MultiplicationBy(coeff))
              .RelaxIfTooComplex();
    }

    // This is the new domain.
    // Note that the domain never includes the offset.
    objective_.IntersectDomainWithImplied(implied_domain,
                                          /*simplify_domain=*/true);

    if (objective_.ObjectiveDomain().IsEmpty()) {
      return NotifyUnsat("empty objective domain");
    }

    // Detect if the objective domain does not limit the "optimal" objective
    // value. If this is true, then we can apply any reduction that reduces the
    // objective value without any issues.
    objective_.UpdateDomainIsConstraining(implied_domain);
    if (objective_.DomainIsConstraining()) {
      VLOG(3) << "objective domain is constraining: size: "
              << objective_.Map().size()
              << ", implied: " << implied_domain.ToString()
              << " objective: " << objective_.ObjectiveDomain().ToString();
    }
  } else if (!substitution_does_not_change_objective_domain) {
    objective_.SetDomainIsConstraining(true);
  }

  return kModified;
}

bool PresolveContext::ExploitExactlyOneInObjective(
    absl::Span<const int> exactly_one) {
  return objective_.ExploitExactlyOne(exactly_one, domains_, &graph_,
                                      time_limit_);
}

bool PresolveContext::ShiftCostInExactlyOne(absl::Span<const int> exactly_one,
                                            int64_t shift) {
  return objective_.ShiftCostInExactlyOne(exactly_one, shift, domains_,
                                          &graph_);
}

void PresolveContext::WriteObjectiveToProto() const {
  objective_.WriteToProto(working_model_, time_limit_);
}

void PresolveContext::WriteVariableDomainsToProto() const {
  DeterministicTimer<{.scale = 1.9e-08, .offset = 3.0e-07}> timer(
      time_limit_, working_model_->variables_size());
  for (int i = 0; i < working_model_->variables_size(); ++i) {
    FillDomainInProto(DomainOf(i), working_model_->mutable_variables(i));
  }
}

int PresolveContext::GetOrCreateReifiedPrecedenceLiteral(
    const LinearExpressionProto& time_i, const LinearExpressionProto& time_j,
    int active_i, int active_j) {
  CHECK(!LiteralIsFalse(active_i));
  CHECK(!LiteralIsFalse(active_j));
  DCHECK(ExpressionIsAffine(time_i));
  DCHECK(ExpressionIsAffine(time_j));

  const std::tuple<int, int64_t, int, int64_t, int64_t, int, int> key =
      GetReifiedPrecedenceKey(time_i, time_j, active_i, active_j);
  const auto& it = reified_precedences_cache_.find(key);
  if (it != reified_precedences_cache_.end()) return it->second.Get(this);

  const int result = NewBoolVar("precedences");
  reified_precedences_cache_[key] = SavedLiteral(result);

  solution_crush_.SetVarToReifiedPrecedenceLiteral(result, time_i, time_j,
                                                   active_i, active_j);

  if (!IsFixed(time_i) && !IsFixed(time_j)) {
    DCHECK(!PossibleIntegerOverflow({time_i.vars(0), time_j.vars(0)},
                                    {-time_i.coeffs(0), time_j.coeffs(0)}));
  }

  // result => (time_i <= time_j) && active_i && active_j.
  const int64_t offset =
      (IsFixed(time_i) ? FixedValue(time_i) : time_i.offset()) -
      (IsFixed(time_j) ? FixedValue(time_j) : time_j.offset());
  const bool time_i_fixed = IsFixed(time_i);
  const bool time_j_fixed = IsFixed(time_j);
  AddConstraint([&](ConstraintProto* new_ct) {
    new_ct->add_enforcement_literal(result);
    if (!time_i_fixed) {
      new_ct->mutable_linear()->add_vars(time_i.vars(0));
      new_ct->mutable_linear()->add_coeffs(-time_i.coeffs(0));
    }
    if (!time_j_fixed) {
      new_ct->mutable_linear()->add_vars(time_j.vars(0));
      new_ct->mutable_linear()->add_coeffs(time_j.coeffs(0));
    }
    new_ct->mutable_linear()->add_domain(offset);
    new_ct->mutable_linear()->add_domain(kint64max);
  });

  if (!LiteralIsTrue(active_i)) {
    AddImplication(result, active_i);
  }
  if (!LiteralIsTrue(active_j) && active_i != active_j) {
    AddImplication(result, active_j);
  }

  // Not(result) && active_i && active_j => (time_i > time_j)
  {
    const bool active_i_true = LiteralIsTrue(active_i);
    const bool active_j_true = LiteralIsTrue(active_j);
    AddConstraint([&](ConstraintProto* new_ct) {
      if (!time_i_fixed) {
        new_ct->mutable_linear()->add_vars(time_i.vars(0));
        new_ct->mutable_linear()->add_coeffs(-time_i.coeffs(0));
      }
      if (!time_j_fixed) {
        new_ct->mutable_linear()->add_vars(time_j.vars(0));
        new_ct->mutable_linear()->add_coeffs(time_j.coeffs(0));
      }
      new_ct->mutable_linear()->add_domain(kint64min);
      new_ct->mutable_linear()->add_domain(offset - 1);

      new_ct->add_enforcement_literal(NegatedRef(result));
      if (!active_i_true) {
        new_ct->add_enforcement_literal(active_i);
      }
      if (!active_j_true && active_i != active_j) {
        new_ct->add_enforcement_literal(active_j);
      }
    });
  }

  // This is redundant but should improve performance.
  //
  // If GetOrCreateReifiedPrecedenceLiteral(time_j, time_i, active_j, active_i)
  // (the reverse precedence) has been called too, then we can link the two
  // precedence literals, and the two active literals together.
  const auto& rev_it = reified_precedences_cache_.find(
      GetReifiedPrecedenceKey(time_j, time_i, active_j, active_i));
  if (rev_it != reified_precedences_cache_.end()) {
    const int rev_lit = rev_it->second.Get(this);
    const bool active_i_true = LiteralIsTrue(active_i);
    const bool active_j_true = LiteralIsTrue(active_j);
    AddConstraint([&](ConstraintProto* new_ct) {
      auto* const bool_or = new_ct->mutable_bool_or();
      bool_or->add_literals(result);
      bool_or->add_literals(rev_lit);
      if (!active_i_true) {
        bool_or->add_literals(NegatedRef(active_i));
      }
      if (!active_j_true) {
        bool_or->add_literals(NegatedRef(active_j));
      }
    });
  }

  return result;
}

std::tuple<int, int64_t, int, int64_t, int64_t, int, int>
PresolveContext::GetReifiedPrecedenceKey(const LinearExpressionProto& time_i,
                                         const LinearExpressionProto& time_j,
                                         int active_i, int active_j) {
  const int var_i = IsFixed(time_i) ? kint32min : time_i.vars(0);
  const int64_t coeff_i = IsFixed(time_i) ? 0 : time_i.coeffs(0);
  const int var_j = IsFixed(time_j) ? kint32min : time_j.vars(0);
  const int64_t coeff_j = IsFixed(time_j) ? 0 : time_j.coeffs(0);
  const int64_t offset =
      (IsFixed(time_i) ? FixedValue(time_i) : time_i.offset()) -
      (IsFixed(time_j) ? FixedValue(time_j) : time_j.offset());
  // In all formulas, active_i and active_j are symmetrical, we can sort the
  // active literals.
  if (active_j < active_i) std::swap(active_i, active_j);
  return std::make_tuple(var_i, coeff_i, var_j, coeff_j, offset, active_i,
                         active_j);
}

void PresolveContext::ClearPrecedenceCache() {
  reified_precedences_cache_.clear();
}

std::optional<std::pair<int64_t, int64_t>>
PresolveContext::ComputeMinMaxActivityIfOverflowSafe(
    absl::Span<const int> vars, absl::Span<const int64_t> coeffs) const {
  DCHECK_EQ(vars.size(), coeffs.size());
  LinearOverflowChecker checker;
  for (int i = 0; i < vars.size(); ++i) {
    const int var = vars[i];
    CHECK(RefIsPositive(var));
    if (domains_.DomainIsEmpty(var)) return std::nullopt;
    if (!checker.AddTerm(coeffs[i], MinOf(var), MaxOf(var))) {
      return std::nullopt;
    }
  }
  return std::make_pair(checker.sum_min, checker.sum_max);
}

bool PresolveContext::PossibleIntegerOverflow(absl::Span<const int> vars,
                                              absl::Span<const int64_t> coeffs,
                                              int64_t offset,
                                              int64_t limit) const {
  const std::optional<std::pair<int64_t, int64_t>> activity =
      ComputeMinMaxActivityIfOverflowSafe(vars, coeffs);
  if (!activity.has_value()) return true;
  LinearOverflowChecker checker{
      .sum_min = activity->first, .sum_max = activity->second, .limit = limit};
  return !checker.SumsAreValid() || !checker.CheckOffset(offset);
}

void PresolveContext::LogInfo() {
  SOLVER_LOG(logger_, "");
  SOLVER_LOG(logger_, "Presolve summary:");
  SOLVER_LOG(logger_, "  - ", NumAffineRelations(),
             " affine relations were detected.");
  absl::btree_map<std::string, int> sorted_rules(stats_by_rule_name_.begin(),
                                                 stats_by_rule_name_.end());
  for (const auto& entry : sorted_rules) {
    if (entry.second == 1) {
      SOLVER_LOG(logger_, "  - rule '", entry.first, "' was applied 1 time.");
    } else {
      SOLVER_LOG(logger_, "  - rule '", entry.first, "' was applied ",
                 FormatCounter(entry.second), " times.");
    }
  }
}

// Load the constraints in a local model.
//
// TODO(user): The model we load does not contain affine relations! But
// ideally we should be able to remove all of them once we allow more complex
// constraints to contain linear expressions.
//
// TODO(user): remove code duplication with cp_model_solver. Here we also do
// not run the heuristic to decide which variable to fully encode.
//
// TODO(user): Maybe do not load slow-to-propagate constraints? For instance
// we do not use any linear relaxation here.
FeasibilityStatus LoadModelForProbing(PresolveContext* context,
                                      Model* local_model) {
  // Update the domain in the current CpModelProto.
  context->WriteVariableDomainsToProto();
  const CpModelProto& model_proto = context->WorkingModel();
  // Adapt some of the parameters during this probing phase.
  SatParameters local_params = context->params();
  local_params.set_use_implied_bounds(false);
  return LoadModelForPresolve(model_proto, std::move(local_params), context,
                              local_model, "probing");
}

FeasibilityStatus LoadModelForPresolve(const CpModelProto& model_proto,
                                       SatParameters params,
                                       PresolveContext* context,
                                       Model* local_model,
                                       absl::string_view name_for_logging) {
  *local_model->GetOrCreate<SatParameters>() = std::move(params);
  local_model->GetOrCreate<TimeLimit>()->MergeWithGlobalTimeLimit(
      context->time_limit());
  auto random = std::make_unique<ModelRandomGenerator>(context->random());
  local_model->Register(random.get());
  local_model->TakeOwnership(random.release());
  local_model->Register<SharedAutomatonCache>(context->automaton_cache());
  auto* encoder = local_model->GetOrCreate<IntegerEncoder>();
  encoder->DisableImplicationBetweenLiteral();
  auto* mapping = local_model->GetOrCreate<CpModelMapping>();

  // Important: Because the model_proto does not contain affine relations or the
  // objective, we cannot call DetectOptionalVariables()! This might wrongly
  // detect optionality and derive bad conclusions.
  LoadVariables(model_proto, /*view_all_booleans_as_integers=*/false,
                local_model);
  ExtractEncoding(model_proto, local_model);
  auto* sat_solver = local_model->GetOrCreate<SatSolver>();
  if (sat_solver->ModelIsUnsat()) {
    return context->NotifyUnsat(
        absl::StrCat("Initial loading for ", name_for_logging));
  }
  for (const ConstraintProto& ct : model_proto.constraints()) {
    if (mapping->ConstraintIsAlreadyLoaded(&ct)) continue;
    CHECK(LoadConstraint(model_proto, ct, local_model));
    if (sat_solver->ModelIsUnsat()) {
      return context->NotifyUnsat(
          absl::StrCat("after loading constraint during ", name_for_logging,
                       " ", ProtobufShortDebugString(ct)));
    }
  }
  encoder->AddAllImplicationsBetweenAssociatedLiterals();
  if (sat_solver->ModelIsUnsat()) {
    return context->NotifyUnsat(
        absl::StrCat("after adding implications during ", name_for_logging));
  }
  if (!sat_solver->Propagate()) {
    return context->NotifyUnsat("during probing initial propagation");
  }

  return kOk;
}

PresolveContext::MergedLinearConstraintView
PresolveContext::BuildMergedLinearConstraintView(
    const LinearConstraintProto& linear) const {
  DeterministicTimer<{.scale = 3.1e-08, .offset = 6.7e-08}> timer(
      time_limit_, linear.vars().size());
  std::vector<CanonicalTerm> terms;
  int64_t min_activity = 0;
  int64_t max_activity = 0;
  const int num_terms = linear.vars().size();
  for (int i = 0; i < num_terms; ++i) {
    const int var = linear.vars(i);
    const int64_t coeff = linear.coeffs(i);
    const int64_t min_val = MinOf(var);
    const int64_t max_val = MaxOf(var);
    min_activity += (coeff > 0) ? coeff * min_val : coeff * max_val;
    max_activity += (coeff > 0) ? coeff * max_val : coeff * min_val;
    const int64_t range = max_val - min_val;
    if (range == 0) continue;
    const int64_t magnitude = std::abs(coeff);
    if (!terms.empty() && magnitude == terms.back().magnitude) {
      terms.back().range += range;
    } else {
      terms.push_back({range, magnitude});
    }
  }
  if (terms.size() > 1) {
    absl::c_sort(terms, [](const CanonicalTerm& a, const CanonicalTerm& b) {
      return a.magnitude < b.magnitude;
    });

    int new_size = 1;
    for (int i = 1; i < terms.size(); ++i) {
      if (terms[i].magnitude == terms[new_size - 1].magnitude) {
        terms[new_size - 1].range += terms[i].range;
      } else {
        terms[new_size++] = terms[i];
      }
    }
    terms.resize(new_size);
  }

  CHECK_EQ(linear.domain().size(), 2);
  const int64_t ct_lb = linear.domain(0);
  int64_t ct_ub = linear.domain(1);
  if (ct_lb > max_activity || ct_ub < min_activity) return {.lb = 1, .ub = 0};
  if (ct_ub > max_activity) ct_ub = max_activity;
  return {
      .terms = std::move(terms),
      .lb = ct_lb > min_activity ? ct_lb - min_activity : 0,
      .ub = ct_ub > min_activity ? ct_ub - min_activity : 0,
      .max_variation = max_activity - min_activity,
  };
}

template <typename ProtoWithVarsAndCoeffs, typename PresolveContextT>
ModificationStatus CanonicalizeLinearExpressionInternal(
    absl::Span<const int> enforcements, ProtoWithVarsAndCoeffs* proto,
    int64_t* offset, std::vector<std::pair<int, int64_t>>* tmp_terms,
    PresolveContextT* context) {
  // First regroup the terms on the same variables and sum the fixed ones.
  //
  // TODO(user): Add a quick pass to skip most of the work below if the
  // constraint is already in canonical form?
  tmp_terms->clear();
  int64_t sum_of_fixed_terms = 0;
  bool remapped = false;
  const int old_size = proto->vars().size();
  DCHECK_EQ(old_size, proto->coeffs().size());
  for (int i = 0; i < old_size; ++i) {
    // Remove fixed variable and take affine representative.
    //
    // Note that we need to do that before we test for equality with an
    // enforcement (they should already have been mapped).
    int new_var;
    int64_t new_coeff;
    {
      const int var = proto->vars(i);
      DCHECK_GE(var, 0);
      const int64_t coeff = proto->coeffs(i);
      if (coeff == 0) continue;

      if (context->IsFixed(var)) {
        sum_of_fixed_terms += coeff * context->FixedValue(var);
        continue;
      }

      const AffineRelation::Relation r = context->GetAffineRelation(var);
      if (r.representative != var) {
        remapped = true;
        sum_of_fixed_terms += coeff * r.offset;
      }

      new_var = r.representative;
      new_coeff = coeff * r.coeff;
      if (context->IsFixed(new_var)) {
        sum_of_fixed_terms += new_coeff * context->FixedValue(new_var);
        continue;
      }
    }

    // TODO(user): Avoid the quadratic loop for the corner case of many
    // enforcement literals (this should be pretty rare though).
    bool removed = false;
    for (const int enf : enforcements) {
      if (new_var == PositiveRef(enf)) {
        if (RefIsPositive(enf)) {
          // If the constraint is enforced, we can assume the variable is at 1.
          sum_of_fixed_terms += new_coeff;
        } else {
          // We can assume the variable is at zero.
        }
        removed = true;
        break;
      }
    }
    if (removed) {
      context->UpdateRuleStats("linear: enforcement literal in expression");
      continue;
    }

    tmp_terms->push_back({new_var, new_coeff});
  }
  proto->clear_vars();
  proto->clear_coeffs();
  {
    const uint64_t n = tmp_terms->size();
    DeterministicTimer<{.scale = 3.4e-10, .offset = 1.0e-09}> timer(
        context->time_limit(), n * absl::bit_width(n));
    absl::c_sort(*tmp_terms);
  }
  int current_var = 0;
  int64_t current_coeff = 0;
  for (const auto& entry : *tmp_terms) {
    CHECK_GE(entry.first, 0);
    if (entry.first == current_var) {
      current_coeff += entry.second;
    } else {
      if (current_coeff != 0) {
        proto->add_vars(current_var);
        proto->add_coeffs(current_coeff);
      }
      current_var = entry.first;
      current_coeff = entry.second;
    }
  }
  if (current_coeff != 0) {
    proto->add_vars(current_var);
    proto->add_coeffs(current_coeff);
  }
  if (remapped) {
    context->UpdateRuleStats("linear: remapped using affine relations");
  }
  if (proto->vars().size() < old_size) {
    context->UpdateRuleStats("linear: fixed or dup variables");
  }
  *offset = sum_of_fixed_terms;
  return ModificationStatus(remapped || proto->vars().size() < old_size);
}

namespace {
bool DomainMatchesProto(const Domain& domain,
                        const LinearConstraintProto& proto) {
  if (proto.domain_size() != 2 * domain.NumIntervals()) return false;
  int i = 0;
  for (const ClosedInterval& interval : domain) {
    if (proto.domain(i) != interval.start ||
        proto.domain(i + 1) != interval.end) {
      return false;
    }
    i += 2;
  }
  return true;
}
}  // namespace

ModificationStatus PresolveContext::CanonicalizeLinearExpression(
    absl::Span<const int> enforcements, LinearExpressionProto* expr) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  int64_t offset = 0;
  const ModificationStatus status = CanonicalizeLinearExpressionInternal(
      enforcements, expr, &offset, &tmp_terms_, this);
  if (offset != 0) {
    expr->set_offset(expr->offset() + offset);
  }
  return status;
}

void PresolveContext::CanonicalizeSearchStrategy() {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  // Note that we properly take into account the sign of the coefficient which
  // will result in the same domain reduction strategy. Moreover, if the
  // variable order is not CHOOSE_FIRST, then we also encode the associated
  // affine transformation in order to preserve the order.
  absl::flat_hash_set<int> used_variables;
  for (DecisionStrategyProto& strategy :
       *working_model_->mutable_search_strategy()) {
    CHECK(strategy.variables().empty());
    if (strategy.exprs().empty()) continue;

    // Canonicalize each expression to use its affine representative.
    for (LinearExpressionProto& expr : *strategy.mutable_exprs()) {
      CanonicalizeLinearExpression(/*enforcements=*/{}, &expr);
    }

    // Remove fixed expressions and affine expressions corresponding to the same
    // variable.
    int new_size = 0;
    for (const LinearExpressionProto& expr : strategy.exprs()) {
      if (IsFixed(expr)) continue;

      const auto [_, inserted] = used_variables.insert(expr.vars(0));
      if (!inserted) continue;

      *strategy.mutable_exprs(new_size++) = expr;
    }
    strategy.mutable_exprs()->DeleteSubrange(new_size,
                                             strategy.exprs_size() - new_size);
  }
}

FeasibilityStatus PresolveContext::CanonicalizeAssumptions() {
  if (!params_.cp_model_presolve()) return kOk;
  if (working_model_->assumptions().empty()) return kOk;
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  DCHECK_EQ(working_model_->assumptions_size(), original_assumptions_.size());

  auto* assumptions = working_model_->mutable_assumptions();
  std::vector<int> old_vars;
  absl::flat_hash_set<int> old_vars_set;
  old_vars.reserve(assumptions->size());
  old_vars_set.reserve(assumptions->size());

  // First propagate any affine relations touching assumption variables so that
  // fixed representatives (or conflicts) are reflected before filtering.
  for (const int lit : *assumptions) {
    const int var = PositiveRef(lit);
    DCHECK(!VariableWasRemoved(var));
    if (old_vars_set.insert(var).second) {
      old_vars.push_back(var);
    }
    if (GetAffineRelation(var).representative != var) {
      if (PropagateAffineRelation(var).unsat()) return kUnsat;
    }
  }

  absl::flat_hash_set<int> new_vars;
  absl::flat_hash_set<int> seen_lits;
  new_vars.reserve(assumptions->size());
  seen_lits.reserve(assumptions->size());

  int new_size = 0;
  for (int i = 0; i < assumptions->size(); ++i) {
    const int lit = (*assumptions)[i];
    const int rep_lit = GetLiteralRepresentative(lit);
    const int rep_var = PositiveRef(rep_lit);
    DCHECK(!VariableWasRemoved(rep_var));
    if (LiteralIsTrue(rep_lit)) {
      UpdateRuleStats("assumptions: true literal");
      continue;
    }
    if (!seen_lits.insert(rep_lit).second) {
      UpdateRuleStats("assumptions: duplicate literal");
      continue;
    }
    if (rep_lit != lit) {
      UpdateRuleStats("assumptions: remapped using affine relations");
    }
    (*assumptions)[new_size] = rep_lit;
    original_assumptions_[new_size] = original_assumptions_[i];
    if (new_vars.insert(rep_var).second && graph_.AssumptionsAreRegistered()) {
      graph_.AddToAssumptions(rep_var);
    }
    ++new_size;
  }
  assumptions->Truncate(new_size);
  original_assumptions_.resize(new_size);

  if (graph_.AssumptionsAreRegistered()) {
    for (const int var : old_vars) {
      if (!new_vars.contains(var)) {
        graph_.RemoveFromAssumptions(var);
        domains_.MarkModified(var);
      }
    }
  }
  return kOk;
}

ChangeStatus PresolveContext::ConstraintCanonicalizer::Canonicalize() {
  DeterministicTimer<{.scale = 0.0e+00, .offset = 6.7e-08}> timer(
      context_->time_limit());
  if (ct_->constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
    if (!ct_->enforcement_literal().empty()) {
      ct_->Clear();
      return kModified;
    }
    return kUnchanged;
  }

  // When LRAT proof checking is enabled with presolve disabled, problem
  // clauses in working_model_ are already recorded in lrat1.bin by
  // ModelCopy and must not be simplified or deleted here without emitting
  // LRAT proof steps.
  if (ct_->constraint_case() == ConstraintProto::kBoolOr &&
      !HasEnforcementLiteral(*ct_) &&
      context_->lrat_proof_handler_ != nullptr &&
      !context_->params_.cp_model_presolve()) {
    return kUnchanged;
  }

  // Generic presolve to exploit variable/literal equivalence.
  ExploitEquivalenceRelations();

  // Generic presolve for reified constraint.
  if (!CanonicalizeEnforcementLiterals()) return ChangeStatus(changed_);

  switch (ct_->constraint_case()) {
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
    case ConstraintProto::ConstraintCase::kDummyConstraint:
    case ConstraintProto::ConstraintCase::kNoOverlap:
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
      break;
    case ConstraintProto::ConstraintCase::kCircuit:
      if (CanonicalizeGraph(/*is_routes=*/false, ct_->mutable_circuit())
              .unsat()) {
        return kUnsat;
      }
      break;
    case ConstraintProto::ConstraintCase::kBoolOr:
      if (CanonicalizeBoolOr().unsat()) return kUnsat;
      break;
    case ConstraintProto::ConstraintCase::kBoolAnd:
      if (CanonicalizeBoolAnd().unsat()) return kUnsat;
      break;
    case ConstraintProto::ConstraintCase::kAtMostOne:
      if (CanonicalizeAtMostOne().unsat()) return kUnsat;
      break;
    case ConstraintProto::ConstraintCase::kExactlyOne:
      if (CanonicalizeExactlyOne().unsat()) return kUnsat;
      break;
    case ConstraintProto::ConstraintCase::kBoolXor:
      if (CanonicalizeBoolXor().unsat()) return kUnsat;
      break;
    case ConstraintProto::ConstraintCase::kLinMax:
      CanonicalizeLinMax();
      break;
    case ConstraintProto::ConstraintCase::kLinear:
      if (CanonicalizeLinear().unsat()) return kUnsat;
      break;
    case ConstraintProto::ConstraintCase::kIntProd:
      CanonicalizeAllExprs();
      SortExpressions(ct_->mutable_int_prod()->mutable_exprs());
      break;
    case ConstraintProto::ConstraintCase::kAllDiff:
      CanonicalizeAllExprs();
      SortExpressions(ct_->mutable_all_diff()->mutable_exprs());
      break;
    case ConstraintProto::ConstraintCase::kRoutes:
      CanonicalizeAllExprs();
      if (CanonicalizeGraph(/*is_routes=*/true, ct_->mutable_routes())
              .unsat()) {
        return kUnsat;
      }
      break;
    case ConstraintProto::ConstraintCase::kReservoir:
      if (CanonicalizeReservoir().unsat()) return kUnsat;
      break;
    case ConstraintProto::ConstraintCase::kIntDiv:
    case ConstraintProto::ConstraintCase::kIntMod:
    case ConstraintProto::ConstraintCase::kInterval:
    case ConstraintProto::ConstraintCase::kElement:
    case ConstraintProto::ConstraintCase::kTable:
    case ConstraintProto::ConstraintCase::kAutomaton:
    case ConstraintProto::ConstraintCase::kCumulative:
    case ConstraintProto::ConstraintCase::kInverse:
      CanonicalizeAllExprs();
      break;
  }
  return ChangeStatus(changed_);
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::DivideLinearByGcd() {
  // Compute the GCD of all coefficients.
  int64_t gcd = 0;
  const int num_vars = ct_->linear().vars().size();
  DeterministicTimer<{.scale = 5.5e-10, .offset = 1.8e-08}> timer(
      context_->time_limit(), num_vars);
  for (int i = 0; i < num_vars; ++i) {
    const int64_t magnitude = std::abs(ct_->linear().coeffs(i));
    gcd = std::gcd(gcd, magnitude);
    if (gcd == 1) break;
  }
  if (gcd > 1) {
    context_->UpdateRuleStats("linear: divide by GCD");
    for (int i = 0; i < num_vars; ++i) {
      ct_->mutable_linear()->set_coeffs(i, ct_->linear().coeffs(i) / gcd);
    }
    const Domain rhs = ReadDomainFromProto(ct_->linear());
    FillDomainInProto(rhs.InverseMultiplicationBy(gcd), ct_->mutable_linear());
    changed_ = true;
    if (ct_->linear().domain_size() == 0) {
      return MarkConstraintAsFalse("linear: not satisfied after GCD");
    }
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeLinear() {
  if (ct_->constraint_case() != ConstraintProto::kLinear) return kOk;
  DeterministicTimer<{.scale = 3.1e-08, .offset = 4.2e-07}> timer(
      context_->time_limit(), ct_->linear().vars().size());

  if (ct_->linear().domain().empty()) {
    return MarkConstraintAsFalse("linear: no domain");
  }

  int64_t offset = 0;
  changed_ |= CanonicalizeLinearExpressionInternal(
                  ct_->enforcement_literal(), ct_->mutable_linear(), &offset,
                  &context_->tmp_terms_, context_)
                  .modified();
  const Domain shifted_domain =
      ReadDomainFromProto(ct_->linear()).AdditionWith(Domain(-offset));
  if (ct_->linear().vars().empty()) {
    if (!shifted_domain.Contains(0)) {
      return MarkConstraintAsFalse("linear: never in domain");
    }
    context_->UpdateRuleStats("linear: always true");
    RemoveConstraint();
    return kOk;
  }

  // A valid linear constraint has min/max activity in this domain, so we
  // shouldn't cut any solution here. This is required so we can safely compare
  // bounds with activity min/max without any overflow.
  DCHECK(!context_->PossibleIntegerOverflow(ct_->linear().vars(),
                                            ct_->linear().coeffs()));
  const Domain clamped_domain =
      shifted_domain.IntersectionWith(Domain(-kint64max / 2, kint64max / 2));
  if (clamped_domain.IsEmpty()) {
    return MarkConstraintAsFalse("linear: never in domain");
  }
  if (!DomainMatchesProto(clamped_domain, ct_->linear())) {
    FillDomainInProto(clamped_domain, ct_->mutable_linear());
    changed_ = true;
  }
  if (DivideLinearByGcd().unsat()) return kUnsat;
  if (ct_->constraint_case() != ConstraintProto::kLinear) return kOk;

  // For duplicate detection, we always make the first coeff positive.
  //
  // TODO(user): Do the same for LinearExpressionProto?
  if (!ct_->linear().coeffs().empty() && ct_->linear().coeffs(0) < 0) {
    for (int64_t& ref_coeff : *ct_->mutable_linear()->mutable_coeffs()) {
      ref_coeff = -ref_coeff;
    }
    FillDomainInProto(ReadDomainFromProto(ct_->linear()).Negation(),
                      ct_->mutable_linear());
    changed_ = true;
  }
  if (ct_->linear().vars().size() == 1 && !HasEnforcementLiteral(*ct_)) {
    const int var = ct_->linear().vars(0);
    const Domain rhs = ReadDomainFromProto(ct_->linear());
    context_->UpdateRuleStats("linear1: without enforcement");
    if (context_->IntersectDomainWith(var, rhs).unsat()) return kUnsat;
    RemoveConstraint();
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeBoolOr() {
  DeterministicTimer<{.scale = 2.2e-08, .offset = 3.1e-08}> timer(
      context_->time_limit(),
      ct_->bool_or().literals().size() + ct_->enforcement_literal().size());

  // Move the enforcement literal inside the clause if any.
  if (HasEnforcementLiteral(*ct_)) {
    context_->UpdateRuleStats("bool_or: removed enforcement literal");
    for (const int literal : ct_->enforcement_literal()) {
      ct_->mutable_bool_or()->add_literals(NegatedRef(literal));
    }
    ct_->clear_enforcement_literal();
    changed_ = true;
  }

  if (context_->lrat_proof_handler_ != nullptr &&
      !context_->params_.cp_model_presolve()) {
    return kOk;
  }

  // Inspects the literals, removes fixed ones, sorts, and handles duplicates
  // and complementary pairs using the sorted order.
  bool changed = false;
  bool removed_fixed_or_dup = false;
  context_->tmp_literals_.clear();
  for (const int literal : ct_->bool_or().literals()) {
    if (context_->LiteralIsFalse(literal)) {
      changed = true;
      removed_fixed_or_dup = true;
      continue;
    }
    if (context_->LiteralIsTrue(literal)) {
      context_->UpdateRuleStats("bool_or: always true");
      RemoveConstraint();
      return kOk;
    }
    context_->tmp_literals_.push_back(literal);
  }

  if (!absl::c_is_sorted(context_->tmp_literals_)) {
    absl::c_sort(context_->tmp_literals_);
    changed = true;
  }
  int write = 0;
  for (const int literal : context_->tmp_literals_) {
    if (write > 0 && context_->tmp_literals_[write - 1] == literal) {
      changed = true;
      removed_fixed_or_dup = true;
      continue;
    }
    context_->tmp_literals_[write++] = literal;
  }
  context_->tmp_literals_.resize(write);

  if (SortedLiteralsHaveOppositePair(context_->tmp_literals_)) {
    context_->UpdateRuleStats("bool_or: always true");
    RemoveConstraint();
    return kOk;
  }

  if (context_->tmp_literals_.empty()) {
    context_->UpdateRuleStats("bool_or: empty");
    return context_->NotifyUnsat();
  }
  if (context_->tmp_literals_.size() == 1) {
    context_->UpdateRuleStats("bool_or: only one literal");
    if (context_->SetLiteralToTrue(context_->tmp_literals_[0]).unsat()) {
      return kUnsat;
    }
    RemoveConstraint();
    return kOk;
  }

  if (removed_fixed_or_dup) {
    context_->UpdateRuleStats("bool_or: fixed literals");
  }
  if (changed) {
    ct_->mutable_bool_or()->mutable_literals()->Assign(
        context_->tmp_literals_.begin(), context_->tmp_literals_.end());
    changed_ = true;
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeBoolAnd() {
  DeterministicTimer<{.scale = 2.4e-08, .offset = 3.7e-08}> timer(
      context_->time_limit(), ct_->bool_and().literals().size());

  if (!HasEnforcementLiteral(*ct_)) {
    context_->UpdateRuleStats("bool_and: non-reified");
    for (const int literal : ct_->bool_and().literals()) {
      if (context_->SetLiteralToTrue(literal).unsat()) return kUnsat;
    }
    RemoveConstraint();
    return kOk;
  }

  bool changed = false;
  bool removed_fixed_or_dup = false;
  context_->tmp_literals_.clear();
  for (const int literal : ct_->bool_and().literals()) {
    if (context_->LiteralIsFalse(literal)) {
      return MarkConstraintAsFalse("bool_and: always false");
    }
    if (context_->LiteralIsTrue(literal)) {
      changed = true;
      removed_fixed_or_dup = true;
      continue;
    }
    context_->tmp_literals_.push_back(literal);
  }

  if (!absl::c_is_sorted(context_->tmp_literals_)) {
    absl::c_sort(context_->tmp_literals_);
    changed = true;
  }
  {
    int new_size = 0;
    for (const int literal : context_->tmp_literals_) {
      if (new_size > 0 && context_->tmp_literals_[new_size - 1] == literal) {
        changed = true;
        removed_fixed_or_dup = true;
        context_->UpdateRuleStats("bool_and: removed duplicate literal");
        continue;
      }
      context_->tmp_literals_[new_size++] = literal;
    }
    context_->tmp_literals_.resize(new_size);
  }

  const absl::Span<const int> enforcements = ct_->enforcement_literal();
  DCHECK(absl::c_is_sorted(enforcements));
  if (SortedLiteralsHaveOppositeAcross(enforcements, context_->tmp_literals_)) {
    return MarkConstraintAsFalse("bool_and: x => not x");
  }

  {
    int new_size = 0;
    int enf_idx = 0;
    for (const int literal : context_->tmp_literals_) {
      while (enf_idx < enforcements.size() && enforcements[enf_idx] < literal) {
        ++enf_idx;
      }
      if (enf_idx < enforcements.size() && enforcements[enf_idx] == literal) {
        context_->UpdateRuleStats("bool_and: x => x");
        changed = true;
        removed_fixed_or_dup = true;
        continue;
      }
      context_->tmp_literals_[new_size++] = literal;
    }
    context_->tmp_literals_.resize(new_size);
  }

  if (SortedLiteralsHaveOppositePair(context_->tmp_literals_)) {
    return MarkConstraintAsFalse("bool_and: cannot be enforced");
  }

  // Note that this is not the same behavior as a bool_or:
  // - bool_or means "at least one", so it is false if empty.
  // - bool_and means "all literals inside true", so it is true if empty.
  if (context_->tmp_literals_.empty()) {
    RemoveConstraint();
    return kOk;
  }

  if (removed_fixed_or_dup) {
    context_->UpdateRuleStats("bool_and: fixed literals");
  }
  if (changed) {
    ct_->mutable_bool_and()->mutable_literals()->Assign(
        context_->tmp_literals_.begin(), context_->tmp_literals_.end());
    changed_ = true;
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeAtMostOrExactlyOne() {
  const bool is_at_most_one =
      ct_->constraint_case() == ConstraintProto::kAtMostOne;
  const std::string name = is_at_most_one ? "at_most_one: " : "exactly_one: ";
  auto* literals = is_at_most_one
                       ? ct_->mutable_at_most_one()->mutable_literals()
                       : ct_->mutable_exactly_one()->mutable_literals();
  DeterministicTimer<{.scale = 2.2e-08, .offset = 5.5e-08}> timer(
      context_->time_limit(), literals->size());

  // Having a canonical constraint is needed for duplicate detection.
  // This also change how we regroup bool_and.
  if (!absl::c_is_sorted(*literals)) {
    absl::c_sort(*literals);
    changed_ = true;
  }

  // Deal with complementary and duplicate variable references using the sorted
  // order.
  const int comp_var = FindComplementaryVarInSortedLiterals(*literals);
  if (comp_var != -1) {
    int num_positive = 0;
    int num_negative = 0;
    for (const int other : *literals) {
      if (PositiveRef(other) != comp_var) {
        if (context_->SetLiteralToFalse(other).unsat()) return kUnsat;
        context_->UpdateRuleStats(absl::StrCat(name, "x and not(x)"));
      } else if (other == comp_var) {
        ++num_positive;
      } else {
        ++num_negative;
      }
    }

    // This is tricky for the case where the at most one reduce to (lit,
    // not(lit), not(lit)) for instance.
    if (num_positive > 1 && context_->SetLiteralToFalse(comp_var).unsat()) {
      return kUnsat;
    }
    if (num_negative > 1 && context_->SetLiteralToTrue(comp_var).unsat()) {
      return kUnsat;
    }
    RemoveConstraint();
    return kOk;
  }
  for (int i = 1; i < literals->size(); ++i) {
    if (literals->Get(i) == literals->Get(i - 1)) {
      if (context_->SetLiteralToFalse(literals->Get(i)).unsat()) return kUnsat;
      context_->UpdateRuleStats(absl::StrCat(name, "duplicate literals"));
    }
  }

  // Remove fixed variables.
  bool changed = false;
  context_->tmp_literals_.clear();
  for (const int literal : *literals) {
    if (context_->LiteralIsTrue(literal)) {
      context_->UpdateRuleStats(absl::StrCat(name, "satisfied"));
      for (const int other : *literals) {
        if (other != literal) {
          if (context_->SetLiteralToFalse(other).unsat()) return kUnsat;
        }
      }
      RemoveConstraint();
      return kOk;
    }

    if (context_->LiteralIsFalse(literal)) {
      changed = true;
      continue;
    }

    context_->tmp_literals_.push_back(literal);
  }

  if (changed) {
    literals->Clear();
    for (const int lit : context_->tmp_literals_) {
      literals->Add(lit);
    }
    context_->UpdateRuleStats(absl::StrCat(name, "removed literals"));
    changed_ = true;
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeAtMostOne() {
  CHECK(!HasEnforcementLiteral(*ct_));
  if (CanonicalizeAtMostOrExactlyOne().unsat()) return kUnsat;
  if (ct_->constraint_case() != ConstraintProto::kAtMostOne) return kOk;

  // Size zero: ok.
  const auto& literals = ct_->at_most_one().literals();
  if (literals.empty()) {
    context_->UpdateRuleStats("at_most_one: empty or all false");
    RemoveConstraint();
    return kOk;
  }

  // Size one: always satisfied.
  if (literals.size() == 1) {
    context_->UpdateRuleStats("at_most_one: size one");
    RemoveConstraint();
    return kOk;
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeExactlyOne() {
  CHECK(!HasEnforcementLiteral(*ct_));
  if (CanonicalizeAtMostOrExactlyOne().unsat()) return kUnsat;
  if (ct_->constraint_case() != ConstraintProto::kExactlyOne) return kOk;

  // Size zero: UNSAT.
  const auto& literals = ct_->exactly_one().literals();
  if (literals.empty()) {
    return context_->NotifyUnsat("exactly_one: empty or all false");
  }

  // Size one: fix variable.
  if (literals.size() == 1) {
    context_->UpdateRuleStats("exactly_one: size one");
    if (context_->SetLiteralToTrue(literals[0]).unsat()) return kUnsat;
    RemoveConstraint();
    return kOk;
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeBoolXor() {
  auto* literals = ct_->mutable_bool_xor()->mutable_literals();
  const int old_size = literals->size();
  DeterministicTimer<{.scale = 0.0}> timer(context_->time_limit(), old_size);
  int new_size = 0;
  bool changed = false;
  bool odd_parity = false;
  for (int i = 0; i < old_size; ++i) {
    int literal = literals->Get(i);
    if (context_->LiteralIsFalse(literal)) {
      context_->UpdateRuleStats("bool_xor: remove false literal");
      changed = true;
      continue;
    }
    if (context_->LiteralIsTrue(literal)) {
      context_->UpdateRuleStats("bool_xor: remove true literal");
      odd_parity = !odd_parity;
      changed = true;
      continue;
    }
    if (!RefIsPositive(literal)) {
      literal = NegatedRef(literal);
      odd_parity = !odd_parity;
      if (i > 0) changed = true;
    }
    literals->Set(new_size++, literal);
  }
  if (new_size != old_size) {
    literals->Truncate(new_size);
    changed = true;
  }

  if (!absl::c_is_sorted(*literals)) {
    absl::c_sort(*literals);
    changed = true;
  }

  // Cancel pairs of identical positive literals (x ^ x == 0).
  int write = 0;
  for (int i = 0; i < new_size; ++i) {
    const int lit = literals->Get(i);
    if (write > 0 && literals->Get(write - 1) == lit) {
      --write;
    } else {
      literals->Set(write++, lit);
    }
  }
  if (write != new_size) {
    new_size = write;
    literals->Truncate(new_size);
    changed = true;
    if (new_size > 0) {
      context_->UpdateRuleStats("bool_xor: cancel duplicate literal pairs");
    }
  }

  // Filter out variables appearing in `enforcement_literal` in O(n + m) time:
  // `literals` is strictly increasing in positive `var`, while `enforcements`
  // has negated literals in descending `var` order followed by positive
  // literals in ascending `var` order.
  const absl::Span<const int> enforcements = ct_->enforcement_literal();
  DCHECK(absl::c_is_sorted(enforcements));
  if (!enforcements.empty() && new_size > 0) {
    const int first_pos =
        std::lower_bound(enforcements.begin(), enforcements.end(), 0) -
        enforcements.begin();
    int neg_idx = first_pos - 1;
    int pos_idx = first_pos;
    write = 0;
    for (int i = 0; i < new_size; ++i) {
      const int var = literals->Get(i);
      while (neg_idx >= 0 && PositiveRef(enforcements[neg_idx]) < var) {
        --neg_idx;
      }
      if (neg_idx >= 0 && PositiveRef(enforcements[neg_idx]) == var) {
        context_->UpdateRuleStats("bool_xor: remove enforcement literal");
        changed = true;
        continue;
      }
      while (pos_idx < enforcements.size() && enforcements[pos_idx] < var) {
        ++pos_idx;
      }
      if (pos_idx < enforcements.size() && enforcements[pos_idx] == var) {
        context_->UpdateRuleStats("bool_xor: remove enforcement literal");
        odd_parity = !odd_parity;
        changed = true;
        continue;
      }
      literals->Set(write++, var);
    }
    if (write != new_size) {
      new_size = write;
      literals->Truncate(new_size);
    }
  }

  if (new_size == 0) {
    if (!odd_parity) {
      return MarkConstraintAsFalse("bool_xor: always false");
    } else {
      context_->UpdateRuleStats("bool_xor: always true");
      RemoveConstraint();
    }
    return kOk;
  }

  if (odd_parity) {
    literals->Set(0, NegatedRef(literals->Get(0)));
  }

  if (new_size == 1) {
    const int single_lit = literals->Get(0);
    context_->UpdateRuleStats("bool_xor: one active literal");
    if (!HasEnforcementLiteral(*ct_)) {
      if (context_->SetLiteralToTrue(single_lit).unsat()) {
        return kUnsat;
      }
      RemoveConstraint();
      return kOk;
    } else {
      ct_->mutable_bool_or()->clear_literals();
      ct_->mutable_bool_or()->add_literals(single_lit);
      changed_ = true;
      return CanonicalizeBoolOr();
    }
  }

  changed_ |= changed;
  return kOk;
}

void PresolveContext::ConstraintCanonicalizer::CanonicalizeLinMax() {
  CanonicalizeAllExprs();
  SortExpressions(ct_->mutable_lin_max()->mutable_exprs());
}

void PresolveContext::ConstraintCanonicalizer::SortExpressions(
    google::protobuf::RepeatedPtrField<LinearExpressionProto>* exprs) {
  DeterministicTimer<{.scale = 0.0}> timer(context_->time_limit(),
                                           exprs->size());
  if (!absl::c_is_sorted(*exprs, LinearExpressionProtoLessThan)) {
    absl::c_sort(*exprs, LinearExpressionProtoLessThan);
    changed_ = true;
  }
}

void PresolveContext::ConstraintCanonicalizer::ExploitEquivalenceRelations() {
  DeterministicTimer<{.scale = 2.9e-08, .offset = 5.2e-08}> timer(
      context_->time_limit());
  int64_t num_literals = 0;
  // Remap literal and negated literal to their representative.
  ApplyToAllLiteralIndices(
      [this, &num_literals](int* ref) {
        ++num_literals;
        const int rep = context_->GetLiteralRepresentative(*ref);
        if (rep != *ref) {
          changed_ = true;
          *ref = rep;
        }
      },
      ct_);
  timer.Advance(num_literals);
}

bool PresolveContext::ConstraintCanonicalizer::
    CanonicalizeEnforcementLiterals() {
  if (!HasEnforcementLiteral(*ct_)) return true;
  DeterministicTimer<{.scale = 1.7e-08, .offset = 1.5e-08}> timer(
      context_->time_limit(), ct_->enforcement_literal().size());

  auto remove_if_not_interval = [this]() {
    if (ct_->constraint_case() == ConstraintProto::kInterval) {
      MarkOptionalIntervalAsFalse();
    } else {
      RemoveConstraint();
    }
    return false;
  };

  int new_size = 0;
  auto* enforcements = ct_->mutable_enforcement_literal();
  const int old_size = enforcements->size();
  for (const int literal : *enforcements) {
    if (context_->LiteralIsTrue(literal)) {
      // We can remove a literal at true.
      context_->UpdateRuleStats("enforcement: true literal");
      continue;
    }

    if (context_->LiteralIsFalse(literal)) {
      if (ct_->constraint_case() != ConstraintProto::kInterval ||
          ct_->interval().has_start() || ct_->interval().has_end() ||
          ct_->interval().has_size()) {
        context_->UpdateRuleStats("enforcement: false literal");
      }
      return remove_if_not_interval();
    }

    enforcements->Set(new_size++, literal);
  }
  if (new_size != old_size) {
    changed_ = true;
    enforcements->Truncate(new_size);
  }
  if (new_size > 1) {
    if (!absl::c_is_sorted(*enforcements)) {
      absl::c_sort(*enforcements);
      changed_ = true;
    }
    int dedup_size = 1;
    for (int i = 1; i < new_size; ++i) {
      if (enforcements->Get(i) == enforcements->Get(dedup_size - 1)) {
        context_->UpdateRuleStats("enforcement: removed duplicate literal");
        continue;
      }
      enforcements->Set(dedup_size++, enforcements->Get(i));
    }
    if (dedup_size != new_size) {
      enforcements->Truncate(dedup_size);
      changed_ = true;
    }
    if (SortedLiteralsHaveOppositePair(*enforcements)) {
      context_->UpdateRuleStats("enforcement: can never be true");
      return remove_if_not_interval();
    }
  }
  return true;
}

void PresolveContext::ConstraintCanonicalizer::MarkOptionalIntervalAsFalse() {
  DCHECK_EQ(ct_->constraint_case(), ConstraintProto::kInterval);
  CHECK_EQ(ct_->enforcement_literal_size(), 1);
  // Now that we forced the interval to be unperformed we know it will be
  // ignored no matter what it contains as start/end/size, so we can make it
  // trivial. But we cannot remove the interval constraint itself though,
  // because it may be referenced in some no_overlap/no_overlap_2d
  // constraints.
  if (ct_->interval().has_start() || ct_->interval().has_end() ||
      ct_->interval().has_size()) {
    ct_->mutable_interval()->clear_start();
    ct_->mutable_interval()->clear_end();
    ct_->mutable_interval()->clear_size();
    changed_ = true;
  }
}

void PresolveContext::ConstraintCanonicalizer::RemoveConstraint() {
  ct_->Clear();
  changed_ = true;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::MarkConstraintAsFalse(
    absl::string_view reason) {
  if (context_->MarkConstraintAsFalse(ct_, reason).unsat()) return kUnsat;
  changed_ = true;
  return kOk;
}

void PresolveContext::ConstraintCanonicalizer::CanonicalizeAllExprs() {
  DeterministicTimer<{.scale = 3.9e-08, .offset = 3.7e-07}> timer(
      context_->time_limit());
  int64_t num_terms = 0;
  const absl::Span<const int> enf = ct_->enforcement_literal();
  ApplyToAllLinearExpressions(
      [this, enf, &num_terms](LinearExpressionProto* expr) {
        num_terms += expr->vars_size();
        changed_ |=
            context_->CanonicalizeLinearExpression(enf, expr).modified();
      },
      ct_);
  timer.Advance(num_terms);
}

template <typename GraphProto>
FeasibilityStatus PresolveContext::ConstraintCanonicalizer::CanonicalizeGraph(
    bool is_routes, GraphProto* proto) {
  const int num_arcs = proto->literals_size();
  DeterministicTimer<{.scale = 0.0}> timer(context_->time_limit(), num_arcs);
  DCHECK_EQ(proto->tails_size(), num_arcs);
  DCHECK_EQ(proto->heads_size(), num_arcs);
  if (num_arcs == 0) {
    RemoveConstraint();
    return kOk;
  }

  const absl::Span<const int> enforcements = ct_->enforcement_literal();
  if (enforcements.size() > 1) {
    context_->tmp_literal_set_.clear();
    context_->tmp_literal_set_.insert(enforcements.begin(), enforcements.end());
  }
  const auto matches_enforcement = [&](int lit) {
    if (enforcements.empty()) return false;
    if (enforcements.size() == 1) return lit == enforcements[0];
    return context_->tmp_literal_set_.contains(lit);
  };

  bool has_false_arc = false;
  bool has_true_arc = false;
  bool replaced_enforcement = false;
  for (int i = 0; i < num_arcs; ++i) {
    const int lit = proto->literals(i);
    if (context_->LiteralIsFalse(lit) || matches_enforcement(NegatedRef(lit))) {
      has_false_arc = true;
    } else if (matches_enforcement(lit)) {
      proto->set_literals(i, context_->GetTrueLiteral());
      replaced_enforcement = true;
      has_true_arc = true;
    } else if (context_->LiteralIsTrue(lit)) {
      has_true_arc = true;
    }
  }
  if (replaced_enforcement) {
    changed_ = true;
    context_->UpdateRuleStats("enforcement: literal in constraint");
  }

  const int true_lit = has_true_arc ? context_->GetTrueLiteral()
                                    : std::numeric_limits<int>::max();
  if (has_false_arc || has_true_arc) {
    struct NodeDegrees {
      bool has_self_loop = false;
      int in = 0;
      int out = 0;
      int true_in = 0;
      int true_out = 0;
    };
    absl::flat_hash_map<int, NodeDegrees> degrees;
    degrees.reserve(num_arcs);

    int new_size = 0;
    for (int i = 0; i < num_arcs; ++i) {
      const int tail = proto->tails(i);
      const int head = proto->heads(i);
      const int lit = proto->literals(i);
      if (context_->LiteralIsFalse(lit) ||
          matches_enforcement(NegatedRef(lit))) {
        // Ensure endpoints of removed false arcs remain tracked in `degrees` so
        // nodes losing all incident arcs are caught with `in == 0` or
        // `out == 0`.
        degrees.try_emplace(tail, NodeDegrees{});
        degrees.try_emplace(head, NodeDegrees{});
        continue;
      }
      const bool is_true = context_->LiteralIsTrue(lit);
      NodeDegrees& tail_deg = degrees[tail];
      if (tail == head) tail_deg.has_self_loop = true;
      ++tail_deg.out;
      if (is_true) ++tail_deg.true_out;
      NodeDegrees& head_deg = degrees[head];
      ++head_deg.in;
      if (is_true) ++head_deg.true_in;
      proto->set_tails(new_size, tail);
      proto->set_heads(new_size, head);
      if (is_true && lit != true_lit) {
        proto->set_literals(new_size, true_lit);
        changed_ = true;
      } else {
        proto->set_literals(new_size, lit);
      }
      ++new_size;
    }

    for (const auto& [node, deg] : degrees) {
      if (is_routes && node == 0) continue;
      if (deg.in == 0 || deg.out == 0 || deg.true_in > 1 || deg.true_out > 1) {
        return MarkConstraintAsFalse(is_routes
                                         ? "routes: infeasible arc fixing"
                                         : "circuit: infeasible arc fixing");
      }
    }

    if (is_routes) {
      const auto depot_it = degrees.find(0);
      if (depot_it == degrees.end() || depot_it->second.in == 0 ||
          depot_it->second.out == 0) {
        // If the depot (node 0) cannot be entered or exited, no route can be
        // formed and all non-depot nodes must be skipped via self-loops.
        for (const auto& [node, deg] : degrees) {
          if (node != 0 && !deg.has_self_loop) {
            return MarkConstraintAsFalse(
                "routes: empty depot and self-loop missing for node");
          }
        }
        changed_ = true;
        context_->UpdateRuleStats(
            "routes: empty depot, only self-loops allowed");
        if (!HasEnforcementLiteral(*ct_)) {
          for (int i = 0; i < new_size; ++i) {
            if (proto->tails(i) == proto->heads(i)) {
              if (context_->SetLiteralToTrue(proto->literals(i)).unsat())
                return kUnsat;
            } else {
              if (context_->SetLiteralToFalse(proto->literals(i)).unsat())
                return kUnsat;
            }
          }
          RemoveConstraint();
          return kOk;
        }
        std::vector<int> required_literals;
        required_literals.reserve(new_size);
        for (int i = 0; i < new_size; ++i) {
          required_literals.push_back(proto->tails(i) == proto->heads(i)
                                          ? proto->literals(i)
                                          : NegatedRef(proto->literals(i)));
        }
        ct_->mutable_bool_and()->mutable_literals()->Assign(
            required_literals.begin(), required_literals.end());
        return CanonicalizeBoolAnd();
      }
    }

    if (new_size < num_arcs) {
      proto->mutable_tails()->Truncate(new_size);
      proto->mutable_heads()->Truncate(new_size);
      proto->mutable_literals()->Truncate(new_size);
      changed_ = true;
      context_->UpdateRuleStats(is_routes ? "routes: removed false arcs"
                                          : "circuit: removed false arcs");
    }
  }

  // Canonicalize arc order and node numbering so duplicate, node-renamed, or
  // arc-reordered circuit/routes constraints become identical and are caught by
  // DetectDuplicateConstraints(). For routes with `dimensions`, we also permute
  // `dimensions` accordingly.
  const bool has_dimensions = is_routes && !ct_->routes().dimensions().empty();
  absl::flat_hash_map<int, int> old_node_index_to_new;
  if (CanonicalizeGraphArcsAndNodes(
          proto->mutable_tails(), proto->mutable_heads(),
          proto->mutable_literals(), /*keep_node_zero_index=*/is_routes,
          true_lit, has_dimensions ? &old_node_index_to_new : nullptr)) {
    changed_ = true;
    if (has_dimensions) {
      for (RoutesConstraintProto::NodeExpressions& dim :
           *ct_->mutable_routes()->mutable_dimensions()) {
        std::vector<LinearExpressionProto> new_exprs(
            old_node_index_to_new.size());
        for (const auto& [old_node, new_node] : old_node_index_to_new) {
          if (old_node >= 0 && old_node < dim.exprs_size()) {
            new_exprs[new_node] = dim.exprs(old_node);
          }
        }
        dim.mutable_exprs()->Clear();
        for (LinearExpressionProto& expr : new_exprs) {
          *dim.add_exprs() = std::move(expr);
        }
      }
    }
  }
  return kOk;
}

FeasibilityStatus
PresolveContext::ConstraintCanonicalizer::CanonicalizeReservoir() {
  DeterministicTimer<{.scale = 0.0}> timer(
      context_->time_limit(), ct_->reservoir().active_literals_size());
  CanonicalizeAllExprs();
  ReservoirConstraintProto& proto = *ct_->mutable_reservoir();
  const absl::Span<const int> enforcements = ct_->enforcement_literal();
  if (!proto.active_literals().empty()) {
    if (enforcements.size() > 1) {
      context_->tmp_literal_set_.clear();
      context_->tmp_literal_set_.insert(enforcements.begin(),
                                        enforcements.end());
    }
    const auto matches_enforcement = [&](int lit) {
      if (enforcements.empty()) return false;
      if (enforcements.size() == 1) return lit == enforcements[0];
      return context_->tmp_literal_set_.contains(lit);
    };

    const int old_size = proto.time_exprs_size();
    DCHECK_EQ(proto.level_changes_size(), old_size);
    DCHECK_EQ(proto.active_literals_size(), old_size);
    int new_size = 0;
    bool replaced_enforcement = false;
    for (int i = 0; i < old_size; ++i) {
      int lit = proto.active_literals(i);
      if (context_->LiteralIsFalse(lit) ||
          matches_enforcement(NegatedRef(lit))) {
        continue;
      }
      if (matches_enforcement(lit)) {
        lit = context_->GetTrueLiteral();
        replaced_enforcement = true;
      }
      if (new_size != i) {
        proto.mutable_time_exprs()->SwapElements(new_size, i);
        proto.mutable_level_changes()->SwapElements(new_size, i);
      }
      proto.set_active_literals(new_size, lit);
      ++new_size;
    }
    if (replaced_enforcement) {
      changed_ = true;
      context_->UpdateRuleStats("enforcement: literal in constraint");
    }
    if (new_size < old_size) {
      proto.mutable_time_exprs()->DeleteSubrange(new_size, old_size - new_size);
      proto.mutable_level_changes()->DeleteSubrange(new_size,
                                                    old_size - new_size);
      proto.mutable_active_literals()->Truncate(new_size);
      changed_ = true;
      context_->UpdateRuleStats("reservoir: remove inactive events");
    }
  }

  if (proto.time_exprs().empty()) {
    if (proto.min_level() <= 0 && proto.max_level() >= 0) {
      context_->UpdateRuleStats("reservoir: always feasible");
      RemoveConstraint();
    } else {
      return MarkConstraintAsFalse("reservoir: trivially infeasible");
    }
  }
  return kOk;
}

ChangeStatus PresolveContext::CanonicalizeDetachedConstraint(
    ConstraintProto* ct) {
  DCHECK(ConstraintVariablesAreActiveRepresentatives(*ct));
  DCHECK(LinearConstraintDoesNotOverflow(*ct));
  return CanonicalizeConstraint(ct);
}

ChangeStatus PresolveContext::CanonicalizeConstraint(ConstraintProto* ct) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  return ConstraintCanonicalizer(this, ct).Canonicalize();
}

ChangeStatus PresolveContext::CanonicalizeConstraint(int c) {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  DCHECK_GE(c, 0);
  DCHECK_LT(c, NumConstraints());
  const int64_t work = PropagateDirtyStateToConstraints();
  if (work > 0) {
    DeterministicTimer<{.scale = 4.1e-08, .offset = 0.0}> timer(time_limit_,
                                                                work);
  }
  if (!canonicalization_.constraints_to_canonicalize[c]) {
    DCHECK(ConstraintIsCanonical(c));
    return kUnchanged;
  }
  return CanonicalizeConstraintInternal(c,
                                        /*force_variable_usage_update=*/false);
}

FeasibilityStatus PresolveContext::CanonicalizeModifiedConstraint(int c) {
  return FeasibilityStatus(
      CanonicalizeConstraintInternal(c, /*force_variable_usage_update=*/true));
}

ChangeStatus PresolveContext::CanonicalizeConstraintInternal(
    int c, bool force_variable_usage_update) {
  DCHECK_GE(c, 0);
  DCHECK_LT(c, NumConstraints());
  const bool was_empty =
      Constraint(c).constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET;
  const ChangeStatus status =
      CanonicalizeConstraint(MutableConstraintInternal(c));
  const bool is_empty =
      Constraint(c).constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET;
  num_empty_constraints_ +=
      static_cast<int>(is_empty) - static_cast<int>(was_empty);
  if (status.unsat()) return kUnsat;

  const int old_size = canonicalization_.constraints_to_canonicalize.size();
  DeterministicTimer<{.scale = 3.2e-08, .offset = 1.2e-08}> timer(
      time_limit_, std::max(0, c + 1 - old_size));
  if (c >= old_size) {
    canonicalization_.constraints_to_canonicalize.Resize(c + 1);
    for (int i = old_size; i < c; ++i) {
      if (!ConstraintIsEmpty(i)) {
        canonicalization_.MarkDirty(i);
      }
      if (Constraint(i).constraint_case() == ConstraintProto::kRoutes &&
          !Constraint(i).routes().dimensions().empty()) {
        canonicalization_.routes_with_dimensions.push_back(i);
      }
    }
    if (Constraint(c).constraint_case() == ConstraintProto::kRoutes &&
        !Constraint(c).routes().dimensions().empty()) {
      canonicalization_.routes_with_dimensions.push_back(c);
    }
  } else {
    canonicalization_.ClearDirty(c);
  }
  if (status.modified() || force_variable_usage_update) {
    graph_.MarkForLazyUpdate(c);
  }
  DCHECK(ConstraintIsCanonical(c));
  return status;
}

bool PresolveContext::NeedsCanonicalization() const {
  return canonicalization_.constraints_to_canonicalize.size() <
             NumConstraints() ||
         canonicalization_.num_dirty_constraints > 0 ||
         domains_.HasVarsInvalidatingCanonicality();
}

int64_t PresolveContext::PropagateDirtyStateToConstraints() {
  int64_t work = 0;
  // 1. Expand bitset and mark newly appended constraints.
  const int old_size = canonicalization_.constraints_to_canonicalize.size();
  const int num_constraints = NumConstraints();
  DCHECK_LE(old_size, num_constraints);
  if (old_size < num_constraints) {
    canonicalization_.constraints_to_canonicalize.Resize(num_constraints);
    work += num_constraints - old_size;
    for (int c = old_size; c < num_constraints; ++c) {
      if (!ConstraintIsEmpty(c)) {
        canonicalization_.MarkDirty(c);
      }
      if (Constraint(c).constraint_case() == ConstraintProto::kRoutes &&
          !Constraint(c).routes().dimensions().empty()) {
        canonicalization_.routes_with_dimensions.push_back(c);
      }
    }
  }

  // 2. Expand dirty variables -> dirty constraints via graph_.LazyUpdate().
  if (domains_.HasVarsInvalidatingCanonicality()) {
    graph_.LazyUpdate();
    for (const int v : domains_.VarsInvalidatingCanonicality()) {
      work += VarToConstraints(v).size();
      for (const int c : VarToConstraints(v)) {
        if (c >= 0 && c < num_constraints) {
          canonicalization_.MarkDirty(c);
        }
      }
    }
    if (!canonicalization_.routes_with_dimensions.empty()) {
      work += canonicalization_.routes_with_dimensions.size();
      int write = 0;
      for (const int c : canonicalization_.routes_with_dimensions) {
        if (c < num_constraints &&
            Constraint(c).constraint_case() == ConstraintProto::kRoutes &&
            !Constraint(c).routes().dimensions().empty()) {
          canonicalization_.routes_with_dimensions[write++] = c;
          canonicalization_.MarkDirty(c);
        }
      }
      canonicalization_.routes_with_dimensions.resize(write);
    }
    domains_.ResetVarsInvalidatingCanonicality();
  }
  return work;
}

FeasibilityStatus PresolveContext::CanonicalizeConstraintsLazily() {
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  DeterministicTimer<{.scale = 4.1e-08, .offset = 2.5e-08}> timer(time_limit_);
  int64_t work = 0;
  while (NeedsCanonicalization()) {
    work += PropagateDirtyStateToConstraints();

    // 3. Collect and sort dirty constraint indices for deterministic execution.
    canonicalization_.tmp_dirty_constraints.clear();
    for (const int c : canonicalization_.constraints_to_canonicalize
                           .PositionsSetAtLeastOnce()) {
      if (canonicalization_.constraints_to_canonicalize[c]) {
        canonicalization_.constraints_to_canonicalize.Clear(c);
        canonicalization_.tmp_dirty_constraints.push_back(c);
      }
    }
    canonicalization_.constraints_to_canonicalize.NotifyAllClear();
    canonicalization_.num_dirty_constraints = 0;
    absl::c_sort(canonicalization_.tmp_dirty_constraints);
    work += canonicalization_.tmp_dirty_constraints.size();

    // 4. Arena-safe detach -> canonicalize -> reattach.
    for (const int c : canonicalization_.tmp_dirty_constraints) {
      if (c >= NumConstraints()) continue;
      if (Constraint(c).constraint_case() ==
          ConstraintProto::CONSTRAINT_NOT_SET) {
        if (!Constraint(c).enforcement_literal().empty()) {
          MutableConstraintInternal(c)->Clear();
          graph_.MarkForLazyUpdate(c);
        }
        continue;
      }

      ConstraintProto* ct = canonicalization_.detached_ct;
      DCHECK_EQ(ct->constraint_case(), ConstraintProto::CONSTRAINT_NOT_SET);
      DCHECK(ct->enforcement_literal().empty());
      ct->Swap(working_model_->mutable_constraints(c));
      canonicalization_.detached_constraint_index = c;

      const ChangeStatus status = CanonicalizeConstraint(ct);

      canonicalization_.detached_constraint_index = -1;
      if (ct->constraint_case() != ConstraintProto::CONSTRAINT_NOT_SET) {
        working_model_->mutable_constraints(c)->Swap(ct);
      } else {
        ct->Clear();
        ++num_empty_constraints_;
      }
      if (status.unsat()) return kUnsat;
      if (status.modified()) {
        graph_.MarkForLazyUpdate(c);
      }
    }
  }
  timer.Advance(work);
  return kOk;
}

CanonicalizationChecker::Options PresolveContext::MakeCanonicalCheckerOptions()
    const {
  CanonicalizationChecker::Options options;
  options.lrat_mode =
      lrat_proof_handler_ != nullptr &&
      (!params_.cp_model_presolve() || params_.cp_model_pure_sat_presolve());
  options.var_is_representative = [this](int var) {
    return VariableIsAffineRepresentative(var);
  };
  return options;
}

bool PresolveContext::ModelProtoIsCanonical(bool check_sorted) const {
  if (check_sorted && NeedsCanonicalization()) return false;
  for (int c = 0; c < NumConstraints(); ++c) {
    if (!canonical_checker_.ConstraintIsCanonical(Constraint(c),
                                                  check_sorted)) {
      return false;
    }
  }
  return true;
}

void PresolveContext::InitializeMappingModelVariables(
    std::vector<int>* fixed_postsolve_mapping) {
  DCHECK_NE(mapping_model_, nullptr);
  // Extend the fixed mapping to take into account all newly created variables
  // since the time it was constructed.
  int old_num_variables = mapping_model_->variables().size();
  {
    DeterministicTimer<{.scale = 8.0e-08}> timer(time_limit_, domains_.size());
    while (fixed_postsolve_mapping->size() < domains_.size()) {
      mapping_model_->add_variables();
      fixed_postsolve_mapping->push_back(old_num_variables++);
      DCHECK_EQ(old_num_variables, mapping_model_->variables().size());
    }

    // Overwrite the domains.
    //
    // Note that if fixed_postsolve_mapping was non-empty, mapping_model_ should
    // contain the original variable domains at the time the fixed mapping was
    // computed.
    for (int i = 0; i < domains_.size(); ++i) {
      FillDomainInProto(
          domains_.DomainOf(i),
          mapping_model_->mutable_variables((*fixed_postsolve_mapping)[i]));
    }
  }

  // Remap the mapping proto constraints.
  //
  // TODO(user): Maybe we should have a real "postsolve" proto so we can
  // interleave postsolve "constraint" and remapping phase. This would allow to
  // do that in the middle of the presolve. But maybe this is not as impactful.
  auto var_mapping_function = [fixed_postsolve_mapping](int* var) {
    const int image = (*fixed_postsolve_mapping)[*var];
    CHECK_GE(image, 0);
    *var = image;
  };
  auto lit_mapping_function = [fixed_postsolve_mapping](int* lit) {
    const int image = (*fixed_postsolve_mapping)[PositiveRef(*lit)];
    CHECK_GE(image, 0);
    *lit = RefIsPositive(*lit) ? image : NegatedRef(image);
  };
  for (ConstraintProto& ct_ref : *mapping_model_->mutable_constraints()) {
    ApplyToAllVariableIndices(var_mapping_function, &ct_ref);
    ApplyToAllLiteralIndices(lit_mapping_function, &ct_ref);
  }
}

void PresolveContext::FixMappingModelVariable(int mapping_var, int64_t value) {
  DCHECK_NE(mapping_model_, nullptr);
  FillDomainInProto(Domain(value),
                    mapping_model_->mutable_variables(mapping_var));
}

void PresolveContext::SnapshotVariablesToMappingModel() {
  DCHECK_NE(mapping_model_, nullptr);
  WriteVariableDomainsToProto();
  *mapping_model_->mutable_variables() = working_model_->variables();
}

void PresolveContext::MoveMappingConstraintsToWorkingModel() {
  DCHECK_NE(mapping_model_, nullptr);
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  if (mapping_model_->constraints().empty()) return;
  // Flush any pending newly added constraints (`[old_size, NumConstraints())`)
  // and `vars_invalidating_canonicality_` into `constraints_to_canonicalize`
  // before appending the mapping constraints and resizing the bitset below, so
  // earlier pending constraints are still marked dirty while the moved mapping
  // constraints stay unmarked.
  PropagateDirtyStateToConstraints();
  UpdateRuleStats("TODO: mapping model not empty with presolve disabled");
  for (const ConstraintProto& ct : mapping_model_->constraints()) {
    *working_model_->add_constraints() = ct;
    if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
      ++num_empty_constraints_;
    }
  }
  mapping_model_->clear_constraints();
  canonicalization_.constraints_to_canonicalize.Resize(NumConstraints());
}

void PresolveContext::FinalizeMappingModelAssumptions() {
  DCHECK_EQ(working_model_->assumptions_size(), original_assumptions_.size());
  if (!working_model_->assumptions().empty()) {
    auto* assumptions = working_model_->mutable_assumptions();
    absl::flat_hash_set<int> seen_lits;
    seen_lits.reserve(assumptions->size());
    int new_size = 0;
    for (int i = 0; i < assumptions->size(); ++i) {
      const int lit = (*assumptions)[i];
      if (!seen_lits.insert(lit).second) continue;
      (*assumptions)[new_size] = lit;
      original_assumptions_[new_size] = original_assumptions_[i];
      ++new_size;
    }
    assumptions->Truncate(new_size);
    original_assumptions_.resize(new_size);
  }
  if (mapping_model_ != nullptr) {
    mapping_model_->mutable_assumptions()->Assign(original_assumptions_.begin(),
                                                  original_assumptions_.end());
  }
}

ConstraintProto* PresolveContext::NewMappingConstraint(absl::string_view file,
                                                       int line) {
  DCHECK_NE(mapping_model_, nullptr);
  const int c = mapping_model_->constraints().size();
  ConstraintProto* new_ct = mapping_model_->add_constraints();
  if (absl::GetFlag(FLAGS_cp_model_debug_postsolve)) {
    new_ct->set_name(absl::StrCat("#", c, " ", file, ":", line));
  }
  return new_ct;
}

ConstraintProto* PresolveContext::NewMappingConstraint(
    const ConstraintProto& base_ct, absl::string_view file, int line) {
  DCHECK_NE(mapping_model_, nullptr);
  const int c = mapping_model_->constraints().size();
  ConstraintProto* new_ct = mapping_model_->add_constraints();
  *new_ct = base_ct;
  if (absl::GetFlag(FLAGS_cp_model_debug_postsolve)) {
    new_ct->set_name(absl::StrCat("#c", c, " ", file, ":", line));
  }
  return new_ct;
}

namespace {

// Replaces all the instances of a variable i (and the literals referring to it)
// by mapping[i] in `cp_model`, moving variable definitions to their new
// indices. If mapping[i] < 0 and variable i is still referenced, extends
// `mapping` and `reverse_mapping` with a new index at the end. If
// mapping[i] == mapping[j], keeps the IntegerVariableProto definition of
// max(i, j).
void ApplyVariableMappingImpl(absl::Span<int> mapping, CpModelProto* cp_model,
                              std::vector<int>* reverse_mapping,
                              SolutionCrush& solution_crush,
                              TimeLimit* time_limit) {
  uint64_t work_done = 0;
  const auto map_var = [&mapping, &reverse_mapping, &work_done](int var) {
    ++work_done;
    int image = mapping[var];
    if (image < 0) {
      // We extend the mapping if this variable is still used.
      image = mapping[var] = reverse_mapping->size();
      reverse_mapping->push_back(var);
    }
    return image;
  };
  const auto var_mapping_function = [&map_var](int* var) {
    *var = map_var(*var);
  };
  const auto lit_mapping_function = [&map_var](int* lit) {
    const int image = map_var(PositiveRef(*lit));
    *lit = RefIsPositive(*lit) ? image : NegatedRef(image);
  };
  {
    DeterministicTimer2<{
        .scale1 = 2.0e-08, .scale2 = 7.6e-09, .offset = 8.0e-08}>
        timer(time_limit);
    for (ConstraintProto& ct_ref : *cp_model->mutable_constraints()) {
      ApplyToAllVariableIndices(var_mapping_function, &ct_ref);
      ApplyToAllLiteralIndices(lit_mapping_function, &ct_ref);
      if (ct_ref.constraint_case() == ConstraintProto::kRoutes) {
        for (RoutesConstraintProto::NodeExpressions& node_exprs :
             *ct_ref.mutable_routes()->mutable_dimensions()) {
          work_done += node_exprs.exprs_size();
          for (LinearExpressionProto& expr : *node_exprs.mutable_exprs()) {
            if (expr.vars().empty()) continue;
            CHECK_EQ(expr.vars().size(), 1);
            CHECK_GE(expr.vars(0), 0);
            const int var = expr.vars(0);
            const IntegerVariableProto& definition = cp_model->variables(var);
            const int64_t min = definition.domain(0);
            const int64_t max =
                definition.domain(definition.domain().size() - 1);
            if (min == max) {
              expr.set_offset(expr.offset() + min * expr.coeffs(0));
              expr.clear_vars();
              expr.clear_coeffs();
              continue;
            }
            const int image = mapping[var];
            if (image < 0) {
              // TODO(user): is this correct? may this lead to incorrect
              // cuts in routing_cuts.cc in some cases?
              expr.clear_vars();
              expr.clear_coeffs();
              continue;
            }
            expr.set_vars(0, image);
          }
        }
      }
    }
    timer.Advance(cp_model->constraints_size(), work_done);
  }

  // Remap the objective variables.
  if (cp_model->has_objective()) {
    for (int& mutable_var : *cp_model->mutable_objective()->mutable_vars()) {
      var_mapping_function(&mutable_var);
    }
  }

  // Remap the assumptions.
  for (int& mutable_lit : *cp_model->mutable_assumptions()) {
    lit_mapping_function(&mutable_lit);
  }

  // Remap the symmetries. Note that we should have properly dealt with fixed
  // orbit and such in FilterOrbitOnUnusedOrFixedVariables().
  if (cp_model->has_symmetry()) {
    for (SparsePermutationProto& generator :
         *cp_model->mutable_symmetry()->mutable_permutations()) {
      for (int& var : *generator.mutable_support()) {
        var_mapping_function(&var);
      }
    }

    // We clear the orbitope info (we don't really use it after presolve).
    cp_model->mutable_symmetry()->clear_orbitopes();
  }

  // Note: For the rest of the mapping, if mapping[i] is -1, we can just ignore
  // the variable instead of trying to map it.

  // Remap the search decision heuristic.
  // Note that we delete any heuristic related to a removed variable.
  for (DecisionStrategyProto& strategy : *cp_model->mutable_search_strategy()) {
    int new_size = 0;
    for (LinearExpressionProto expr : strategy.exprs()) {
      DCHECK_EQ(expr.vars().size(), 1);
      const int image = mapping[expr.vars(0)];
      if (image >= 0) {
        expr.set_vars(0, image);
        *strategy.mutable_exprs(new_size++) = expr;
      }
    }
    strategy.mutable_exprs()->DeleteSubrange(new_size,
                                             strategy.exprs_size() - new_size);
  }

  // Remove strategies with empty affine expressions.
  {
    int new_size = 0;
    for (const DecisionStrategyProto& strategy : cp_model->search_strategy()) {
      if (strategy.exprs().empty()) continue;
      *cp_model->mutable_search_strategy(new_size++) = strategy;
    }
    cp_model->mutable_search_strategy()->DeleteSubrange(
        new_size, cp_model->search_strategy_size() - new_size);
  }

  // Remap the solution hint (stored back to working_model_ by
  // ResetAfterCopy()).
  solution_crush.RemapVariables(mapping);

  // Move the variable definitions.
  google::protobuf::RepeatedPtrField<IntegerVariableProto>
      new_variables_storage;
  google::protobuf::RepeatedPtrField<IntegerVariableProto>* new_variables;
  if (cp_model->GetArena() == nullptr) {
    new_variables = &new_variables_storage;
  } else {
    new_variables = google::protobuf::Arena::Create<
        google::protobuf::RepeatedPtrField<IntegerVariableProto>>(
        cp_model->GetArena());
  }
  {
    DeterministicTimer<{.scale = 1.6e-08, .offset = 1.1e-06}> timer(
        time_limit, mapping.size());
    for (int i = 0; i < mapping.size(); ++i) {
      const int image = mapping[i];
      if (image < 0) continue;
      while (image >= new_variables->size()) {
        new_variables->Add();
      }
      (*new_variables)[image].Swap(cp_model->mutable_variables(i));
    }
  }
  cp_model->mutable_variables()->Swap(new_variables);

  // Check that all variables have a non-empty domain.
  for (const IntegerVariableProto& v : cp_model->variables()) {
    CHECK_GT(v.domain_size(), 0);
  }
}

}  // namespace

void PresolveContext::RemapVariablesAndReset(
    absl::Span<int> mapping, std::vector<int>* reverse_mapping) {
  ApplyVariableMappingImpl(mapping, working_model_, reverse_mapping,
                           solution_crush_, time_limit_);
  ResetAfterCopy();
}

void PresolveContext::RemoveEmptyConstraints() {
  CompactConstraintsInternal(/*finalize=*/true);
}

void PresolveContext::MaybeCompactEmptyConstraints(int64_t num_to_add) {
  DCHECK_GE(num_to_add, 0);
  DCHECK_GE(num_empty_constraints_, 0);
  DCHECK_LE(num_empty_constraints_, NumConstraints());
  if (num_empty_constraints_ == 0) return;

  const int num_constraints = NumConstraints();
  const int num_live = num_constraints - num_empty_constraints_;

  // Protobuf's RepeatedPtrField::Rep::elements[] is declared with fixed size
  // (INT_MAX - 2 * sizeof(int)) / sizeof(void*) (268,435,454 on 64-bit), so
  // growing or indexing at or past that bound traps under array-bounds checks.
  constexpr int64_t kMaxSafeRepeatedPtrFieldCapacity =
      (std::numeric_limits<int>::max() - 2 * sizeof(int)) / sizeof(void*);
  const int64_t effective_capacity =
      std::min<int64_t>(working_model_->constraints().Capacity(),
                        kMaxSafeRepeatedPtrFieldCapacity);
  const int64_t projected_size = int64_t{num_constraints} + num_to_add;

  // Compact whenever:
  // 1. All existing constraints are empty (zero graph rebuild cost and
  //    immediately recycles all allocated slots).
  // 2. No immediate batch is planned and at least half the slots are empty.
  // 3. Adding `num_to_add` constraints would exceed `effective_capacity`, and
  //    either at least a quarter of the slots are empty (O(1) amortized cost
  //    per cleared constraint) or we would cross the RepeatedPtrField array
  //    bounds limit.
  const bool all_empty = num_live == 0;
  const bool mostly_empty =
      int64_t{2} * num_empty_constraints_ >= num_constraints;
  const bool would_grow_with_slack =
      projected_size > effective_capacity &&
      (int64_t{4} * num_empty_constraints_ >= num_constraints ||
       projected_size > kMaxSafeRepeatedPtrFieldCapacity);
  if (!all_empty && !(num_to_add == 0 && mostly_empty) &&
      !would_grow_with_slack) {
    return;
  }

  CompactConstraintsInternal(/*finalize=*/false);
}

void PresolveContext::CompactConstraintsInternal(bool finalize) {
  DCHECK_EQ(canonicalization_.detached_constraint_index, -1);
  DCHECK_EQ(canonicalization_.active_modified_constraint_index, -1);
  DeterministicTimer2<{.scale1 = 1.6e-08, .scale2 = 2.9e-08, .offset = 3.8e-08}>
      timer(time_limit_);
  const int old_num_constraints = NumConstraints();
  const bool keep_domain_and_graph_state = !domains_.empty();
  const int old_canonicalized_size =
      canonicalization_.constraints_to_canonicalize.size();
  std::vector<int> surviving_dirty_constraints;
  std::vector<int> surviving_routes_with_dimensions;

  // Allocate interval structures lazily so models without intervals (e.g.
  // large SAT/MaxSAT problems) do not pay O(NumConstraints()) hash-table and
  // mapping memory.
  absl::flat_hash_map<int, int, IntervalConstraintHash, IntervalConstraintEq>
      interval_representative(0, IntervalConstraintHash{working_model_},
                              IntervalConstraintEq{working_model_});
  std::vector<int> interval_mapping;
  bool has_intervals = false;
  auto* constraints = working_model_->mutable_constraints();
  int new_num_constraints = 0;
  for (int c = 0; c < old_num_constraints; ++c) {
    const ConstraintProto& old_ct = constraints->Get(c);
    const ConstraintProto::ConstraintCase type = old_ct.constraint_case();
    if (type == ConstraintProto::CONSTRAINT_NOT_SET) continue;
    if (finalize) {
      if (type == ConstraintProto::kDummyConstraint) continue;
      if (type == ConstraintProto::kInterval &&
          !old_ct.interval().has_start() && !old_ct.interval().has_size() &&
          !old_ct.interval().has_end()) {
        has_intervals = true;
        continue;
      }
    }
    const bool was_dirty = keep_domain_and_graph_state &&
                           (c >= old_canonicalized_size ||
                            canonicalization_.constraints_to_canonicalize[c]);
    if (new_num_constraints != c) {
      constraints->SwapElements(new_num_constraints, c);
    }
    if (type == ConstraintProto::kInterval) {
      has_intervals = true;
      if (interval_mapping.empty()) {
        interval_mapping.assign(old_num_constraints, -1);
      }
      if (finalize) {
        // Warning: interval_representative holds a pointer to working_model_ to
        // compute hashes, so we need to be careful about not changing a
        // constraint after its index is added to the map.
        const auto [it, inserted] = interval_representative.insert(
            {new_num_constraints, new_num_constraints});
        interval_mapping[c] = it->second;
        if (!inserted) {
          UpdateRuleStats(
              "intervals: change duplicate index across constraints");
          continue;
        }
      } else {
        interval_mapping[c] = new_num_constraints;
      }
    }

    // After first copy, intervals are always defined before they are used, so
    // we can remap (and, when finalizing, filter dropped unperformed intervals)
    // as we re-index.
    ConstraintProto* ct = constraints->Mutable(new_num_constraints);
    if (has_intervals) {
      ApplyToAllIntervalIndices(
          [&interval_mapping, finalize](int* ref) {
            *ref = interval_mapping.empty() ? -1 : interval_mapping[*ref];
            DCHECK(finalize || *ref >= 0);
          },
          ct, /*filter=*/finalize);
    }
    if (finalize && ((type == ConstraintProto::kNoOverlap &&
                      ct->no_overlap().intervals().empty()) ||
                     (type == ConstraintProto::kNoOverlap2D &&
                      ct->no_overlap_2d().x_intervals().empty()))) {
      continue;
    }

    if (keep_domain_and_graph_state) {
      if (was_dirty) {
        surviving_dirty_constraints.push_back(new_num_constraints);
      }
      if (type == ConstraintProto::kRoutes &&
          !ct->routes().dimensions().empty()) {
        surviving_routes_with_dimensions.push_back(new_num_constraints);
      }
    }
    new_num_constraints++;
  }

  // Keep cleared ConstraintProto slots in the RepeatedPtrField pool during
  // mid-presolve compaction (and always for Arena-backed protos, where
  // DeleteSubrange() discards Arena-allocated pointers instead of recycling
  // them). Free heap-allocated tail objects when finalizing a non-Arena proto.
  if (finalize && working_model_->GetArena() == nullptr) {
    constraints->DeleteSubrange(new_num_constraints,
                                old_num_constraints - new_num_constraints);
  } else if (new_num_constraints == 0) {
    constraints->Clear();
  } else {
    while (constraints->size() > new_num_constraints) {
      constraints->RemoveLast();
    }
  }
  num_empty_constraints_ = 0;

  if (keep_domain_and_graph_state) {
    graph_.ResetConstraintIndices(/*preserve_small_degree_vars=*/!finalize);
    canonicalization_.Reset();
    canonicalization_.constraints_to_canonicalize.Resize(new_num_constraints);
    for (const int dirty_c : surviving_dirty_constraints) {
      canonicalization_.MarkDirty(dirty_c);
    }
    canonicalization_.routes_with_dimensions =
        std::move(surviving_routes_with_dimensions);
  } else {
    graph_.Reset();
    canonicalization_.Reset();
  }
  timer.Advance(old_num_constraints, new_num_constraints);
  RemoveUnusedSharedArrays();
}

int PresolveContext::GetOrAddSharedArray(absl::Span<const int64_t> values) {
  auto* arrays = working_model_->mutable_int64_arrays();
  DCHECK_LE(num_indexed_shared_arrays_, arrays->size());
  for (; num_indexed_shared_arrays_ < arrays->size();
       ++num_indexed_shared_arrays_) {
    shared_array_to_index_.insert(
        {arrays->Get(num_indexed_shared_arrays_).values(),
         num_indexed_shared_arrays_});
  }
  const auto it = shared_array_to_index_.find(values);
  if (it != shared_array_to_index_.end()) return it->second;

  const int index = arrays->size();
  Int64ArrayProto* new_array = arrays->Add();
  new_array->mutable_values()->Assign(values.begin(), values.end());
  shared_array_to_index_.insert({new_array->values(), index});
  ++num_indexed_shared_arrays_;
  UpdateRuleStats("presolve: new shared array");
  return index;
}

void PresolveContext::RemoveUnusedSharedArrays() {
  shared_array_to_index_.clear();
  num_indexed_shared_arrays_ = 0;
  sat::RemoveUnusedSharedArrays(working_model_);
  automaton_memo_.Clear();
}

void CreateValidModelWithSingleConstraint(const ConstraintProto& ct,
                                          const PresolveContext* context,
                                          std::vector<int>* variable_mapping,
                                          CpModelProto* mini_model) {
  mini_model->Clear();

  absl::flat_hash_map<int, int> inverse_interval_map;
  for (const int i : UsedIntervals(ct)) {
    const ConstraintProto& itv_ct = context->Constraint(i);
    const IntervalConstraintProto& itv = itv_ct.interval();
    if (!itv.has_start() && !itv.has_size() && !itv.has_end()) continue;
    auto [it, inserted] =
        inverse_interval_map.insert({i, mini_model->constraints_size()});
    if (inserted) {
      *mini_model->add_constraints() = itv_ct;

      // Now add end = start + size for the interval. This is not strictly
      // necessary but it makes the presolve more powerful.
      ConstraintProto* linear = mini_model->add_constraints();
      *linear->mutable_enforcement_literal() = itv_ct.enforcement_literal();
      LinearConstraintProto* mutable_linear = linear->mutable_linear();

      mutable_linear->add_domain(0);
      mutable_linear->add_domain(0);
      AddLinearExpressionToLinearConstraint(itv.start(), 1, mutable_linear);
      AddLinearExpressionToLinearConstraint(itv.size(), 1, mutable_linear);
      AddLinearExpressionToLinearConstraint(itv.end(), -1, mutable_linear);
    }
  }

  *mini_model->add_constraints() = ct;
  ApplyToAllSharedArrayIndices(
      [&](int* index) {
        *mini_model->add_int64_arrays() =
            context->WorkingModel().int64_arrays(*index);
        *index = mini_model->int64_arrays_size() - 1;
      },
      mini_model->mutable_constraints(mini_model->constraints_size() - 1));

  absl::flat_hash_map<int, int> inverse_variable_map;
  for (const ConstraintProto& cur_ct : mini_model->constraints()) {
    for (const int v : UsedVariables(cur_ct)) {
      auto [it, inserted] =
          inverse_variable_map.insert({v, mini_model->variables_size()});
      if (inserted) {
        FillDomainInProto(context->DomainOf(v), mini_model->add_variables());
      }
    }
  }

  variable_mapping->resize(inverse_variable_map.size());
  for (const auto& [k, v] : inverse_variable_map) {
    (*variable_mapping)[v] = k;
  }

  const auto var_mapping_function = [&inverse_variable_map](int* var) {
    const auto it = inverse_variable_map.find(*var);
    DCHECK(it != inverse_variable_map.end());
    *var = it->second;
  };
  const auto lit_mapping_function = [&inverse_variable_map](int* lit) {
    const bool is_positive = RefIsPositive(*lit);
    const int var = is_positive ? *lit : NegatedRef(*lit);
    const auto it = inverse_variable_map.find(var);
    DCHECK(it != inverse_variable_map.end());
    *lit = is_positive ? it->second : NegatedRef(it->second);
  };
  const auto interval_mapping_function = [&inverse_interval_map](int* i) {
    const auto it = inverse_interval_map.find(*i);
    *i = it == inverse_interval_map.end() ? -1 : it->second;
  };
  for (ConstraintProto& ct : *mini_model->mutable_constraints()) {
    ApplyToAllVariableIndices(var_mapping_function, &ct);
    ApplyToAllLiteralIndices(lit_mapping_function, &ct);
    ApplyToAllIntervalIndices(interval_mapping_function, &ct, /*filter=*/true);
    if (ct.constraint_case() == ConstraintProto::kRoutes) {
      for (RoutesConstraintProto::NodeExpressions& node_exprs :
           *ct.mutable_routes()->mutable_dimensions()) {
        for (LinearExpressionProto& expr : *node_exprs.mutable_exprs()) {
          if (expr.vars().empty()) continue;
          DCHECK_EQ(expr.vars().size(), 1);
          const int var = expr.vars(0);
          const auto it = inverse_variable_map.find(var);
          if (it == inverse_variable_map.end()) {
            expr.clear_vars();
            expr.clear_coeffs();
            continue;
          }
          expr.set_vars(0, it->second);
        }
      }
    }
  }

  // Canonicalize `mini_model` (whose variable remapping and synthetic interval
  // equations above may have left unsorted terms, fixed variables, or cleared
  // constraints) so it satisfies post-presolve `LoadCpModel` invariants, and
  // compact out any emptied constraints or unperformed interval stubs.
  Model local_model;
  // Count the deterministic time spent on the mini model in the caller's time
  // limit.
  ScopedDeterministicTimeAccounting dtime_accounting(
      context->time_limit(), local_model.GetOrCreate<TimeLimit>());
  CpModelProto mapping_model;
  PresolveContext mini_context(&local_model, mini_model, &mapping_model);
  if (mini_context.InitializeNewDomains().unsat() ||
      mini_context.CanonicalizeConstraintsLazily().unsat()) {
    mini_model->mutable_constraints()->Clear();
    mini_model->add_constraints()->mutable_bool_or();
  } else {
    mini_context.WriteVariableDomainsToProto();
    const int old_num_constraints = mini_model->constraints_size();
    std::vector<int> post_interval_map;
    if (!inverse_interval_map.empty()) {
      post_interval_map.assign(old_num_constraints, -1);
    }
    int new_size = 0;
    for (int c = 0; c < old_num_constraints; ++c) {
      ConstraintProto* cur_ct = mini_model->mutable_constraints(c);
      if (cur_ct->constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
        continue;
      }
      if (cur_ct->constraint_case() == ConstraintProto::kInterval) {
        if (!cur_ct->interval().has_start() && !cur_ct->interval().has_size() &&
            !cur_ct->interval().has_end()) {
          continue;
        }
        post_interval_map[c] = new_size;
      }
      if (new_size != c) {
        mini_model->mutable_constraints(new_size)->Swap(cur_ct);
      }
      ++new_size;
    }
    mini_model->mutable_constraints()->DeleteSubrange(
        new_size, old_num_constraints - new_size);
    if (!inverse_interval_map.empty() && new_size > 0 &&
        new_size < old_num_constraints) {
      // Only `ct` (the last constraint in `mini_model`) can reference
      // intervals.
      ApplyToAllIntervalIndices(
          [&post_interval_map](int* ref) { *ref = post_interval_map[*ref]; },
          mini_model->mutable_constraints(new_size - 1), /*filter=*/true);
    }
  }
}

bool PresolveContext::DebugTestHintFeasibility() {
  WriteVariableDomainsToProto();
  const absl::Span<const int64_t> hint = solution_crush_.GetVarValues();
  if (hint.size() != working_model_->variables().size()) return false;
  return SolutionIsFeasible(*working_model_, hint);
}

}  // namespace sat
}  // namespace operations_research
