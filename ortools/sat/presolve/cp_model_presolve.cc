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

#include "ortools/sat/presolve/cp_model_presolve.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <numeric>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/numeric/bits.h"
#include "absl/numeric/int128.h"
#include "absl/random/distributions.h"
#include "absl/status/statusor.h"
#include "absl/strings/str_cat.h"
#include "absl/types/span.h"
#include "google/protobuf/arena.h"
#include "google/protobuf/repeated_field.h"
#include "google/protobuf/repeated_ptr_field.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/graph/strongly_connected_components.h"
#include "ortools/graph/topologicalsorter.h"
#include "ortools/port/proto_utils.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/constraint_encodings/constraint_encodings.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/inclusion.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/lrat_proof_handler.h"
#include "ortools/sat/model.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/presolve/cp_constraint_presolve.h"
#include "ortools/sat/presolve/cp_model_canonical_checker.h"
#include "ortools/sat/presolve/cp_model_expand.h"
#include "ortools/sat/presolve/cp_model_set_presolve.h"
#include "ortools/sat/presolve/cp_model_symmetries.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/presolve/presolve_encoding.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/presolve/solution_crush.h"
#include "ortools/sat/presolve/var_domination.h"
#include "ortools/sat/presolve/variable_expand.h"
#include "ortools/sat/probing.h"
#include "ortools/sat/sat_assignment.h"
#include "ortools/sat/sat_inprocessing.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/scheduling_model.h"
#include "ortools/sat/simplification.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/affine_relation.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/fp_utils.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

LinearExpression2 GetLinearExpression2FromProto(int a, int64_t coeff_a, int b,
                                                int64_t coeff_b) {
  LinearExpression2 result;
  DCHECK_GE(a, 0);
  DCHECK_GE(b, 0);
  result.vars[0] = IntegerVariable(2 * a);
  result.vars[1] = IntegerVariable(2 * b);
  result.coeffs[0] = IntegerValue(coeff_a);
  result.coeffs[1] = IntegerValue(coeff_b);
  return result;
}

int FixLiteralFromSet(const absl::flat_hash_set<int>& literals_at_true,
                      LinearConstraintProto* linear) {
  int new_size = 0;
  int num_fixed = 0;
  const int num_terms = linear->vars().size();
  int64_t shift = 0;
  for (int i = 0; i < num_terms; ++i) {
    const int var = linear->vars(i);
    const int64_t coeff = linear->coeffs(i);
    if (literals_at_true.contains(var)) {
      // Var is at one.
      shift += coeff;
      ++num_fixed;
    } else if (!literals_at_true.contains(NegatedRef(var))) {
      linear->set_vars(new_size, var);
      linear->set_coeffs(new_size, coeff);
      ++new_size;
    } else {
      ++num_fixed;
      // Else the variable is at zero.
    }
  }
  linear->mutable_vars()->Truncate(new_size);
  linear->mutable_coeffs()->Truncate(new_size);
  if (shift != 0) {
    FillDomainInProto(ReadDomainFromProto(*linear).AdditionWith(Domain(-shift)),
                      linear);
  }
  return num_fixed;
}

}  // namespace

FeasibilityStatus CpModelPresolver::ProcessAtMostOneAndLinear() {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  ActivityBoundHelper amo_in_linear;
  {
    DeterministicTimer<{.scale = 1.7e-08, .offset = 3.8e-07}> timer(
        time_limit_, context_->NumConstraints());
    amo_in_linear.AddAllAtMostOnes(context_->WorkingModel());
  }

  int num_changes = 0;
  const int num_constraints = context_->NumConstraints();
  temp_ct_.Clear();
  for (int c = 0; c < num_constraints; ++c) {
    if (context_->Constraint(c).constraint_case() != ConstraintProto::kLinear) {
      continue;
    }

    // We loop if the constraint changed.
    for (int i = 0; i < 5; ++i) {
      const ConstraintProto& ct = context_->Constraint(c);
      if (ct.constraint_case() != ConstraintProto::kLinear) break;
      const int old_size = ct.linear().vars().size();
      const int old_enf_size = ct.enforcement_literal().size();
      if (ProcessOneLinearWithAmo(c, &amo_in_linear).unsat()) {
        return kUnsat;
      }
      if (context_->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
      if (ct.constraint_case() != ConstraintProto::kLinear) break;
      if (ct.linear().vars().size() == old_size &&
          ct.enforcement_literal().size() == old_enf_size) {
        break;
      }
      ++num_changes;
    }
  }

  logger.AddCounter("num_changes", num_changes);
  return kOk;
}

// TODO(user): Similarly amo and bool_or intersection or amo and enforcement
// literals list can be presolved.
//
// TODO(user): This is stronger than the fully included case. Avoid having
// the second code?
FeasibilityStatus CpModelPresolver::ProcessOneLinearWithAmo(
    int ct_index, ActivityBoundHelper* helper) {
  const ConstraintProto& ct = context_->Constraint(ct_index);
  if (ct.constraint_case() != ConstraintProto::kLinear) return kOk;
  if (ct.linear().vars().size() <= 1) return kOk;
  DCHECK(context_->ConstraintIsCanonical(ct));
  DeterministicTimer<{.scale = 5.3e-07}> timer(time_limit_,
                                               ct.linear().vars().size());

  tmp_terms_.clear();
  DCHECK(temp_ct_.enforcement_literal().empty());
  temp_ct_.mutable_linear()->Clear();
  Domain non_boolean_domain(0);
  const int initial_size = ct.linear().vars().size();
  int64_t min_magnitude = kint64max;
  int64_t max_magnitude = 0;
  for (int i = 0; i < initial_size; ++i) {
    const int var = ct.linear().vars(i);
    const int64_t coeff = ct.linear().coeffs(i);
    if (context_->CanBeUsedAsLiteral(var)) {
      tmp_terms_.push_back({var, coeff});
      min_magnitude = std::min(min_magnitude, std::abs(coeff));
      max_magnitude = std::max(max_magnitude, std::abs(coeff));
    } else {
      non_boolean_domain =
          non_boolean_domain
              .AdditionWith(
                  context_->DomainOf(var).ContinuousMultiplicationBy(coeff))
              .RelaxIfTooComplex();
      temp_ct_.mutable_linear()->add_vars(var);
      temp_ct_.mutable_linear()->add_coeffs(coeff);
    }
  }

  // Skip if there are no Booleans.
  if (tmp_terms_.empty()) return kOk;

  // Detect encoded AMO.
  //
  // TODO(user): Support more coefficient strengthening cases.
  // For instance on neos-954925.pb.gz we have stuff like:
  //    20 * (AMO1 + AMO2) - [coeff in 48 to 53] >= -15
  // this is really AMO1 + AMO2 - 2 * AMO3 >= 0.
  // Maybe if we reify the AMO to exactly one, this is visible since large
  // AMO can be rewritten with single variable (1 - extra var in exactly one).
  const Domain rhs = ReadDomainFromProto(ct.linear());
  if (non_boolean_domain == Domain(0) && rhs.NumIntervals() == 1 &&
      min_magnitude < max_magnitude) {
    int64_t min_activity = 0;
    for (const auto [var, coeff] : tmp_terms_) {
      if (coeff <= 0) {
        min_activity += coeff;
      }
    }
    const int64_t transformed_rhs = rhs.Max() - min_activity;
    if (min_activity >= rhs.Min() && max_magnitude <= transformed_rhs) {
      std::vector<int> literals;
      for (const auto [var, coeff] : tmp_terms_) {
        if (coeff + min_magnitude > transformed_rhs) continue;
        literals.push_back(coeff > 0 ? var : NegatedRef(var));
      }
      if (helper->IsAmo(literals)) {
        // We actually have an at-most-one in disguise.
        context_->UpdateRuleStats("linear + amo: detect hidden AMO");
        context_->ModifyConstraint(ct_index, [&](ConstraintProto* mutable_ct) {
          LinearConstraintProto* lin = mutable_ct->mutable_linear();
          int64_t shift = 0;
          for (int i = 0; i < initial_size; ++i) {
            if (lin->coeffs(i) > 0) {
              lin->set_coeffs(i, 1);
            } else {
              lin->set_coeffs(i, -1);
              shift -= 1;
            }
          }
          FillDomainInProto(Domain(shift, shift + 1), lin);
        });
        return kOk;
      }
    }
  }

  // Get more precise activity estimate based on at most one and heuristics.
  const int64_t min_bool_activity =
      helper->ComputeMinActivity(tmp_terms_, &conditional_mins_);
  const int64_t max_bool_activity =
      helper->ComputeMaxActivity(tmp_terms_, &conditional_maxs_);

  // Detect trivially true/false constraints under these new bounds.
  // TODO(user): relax rhs if only one side is trivial.
  const Domain activity = non_boolean_domain.AdditionWith(
      Domain(min_bool_activity, max_bool_activity));
  if (activity.IntersectionWith(rhs).IsEmpty()) {
    // Note that this covers min_bool_activity > max_bool_activity.
    return constraint_presolver_->MarkConstraintAsFalse(
        ct_index, "linear + amo: infeasible linear constraint");
  } else if (activity.IsIncludedIn(rhs)) {
    context_->UpdateRuleStats("linear + amo: trivial linear constraint");
    return context_->ClearConstraint(ct_index);
  }

  // We can use the new bound to propagate other terms.
  if (ct.enforcement_literal().empty() && !temp_ct_.linear().vars().empty()) {
    FillDomainInProto(
        rhs.AdditionWith(
            Domain(min_bool_activity, max_bool_activity).Negation()),
        temp_ct_.mutable_linear());
    if (constraint_presolver_->PropagateDomainsInLinear(&temp_ct_).unsat()) {
      return kUnsat;
    }
    if (temp_ct_.constraint_case() != ConstraintProto::CONSTRAINT_NOT_SET) {
      return kOk;
    }
  }

  // Extract enforcement or fix literal.
  //
  // TODO(user): Do not use domain function, can be slow.
  //
  // TODO(user): Actually we might make the linear relaxation worse by
  // extracting some of these enforcements, as those can be "lifted" booleans.
  // We currently deal with that in
  // RemoveEnforcementThatMakesConstraintTrivial(), but that might not be the
  // most efficient.
  //
  // TODO(user): Another reason for making the LP worse is that if we replace
  // part of the constraint via FindBig*LinearOverlap() then our activity bounds
  // might not be as precise when we will linearize this constraint again.
  std::vector<int> new_enforcement;
  std::vector<int> must_be_true;
  for (int i = 0; i < tmp_terms_.size(); ++i) {
    const int var = tmp_terms_[i].first;

    const Domain bool0(conditional_mins_[i][0], conditional_maxs_[i][0]);
    const Domain activity0 = bool0.AdditionWith(non_boolean_domain);
    if (activity0.IntersectionWith(rhs).IsEmpty()) {
      // Must be 1.
      must_be_true.push_back(var);
    } else if (activity0.IsIncludedIn(rhs)) {
      // Trivial constraint on 0.
      new_enforcement.push_back(var);
    }

    const Domain bool1(conditional_mins_[i][1], conditional_maxs_[i][1]);
    const Domain activity1 = bool1.AdditionWith(non_boolean_domain);
    if (activity1.IntersectionWith(rhs).IsEmpty()) {
      // Must be 0.
      must_be_true.push_back(NegatedRef(var));
    } else if (activity1.IsIncludedIn(rhs)) {
      // Trivial constraint on 1.
      new_enforcement.push_back(NegatedRef(var));
    }
  }

  // Note that both lists can be non-empty, if for instance we have small * X +
  // big * Y + ... <= rhs and amo(X, Y). We could see that Y can never be true
  // and if X is true, then the constraint could be trivial.
  //
  // So we fix things first if we can.
  if (ct.enforcement_literal().empty() && !must_be_true.empty()) {
    // Note that our logic to do more presolve iteration depends on the
    // number of rule applied, so it is important to count this correctly.
    context_->UpdateRuleStats("linear + amo: fixed literal",
                              must_be_true.size());
    for (const int lit : must_be_true) {
      if (context_->SetLiteralToTrue(lit).unsat()) return kUnsat;
    }
    return kOk;
  }

  tmp_enforcement_.assign(ct.enforcement_literal().begin(),
                          ct.enforcement_literal().end());
  bool enforcement_changed = false;
  if (!new_enforcement.empty()) {
    context_->UpdateRuleStats("linear + amo: extracted enforcement literal",
                              new_enforcement.size());
    tmp_enforcement_.insert(tmp_enforcement_.end(), new_enforcement.begin(),
                            new_enforcement.end());
    enforcement_changed = true;
  }

  if (!tmp_enforcement_.empty()) {
    const int old_enf_size = tmp_enforcement_.size();
    if (!helper->PresolveEnforcement(ct.linear().vars(), &tmp_enforcement_,
                                     &temp_set_)) {
      context_->UpdateRuleStats("linear + amo: infeasible enforcement");
      return context_->ClearConstraint(ct_index);
    }
    if (tmp_enforcement_.size() < old_enf_size) {
      context_->UpdateRuleStats("linear + amo: simplified enforcement list");
      enforcement_changed = true;
    }

    if (enforcement_changed) {
      context_->SetEnforcementLiterals(ct_index, tmp_enforcement_);
    }

    for (const int lit : must_be_true) {
      if (temp_set_.contains(NegatedRef(lit))) {
        // A literal must be true but is incompatible with what the enforcement
        // implies. The constraint must be false!
        return constraint_presolver_->MarkConstraintAsFalse(
            ct_index, "linear + amo: advanced infeasible linear constraint");
      }
    }

    // TODO(user): do that in more cases?
    if (tmp_enforcement_.size() == 1 && !must_be_true.empty()) {
      // Add implication, and remove literal from the constraint in this case.
      // To remove them, we just add them to temp_set_ and FixLiteralFromSet()
      // will take care of it.
      context_->UpdateRuleStats("linear + amo: added implications");
      for (const int lit : must_be_true) {
        temp_set_.insert(lit);
      }
      context_->AddConstraint([&](ConstraintProto* new_ct) {
        new_ct->add_enforcement_literal(tmp_enforcement_[0]);
        for (const int lit : must_be_true) {
          new_ct->mutable_bool_and()->add_literals(lit);
        }
      });
    }

    int num_fixed = 0;
    const bool has_literal_to_fix =
        absl::c_any_of(ct.linear().vars(), [&](int var) {
          return temp_set_.contains(var) || temp_set_.contains(NegatedRef(var));
        });
    if (has_literal_to_fix) {
      context_->ModifyConstraint(ct_index, [&](ConstraintProto* mutable_ct) {
        num_fixed = FixLiteralFromSet(temp_set_, mutable_ct->mutable_linear());
      });
    }
    if (num_fixed > new_enforcement.size()) {
      context_->UpdateRuleStats(
          "linear + amo: fixed literal implied by enforcement");
    }
  }

  if (ct.linear().vars().empty()) {
    context_->UpdateRuleStats("linear + amo: empty after processing");
    context_->MarkConstraintForCanonicalization(ct_index);
    return constraint_presolver_->PresolveSmallLinear(ct_index);
  }

  // If the constraint is of size 1 or 2, we re-presolve it right away.
  if (initial_size != ct.linear().vars().size()) {
    if (constraint_presolver_->PresolveSmallLinear(ct_index).unsat()) {
      return kUnsat;
    }
    if (ct.constraint_case() != ConstraintProto::kLinear) {
      return kOk;
    }
  }

  // Detect enforcement literal that could actually be lifted, and as such can
  // just be removed from the enforcement list. Ideally, during relaxation we
  // would lift such Boolean again.
  //
  // Note that this code is independent from anything above.
  if (!ct.enforcement_literal().empty()) {
    // TODO(user): remove duplication with code above?
    tmp_terms_.clear();
    Domain non_boolean_domain(0);
    const int num_ct_terms = ct.linear().vars().size();
    for (int i = 0; i < num_ct_terms; ++i) {
      const int var = ct.linear().vars(i);
      const int64_t coeff = ct.linear().coeffs(i);
      if (context_->CanBeUsedAsLiteral(var)) {
        tmp_terms_.push_back({var, coeff});
      } else {
        non_boolean_domain =
            non_boolean_domain
                .AdditionWith(
                    context_->DomainOf(var).ContinuousMultiplicationBy(coeff))
                .RelaxIfTooComplex();
      }
    }
    tmp_enforcement_.assign(ct.enforcement_literal().begin(),
                            ct.enforcement_literal().end());
    const int num_removed = helper->RemoveEnforcementThatMakesConstraintTrivial(
        tmp_terms_, non_boolean_domain, ReadDomainFromProto(ct.linear()),
        &tmp_enforcement_);
    if (num_removed > 0) {
      context_->UpdateRuleStats("linear + amo: removed enforcement literal",
                                num_removed);
      context_->SetEnforcementLiterals(ct_index, tmp_enforcement_);
    }
  }
  return kOk;
}

void CpModelPresolver::ExtractAtMostOneFromLinear(int c) {
  const ConstraintProto& ct = context_->Constraint(c);
  if (HasEnforcementLiteral(ct)) return;
  DeterministicTimer<{.scale = 2.3e-08, .offset = 1.5e-07}> timer(
      time_limit_, ct.linear().vars_size());
  const Domain rhs = ReadDomainFromProto(ct.linear());

  const LinearConstraintProto& arg = ct.linear();
  const int num_vars = arg.vars_size();
  const auto [min_sum, max_sum] = context_->ComputeMinMaxActivity(arg);
  for (const int type : {0, 1}) {
    std::vector<int> at_most_one;
    for (int i = 0; i < num_vars; ++i) {
      const int var = arg.vars(i);
      const int64_t coeff = arg.coeffs(i);
      if (context_->MinOf(var) != 0) continue;
      if (context_->MaxOf(var) != 1) continue;

      if (type == 0) {
        // TODO(user): we could add one more Boolean with a lower coeff as long
        // as we have lower_coeff + min_of_other_coeff > rhs.Max().
        if (min_sum + 2 * std::abs(coeff) > rhs.Max()) {
          at_most_one.push_back(coeff > 0 ? var : NegatedRef(var));
        }
      } else {
        if (max_sum - 2 * std::abs(coeff) < rhs.Min()) {
          at_most_one.push_back(coeff > 0 ? NegatedRef(var) : var);
        }
      }
    }
    if (at_most_one.size() > 1) {
      if (type == 0) {
        context_->UpdateRuleStats("linear: extracted at most one (max)");
      } else {
        context_->UpdateRuleStats("linear: extracted at most one (min)");
      }
      context_->AddConstraint([&](ConstraintProto* new_ct) {
        new_ct->set_name(ct.name());
        for (const int ref : at_most_one) {
          new_ct->mutable_at_most_one()->add_literals(ref);
        }
      });
    }
  }
}

namespace {

std::string Plural(int n, std::string_view s) {
  return n <= 1 ? absl::StrCat(n, " ", s)
                : absl::StrCat(FormatCounter(n), " ", s, "s");
};

// Buffers implications (lhs => rhs) merged by common lhs and flushes each
// merged bool_and to PresolveContext once, avoiding repeated ModifyConstraint()
// calls (and their O(size) debug validation checks).
class ImplicationMerger {
 public:
  ~ImplicationMerger() { CHECK(bool_ands_.empty()); }

  void Add(int lhs, int rhs) {
    if (const auto lhs_it = ref_to_index_.find(lhs);
        lhs_it != ref_to_index_.end()) {
      bool_ands_[lhs_it->second].second.push_back(rhs);
    } else if (const auto neg_rhs_it = ref_to_index_.find(NegatedRef(rhs));
               neg_rhs_it != ref_to_index_.end()) {
      bool_ands_[neg_rhs_it->second].second.push_back(NegatedRef(lhs));
    } else {
      ref_to_index_[lhs] = bool_ands_.size();
      bool_ands_.push_back({lhs, {rhs}});
    }
  }

  int NumConstraints() const { return bool_ands_.size(); }

  void Flush(PresolveContext* context) {
    for (const auto& [lhs, rhs_literals] : bool_ands_) {
      context->AddConstraint([lhs, &rhs_literals](ConstraintProto* new_ct) {
        new_ct->add_enforcement_literal(lhs);
        new_ct->mutable_bool_and()->mutable_literals()->Assign(
            rhs_literals.begin(), rhs_literals.end());
      });
    }
    bool_ands_.clear();
    ref_to_index_.clear();
  }

 private:
  // Preserves deterministic insertion order.
  std::vector<std::pair<int, std::vector<int>>> bool_ands_;
  absl::flat_hash_map<int, int> ref_to_index_;
};

class SimpleDuplicateImplicationDetector {
 public:
  void AddClause2(int a, int b) {
    set_.insert({std::min(a, b), std::max(a, b)});
  }

  void AddImplication(int a, int b) { AddClause2(NegatedRef(a), b); }

  void AddAtMostOneImplicationsIfNotTooBig(absl::Span<const int> literals) {
    if (literals.empty()) return;
    const int64_t extra = literals.size() * (literals.size() - 1) / 2;
    if (set_.size() + extra > 1e7) return;

    for (int i = 0; i < literals.size(); ++i) {
      for (int j = i + 1; j < literals.size(); ++j) {
        const int min =
            std::min(NegatedRef(literals[i]), NegatedRef(literals[j]));
        const int max =
            std::max(NegatedRef(literals[i]), NegatedRef(literals[j]));
        set_.insert({min, max});
      }
    }
  }

  int64_t NumAdded() const { return set_.size(); }

  bool ContainsClause2(int a, int b) const {
    return set_.contains({std::min(a, b), std::max(a, b)});
  }

 private:
  // We encode a => b as (not(a) or b).
  absl::flat_hash_set<std::pair<int, int>> set_;
};

struct ReconstructedBoolAnd {
  std::vector<int> enforcements;
  std::vector<int> literals;
};

template <typename ClauseContainer>
void ExtractClausesToContext(
    absl::Span<const int> amo_or_exo_still_present,
    absl::Span<const int> index_mapping, const ClauseContainer& container,
    PresolveContext* context, absl::Span<const uint8_t> skip_clause = {},
    absl::Span<const std::vector<int>> extra_clauses = {},
    absl::Span<const ReconstructedBoolAnd> reconstructed_bool_ands = {}) {
  // Avoid adding bool_and already encoded in amo or exo.
  // The algo here is fast but doesn't work if there are too many amo/exo, so
  // we have a limit in place.
  SimpleDuplicateImplicationDetector already_there;
  {
    DeterministicTimer<{.scale = 1.6e-07}> timer(context->time_limit());
    for (const int c : amo_or_exo_still_present) {
      const ConstraintProto& ct = context->Constraint(c);
      CHECK(ct.enforcement_literal().empty());
      if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        already_there.AddAtMostOneImplicationsIfNotTooBig(
            ct.exactly_one().literals());
      } else {
        CHECK_EQ(ct.constraint_case(), ConstraintProto::kAtMostOne);
        already_there.AddAtMostOneImplicationsIfNotTooBig(
            ct.at_most_one().literals());
      }
    }
    timer.Advance(already_there.NumAdded());
  }

  // `amo_or_exo_still_present` is no longer needed; compact cleared slots so
  // re-inserting clauses reuses them instead of growing the constraints array.
  context->MaybeCompactEmptyConstraints(
      static_cast<int64_t>(container.NumClauses()) + extra_clauses.size() +
      reconstructed_bool_ands.size());

  // We regroup the "implication" into bool_and to have a more concise proto and
  // also for nicer information about the number of binary clauses.
  //
  // Important: however, we do not do that for the model used during postsolving
  // since the order of the constraints might be important there depending on
  // how we perform the postsolve.
  ImplicationMerger implications;
  DeterministicTimer2<{.scale1 = 3.7e-08, .scale2 = 6.6e-08, .offset = 1.1e-07}>
      timer(context->time_limit());
  auto literal_to_ref = [index_mapping](Literal l) {
    const int var = index_mapping[l.Variable().value()];
    DCHECK_GE(var, 0);
    return l.IsPositive() ? var : NegatedRef(var);
  };
  auto add_proto_clause = [&](absl::Span<const int> proto_clause) {
    // TODO(user): Be smarter in how we regroup clause of size 2?
    if (proto_clause.size() == 2) {
      const int ref_a = proto_clause[0];
      const int ref_b = proto_clause[1];
      if (already_there.ContainsClause2(ref_a, ref_b)) {
        context->UpdateRuleStats("bool_and: remove since already in amo");
        return;
      }
      implications.Add(NegatedRef(ref_a), ref_b);
      return;
    }
    context->AddConstraint([&proto_clause](ConstraintProto* new_ct) {
      *new_ct->mutable_bool_or()->mutable_literals() = {proto_clause.begin(),
                                                        proto_clause.end()};
    });
  };

  int num_non_empty_clauses = 0;
  std::vector<int> proto_clause;
  for (int i = 0; i < container.NumClauses(); ++i) {
    if (i < skip_clause.size() && skip_clause[i]) continue;
    const auto& clause = container.Clause(i);
    if (clause.empty()) continue;
    ++num_non_empty_clauses;
    proto_clause.clear();
    proto_clause.reserve(clause.size());
    for (const Literal l : clause) {
      proto_clause.push_back(literal_to_ref(l));
    }
    add_proto_clause(proto_clause);
  }
  for (const std::vector<int>& extra_clause : extra_clauses) {
    if (extra_clause.empty()) continue;
    ++num_non_empty_clauses;
    add_proto_clause(extra_clause);
  }
  implications.Flush(context);
  for (const ReconstructedBoolAnd& reconstructed : reconstructed_bool_ands) {
    ++num_non_empty_clauses;
    context->AddEnforcedConstraint(
        reconstructed.enforcements, [&reconstructed](ConstraintProto* new_ct) {
          *new_ct->mutable_bool_and()->mutable_literals() = {
              reconstructed.literals.begin(), reconstructed.literals.end()};
        });
  }
  timer.Advance(container.NumClauses() + extra_clauses.size() +
                    reconstructed_bool_ands.size(),
                num_non_empty_clauses);

  DCHECK(context->ConstraintVariableUsageIsConsistent());
}

FeasibilityStatus ExtractClausesToMappingModelProto(
    absl::Span<const int> index_mapping, const SatPostsolver& container,
    PresolveContext* context, TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1.9e-07, .offset = 1.3e-07}> timer(
      time_limit, container.NumClauses());

  // We regroup the "implication" into bool_and to have a more concise proto and
  // also for nicer information about the number of binary clauses.
  //
  // Important: however, we do not do that for the model used during postsolving
  // since the order of the constraints might be important there depending on
  // how we perform the postsolve.
  std::vector<bool> in_postsolver(index_mapping.size(), false);
  for (int i = 0; i < container.NumClauses(); ++i) {
    const auto& clause = container.Clause(i);
    if (clause.empty()) continue;
    ConstraintProto* ct = context->NewMappingConstraint(__FILE__, __LINE__);
    ct->mutable_bool_or()->mutable_literals()->Reserve(clause.size());
    for (const Literal l : clause) {
      in_postsolver[l.Variable().value()] = true;
      const int var = index_mapping[l.Variable().value()];
      DCHECK_GE(var, 0);
      if (l.IsPositive()) {
        ct->mutable_bool_or()->add_literals(var);
      } else {
        ct->mutable_bool_or()->add_literals(NegatedRef(var));
      }
    }
  }

  // We mark as removed any variables removed by the pure SAT presolve.
  // This is mainly to discover or avoid bugs as we might have stale entries
  // in our encoding hash-map for instance.
  //
  // Note that if a variable was removed without appearing in any postsolve
  // clause (for instance, because all clauses containing it were subsumed), we
  // must fix it now since MarkVariableAsRemoved() will skip the unused variable
  // fixing at the end of presolve.
  for (int i = 0; i < index_mapping.size(); ++i) {
    const int var = index_mapping[i];
    if (var < 0) continue;
    if (context->VarToConstraints(var).empty()) {
      if (!in_postsolver[i] && !context->IsFixed(var)) {
        if (context->SetLiteralToFalse(var).unsat()) return kUnsat;
      }
      context->MarkVariableAsRemoved(var);
    }
  }
  return kOk;
}

}  // namespace

// TODO(user): It is probably more efficient to keep all the bool_and in a
// global place during all the presolve, and just output them at the end
// rather than modifying more than once the proto.
FeasibilityStatus CpModelPresolver::ConvertToBoolAnd() {
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  DeterministicTimer2<{.scale1 = 1.6e-08, .scale2 = 1.1e-07, .offset = 3.4e-08}>
      timer(time_limit_);
  ImplicationMerger implications;
  const int num_constraints = context_->NumConstraints();
  int num_removed = 0;
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;

    if (ct.constraint_case() == ConstraintProto::kBoolOr &&
        ct.bool_or().literals().size() == 2) {
      implications.Add(NegatedRef(ct.bool_or().literals(0)),
                       ct.bool_or().literals(1));
      context_->ClearConstraint(c);
      ++num_removed;
      continue;
    }

    if (ct.constraint_case() == ConstraintProto::kAtMostOne &&
        ct.at_most_one().literals().size() == 2) {
      implications.Add(ct.at_most_one().literals(0),
                       NegatedRef(ct.at_most_one().literals(1)));
      context_->ClearConstraint(c);
      ++num_removed;
      continue;
    }
  }
  context_->MaybeCompactEmptyConstraints(implications.NumConstraints());
  implications.Flush(context_);
  timer.Advance(num_constraints, num_removed);

  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  return kOk;
}

// TODO(user): It might make sense to run this in parallel. The same apply for
// other expansive and self-contains steps like symmetry detection, etc...
FeasibilityStatus CpModelPresolver::Probe() {
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  auto probing_logger =
      std::make_unique<ScopedTimeLogger>(__FUNCTION__, logger_, time_limit_);

  Model model;
  // Count the deterministic time spent on the local model, on all exit paths.
  ScopedDeterministicTimeAccounting dtime_accounting(
      time_limit_, model.GetOrCreate<TimeLimit>());
  const FeasibilityStatus load_status = LoadModelForProbing(context_, &model);
  dtime_accounting.AccountNow();
  if (load_status.unsat()) return kUnsat;

  // Probe.
  //
  // TODO(user): Compute the transitive reduction instead of just the
  // equivalences, and use the newly learned binary clauses?
  auto* implication_graph = model.GetOrCreate<BinaryImplicationGraph>();
  auto* sat_solver = model.GetOrCreate<SatSolver>();
  auto* mapping = model.GetOrCreate<CpModelMapping>();
  auto* prober = model.GetOrCreate<Prober>();

  // Try to detect trivial clauses thanks to implications.
  // This can be slow, so we bound the amount of work done.
  //
  // Idea: If we have l1, l2 in a bool_or and not(l1) => l2, the constraint is
  // always true.
  //
  // Correctness: Note that we always replace a clause with another one that
  // subsumes it. So we are correct even if new clauses are learned and used
  // for propagation along the way.
  //
  // TODO(user): Improve the algo?
  enum class ProbeActionKind {
    kReduceEnforcedToImplication,
    kSimplifyEnforcement,
    kReduceBoolOrToImplication,
    kSimplifyBoolOr,
  };
  struct ProbeAction {
    int c;
    ProbeActionKind kind;
    int decision_ref = 0;
    int other_ref = 0;
  };
  // Defer mutations until after scanning to do them in deterministic order
  // (doing then during the non-deterministic scan would populate the "dirty
  // constraint" SparseBitset in non-deterministic order too, leading to
  // non-determinism).
  std::vector<ProbeAction> actions;
  const auto& assignment = sat_solver->Assignment();
  prober->SetPropagationCallback([&](Literal decision) {
    if (probing_logger->WorkLimitIsReached()) return;
    const int decision_var =
        mapping->GetProtoVariableFromBooleanVariable(decision.Variable());
    if (decision_var < 0) return;
    actions.clear();
    DeterministicTimer2<{.scale1 = 2.8e-07, .scale2 = 3.4e-09}> timer(
        time_limit_);
    uint64_t work_done = 0;
    for (const int c : context_->VarToConstraints(decision_var)) {
      if (c < 0) continue;
      const ConstraintProto& ct = context_->Constraint(c);
      if (ct.enforcement_literal().size() > 2) {
        // Any l for which decision => l can be removed.
        //
        // If decision => not(l), constraint can never be satisfied. However
        // because we don't know if this constraint was part of the
        // propagation we replace it by an implication.
        //
        // TODO(user): remove duplication with code below.
        // TODO(user): If decision appear positively, we could potentially
        // remove a bunch of terms (all the ones involving variables implied
        // by the decision) from the inner constraint, especially in the
        // linear case.
        int decision_ref;
        int false_ref;
        bool decision_is_positive = false;
        bool has_false_literal = false;
        bool simplification_possible = false;
        work_done += ct.enforcement_literal().size();
        for (const int ref : ct.enforcement_literal()) {
          const Literal lit = mapping->Literal(ref);
          if (PositiveRef(ref) == decision_var) {
            decision_ref = ref;
            decision_is_positive = assignment.LiteralIsTrue(lit);
            if (!decision_is_positive) break;
            continue;
          }
          if (assignment.LiteralIsFalse(lit)) {
            false_ref = ref;
            has_false_literal = true;
          } else if (assignment.LiteralIsTrue(lit)) {
            // If decision => l, we can remove l from the list.
            simplification_possible = true;
          }
        }
        if (!decision_is_positive) continue;

        if (has_false_literal) {
          context_->UpdateRuleStats(
              "probing: reduced enforced constraint to implication");
          actions.push_back({c, ProbeActionKind::kReduceEnforcedToImplication,
                             decision_ref, false_ref});
          continue;
        }

        if (simplification_possible) {
          context_->UpdateRuleStats("probing: simplified enforcement list");
          actions.push_back({c, ProbeActionKind::kSimplifyEnforcement});
        }
        continue;
      }

      if (ct.constraint_case() != ConstraintProto::kBoolOr) continue;
      if (ct.bool_or().literals().size() <= 2) continue;

      int decision_ref;
      int true_ref;
      bool decision_is_negative = false;
      bool has_true_literal = false;
      bool simplification_possible = false;
      work_done += ct.bool_or().literals().size();
      for (const int ref : ct.bool_or().literals()) {
        const Literal lit = mapping->Literal(ref);
        if (PositiveRef(ref) == decision_var) {
          decision_ref = ref;
          decision_is_negative = assignment.LiteralIsFalse(lit);
          if (!decision_is_negative) break;
          continue;
        }
        if (assignment.LiteralIsTrue(lit)) {
          true_ref = ref;
          has_true_literal = true;
        } else if (assignment.LiteralIsFalse(lit)) {
          // If not(l1) => not(l2), we can remove l2 from the clause.
          simplification_possible = true;
        }
      }
      if (!decision_is_negative) continue;

      if (has_true_literal) {
        context_->UpdateRuleStats("probing: bool_or reduced to implication");
        actions.push_back({c, ProbeActionKind::kReduceBoolOrToImplication,
                           decision_ref, true_ref});
        continue;
      }

      if (simplification_possible) {
        context_->UpdateRuleStats("probing: simplified clauses");
        actions.push_back({c, ProbeActionKind::kSimplifyBoolOr});
      }
    }
    timer.Advance(context_->VarToConstraints(decision_var).size(), work_done);

    absl::c_sort(actions, [](const ProbeAction& a, const ProbeAction& b) {
      return a.c < b.c;
    });
    for (const ProbeAction& action : actions) {
      const int c = action.c;
      const ConstraintProto& ct = context_->Constraint(c);
      switch (action.kind) {
        case ProbeActionKind::kReduceEnforcedToImplication: {
          context_->ModifyConstraint(c, [&](ConstraintProto* mutable_ct) {
            mutable_ct->Clear();
            mutable_ct->add_enforcement_literal(action.decision_ref);
            mutable_ct->mutable_bool_and()->add_literals(
                NegatedRef(action.other_ref));
          });
          break;
        }
        case ProbeActionKind::kSimplifyEnforcement: {
          tmp_kept_literals_.clear();
          for (const int ref : ct.enforcement_literal()) {
            if (PositiveRef(ref) != decision_var &&
                assignment.LiteralIsTrue(mapping->Literal(ref))) {
              continue;
            }
            tmp_kept_literals_.push_back(ref);
          }
          context_->SetEnforcementLiterals(c, tmp_kept_literals_);
          break;
        }
        case ProbeActionKind::kReduceBoolOrToImplication: {
          // This will later be merged with the current implications and removed
          // if it is a duplicate.
          context_->SetTypeAndBoolArgument(
              c, ConstraintProto::kBoolOr,
              {action.decision_ref, action.other_ref});
          break;
        }
        case ProbeActionKind::kSimplifyBoolOr: {
          tmp_kept_literals_.clear();
          for (const int ref : ct.bool_or().literals()) {
            if (PositiveRef(ref) != decision_var &&
                assignment.LiteralIsFalse(mapping->Literal(ref))) {
              continue;
            }
            tmp_kept_literals_.push_back(ref);
          }
          context_->SetTypeAndBoolArgument(c, ConstraintProto::kBoolOr,
                                           tmp_kept_literals_);
          break;
        }
      }
    }
  });

  prober->ProbeBooleanVariables(
      context_->params().probing_deterministic_time_limit());
  dtime_accounting.AccountNow();

  for (const auto& [expr, ub] : model.GetOrCreate<RootLevelLinear2Bounds>()
                                    ->GetSortedNonTrivialUpperBounds()) {
    if (expr.vars[0] == kNoIntegerVariable ||
        expr.vars[1] == kNoIntegerVariable) {
      continue;
    }
    const IntegerVariable var0 = PositiveVariable(expr.vars[0]);
    const IntegerVariable var1 = PositiveVariable(expr.vars[1]);
    const int proto_var0 = mapping->GetProtoVariableFromIntegerVariable(var0);
    const int proto_var1 = mapping->GetProtoVariableFromIntegerVariable(var1);
    if (proto_var0 < 0 || proto_var1 < 0) continue;
    const int64_t coeff0 = VariableIsPositive(expr.vars[0])
                               ? expr.coeffs[0].value()
                               : -expr.coeffs[0].value();
    const int64_t coeff1 = VariableIsPositive(expr.vars[1])
                               ? expr.coeffs[1].value()
                               : -expr.coeffs[1].value();
    constraint_presolver_->known_linear2().Add(
        GetLinearExpression2FromProto(proto_var0, coeff0, proto_var1, coeff1),
        kMinIntegerValue, ub);
  }

  probing_logger->AddCounter("probed", prober->num_decisions());
  if (sat_solver->ModelIsUnsat() || !implication_graph->DetectEquivalences()) {
    return context_->NotifyUnsat("during probing");
  }

  time_limit_->ResetHistory();

  // Update the presolve context with fixed Boolean variables.
  int num_fixed = 0;
  CHECK_EQ(sat_solver->CurrentDecisionLevel(), 0);
  for (int i = 0; i < sat_solver->LiteralTrail().Index(); ++i) {
    const Literal l = sat_solver->LiteralTrail()[i];
    const int var = mapping->GetProtoVariableFromBooleanVariable(l.Variable());
    if (var >= 0) {
      const int ref = l.IsPositive() ? var : NegatedRef(var);
      if (context_->IsFixed(ref)) continue;
      ++num_fixed;
      if (context_->SetLiteralToTrue(ref).unsat()) return kUnsat;
    }
  }
  probing_logger->AddCounter("fixed_bools", num_fixed);

  int num_equiv = 0;
  int num_changed_bounds = 0;
  const int num_variables = context_->NumVariables();
  {
    DeterministicTimer2<{
        .scale1 = 4.0e-09, .scale2 = 7.1e-07, .offset = 1.4e-08}>
        timer(time_limit_);
    auto* integer_trail = model.GetOrCreate<IntegerTrail>();
    for (int var = 0; var < num_variables; ++var) {
      // Restrict IntegerVariable domain.
      // Note that Boolean are already dealt with above.
      if (!mapping->IsBoolean(var)) {
        bool changed = false;
        if (context_
                ->IntersectDomainWith(
                    var, integer_trail->LevelZeroDomain(mapping->Integer(var)),
                    &changed)
                .unsat()) {
          return kUnsat;
        }
        if (changed) ++num_changed_bounds;
        continue;
      }

      // Add Boolean equivalence relations.
      const Literal l = mapping->Literal(var);
      const Literal r = implication_graph->RepresentativeOf(l);
      if (r != l) {
        ++num_equiv;
        const int r_var =
            mapping->GetProtoVariableFromBooleanVariable(r.Variable());
        CHECK_GE(r_var, 0);
        if (context_
                ->StoreBooleanEqualityRelation(
                    var, r.IsPositive() ? r_var : NegatedRef(r_var))
                .unsat()) {
          return kUnsat;
        }
      }
    }
    timer.Advance(num_variables, num_changed_bounds + num_equiv);
  }
  probing_logger->AddCounter("new_bounds", num_changed_bounds);
  probing_logger->AddCounter("equiv", num_equiv);
  probing_logger->AddCounter("new_binary_clauses",
                             prober->num_new_binary_clauses());

  // Note that we prefer to run this after we exported all equivalence to the
  // context, so that our enforcement list can be presolved to the best of our
  // knowledge.
  if (DetectDuplicateConstraintsWithDifferentEnforcements(
          mapping, implication_graph, model.GetOrCreate<Trail>())
          .unsat()) {
    return kUnsat;
  }

  // Display info.
  probing_logger.reset();

  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  // Run clique merging using detected implications from probing.
  if (context_->params().merge_at_most_one_work_limit() > 0.0) {
    ScopedTimeLogger max_clique_logger("MaxClique", logger_, time_limit_);
    std::vector<std::vector<Literal>> cliques;
    std::vector<int> clique_ct_index;

    // TODO(user): On large model, most of the time is spend in this copy,
    // clearing and updating the constraint variable graph...
    int64_t num_literals_before = 0;
    const int num_constraints = context_->NumConstraints();
    {
      DeterministicTimer2<{
          .scale1 = 1.1e-08, .scale2 = 6.8e-08, .offset = 3.9e-09}>
          timer(time_limit_);
      int work_done = 0;
      for (int c = 0; c < num_constraints; ++c) {
        const ConstraintProto& ct = context_->Constraint(c);
        if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
          std::vector<Literal> clique;
          work_done += ct.at_most_one().literals().size();
          for (const int ref : ct.at_most_one().literals()) {
            clique.push_back(mapping->Literal(ref));
          }
          num_literals_before += clique.size();
          cliques.push_back(clique);
          context_->ClearConstraint(c);
        } else if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
          if (ct.enforcement_literal().size() != 1) continue;
          const Literal enforcement =
              mapping->Literal(ct.enforcement_literal(0));
          work_done += ct.bool_and().literals().size();
          for (const int ref : ct.bool_and().literals()) {
            if (ref == ct.enforcement_literal(0)) continue;
            num_literals_before += 2;
            cliques.push_back({enforcement, mapping->Literal(ref).Negated()});
          }
          context_->ClearConstraint(c);
        }
      }
      timer.Advance(num_constraints, work_done);
    }
    const int64_t num_old_cliques = cliques.size();

    // We adapt the limit if there is a lot of literals in amo/implications.
    // Usually we can have big reduction on large problem so it seems
    // worthwhile.
    double limit = context_->params().merge_at_most_one_work_limit();
    if (num_literals_before > 1e6) {
      limit *= num_literals_before / 1e6;
    }

    implication_graph->MergeAtMostOnes(absl::MakeSpan(cliques),
                                       SafeDoubleToInt64(limit));
    dtime_accounting.AccountNow();

    const int64_t num_cliques_to_add = absl::c_count_if(
        cliques,
        [](const std::vector<Literal>& clique) { return !clique.empty(); });
    context_->MaybeCompactEmptyConstraints(num_cliques_to_add);

    // Note that because TransformIntoMaxCliques() extend cliques, we are ok
    // to ignore any unmapped literal. In case of equivalent literals, we always
    // use the smaller indices as a representative, so we should be good.
    int num_new_cliques = 0;
    int64_t num_literals_after = 0;
    {
      DeterministicTimer<{.scale = 9.6e-08, .offset = 3.7e-09}> timer(
          time_limit_);
      for (const std::vector<Literal>& clique : cliques) {
        if (clique.empty()) continue;
        num_new_cliques++;
        num_literals_after += clique.size();
        const int new_c = context_->AddConstraint([&](ConstraintProto* new_ct) {
          for (const Literal literal : clique) {
            const int var = mapping->GetProtoVariableFromBooleanVariable(
                literal.Variable());
            if (var < 0) continue;
            if (literal.IsPositive()) {
              new_ct->mutable_at_most_one()->add_literals(var);
            } else {
              new_ct->mutable_at_most_one()->add_literals(NegatedRef(var));
            }
          }
        });

        // Make sure we do not have duplicate variable reference.
        //
        // Tricky: note that it is important to not use dual reduction here as
        // not all constraints are in the proto during the loop.
        if (context_->CanonicalizeConstraint(new_c).unsat()) return kUnsat;
      }
      timer.Advance(num_literals_after);
    }
    if (num_new_cliques != num_old_cliques) {
      context_->UpdateRuleStats("at_most_one: transformed into max clique");
    }

    if (num_old_cliques != num_new_cliques ||
        num_literals_before != num_literals_after) {
      max_clique_logger.AddMessage(
          absl::StrCat("Merged ", Plural(num_old_cliques, "constraint"),
                       " with ", Plural(num_literals_before, "literal"),
                       " into ", Plural(num_new_cliques, "constraint"),
                       " with ", Plural(num_literals_after, "literal")));
    }
  }
  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  return kOk;
}

namespace {

FeasibilityStatus FixFromAssignment(const VariablesAssignment& assignment,
                                    absl::Span<const int> var_mapping,
                                    PresolveContext* context) {
  const int num_vars = assignment.NumberOfVariables();
  for (int i = 0; i < num_vars; ++i) {
    const Literal lit(BooleanVariable(i), true);
    const int ref = var_mapping[i];
    if (ref < 0) continue;
    if (assignment.LiteralIsTrue(lit)) {
      if (context->SetLiteralToTrue(ref).unsat()) return kUnsat;
    } else if (assignment.LiteralIsFalse(lit)) {
      if (context->SetLiteralToFalse(ref).unsat()) return kUnsat;
    }
  }
  return kOk;
}

}  // namespace

// TODO(user): What to do with the at_most_one/exactly_one constraints?
// currently we do not take them into account here.
FeasibilityStatus CpModelPresolver::PresolvePureSatPart() {
  // TODO(user): Reenable some SAT presolve with
  // keep_all_feasible_solutions set to true.
  if (context_->params().keep_all_feasible_solutions_in_presolve()) {
    return kOk;
  }
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  const auto unsat = [this]() {
    return context_->NotifyUnsat("Proved Infeasible during SAT presolve");
  };

  // Compute a dense re-indexing for the Booleans of the problem.
  int num_variables = 0;
  int num_ignored_variables = 0;
  const int total_num_vars = context_->NumVariables();
  std::vector<int> new_index(total_num_vars, -1);
  std::vector<int> new_to_old_index;
  {
    DeterministicTimer<{.scale = 2.1e-08, .offset = 5.1e-07}> timer(
        time_limit_, total_num_vars);
    for (int i = 0; i < total_num_vars; ++i) {
      if (!context_->CanBeUsedAsLiteral(i)) {
        ++num_ignored_variables;
        continue;
      }

      // This is important to not assign variable in equivalence to random
      // values.
      if (context_->VarToConstraints(i).empty()) continue;

      new_to_old_index.push_back(i);
      new_index[i] = num_variables++;
      DCHECK_EQ(num_variables, new_to_old_index.size());
    }
  }
  const int num_proto_variables = num_variables;

  // The conversion from proto index to remapped Literal.
  auto convert = [&new_index](int ref) {
    const int index = new_index[PositiveRef(ref)];
    DCHECK_NE(index, -1);
    return Literal(BooleanVariable(index), RefIsPositive(ref));
  };

  // Load the pure-SAT part in a fresh Model.
  //
  // TODO(user): The removing and adding back of the same clause when nothing
  // happens in the presolve "seems" bad. That said, complexity wise, it is
  // a lot faster that what happens in the presolve though.
  //
  // TODO(user): Add the "small" at-most-one constraints to the SAT presolver by
  // expanding them to implications? that could remove a lot of clauses. Do that
  // when we are sure we don't load duplicates at_most_one/implications in the
  // solver. Ideally, the pure sat presolve could be improved to handle at most
  // one, and we could merge this with what the ProcessSetPPC() is doing.
  Model local_model;
  local_model.GetOrCreate<TimeLimit>()->MergeWithGlobalTimeLimit(time_limit_);
  // Count the deterministic time spent on the local model, on all exit paths.
  ScopedDeterministicTimeAccounting dtime_accounting(
      time_limit_, local_model.GetOrCreate<TimeLimit>());
  local_model.GetOrCreate<ModelSharedTimeLimit>()->DisableStop();
  *local_model.GetOrCreate<SatParameters>() = context_->params();
  auto* sat_solver = local_model.GetOrCreate<SatSolver>();
  auto* graph = local_model.GetOrCreate<BinaryImplicationGraph>();
  sat_solver->SetNumVariables(num_variables);

  // Fix variables if any. Because we might not have reached the presolve "fixed
  // point" above, some variable in the added clauses might be fixed. We need to
  // indicate this to the SAT presolver.
  for (const int var : new_to_old_index) {
    if (context_->IsFixed(var)) {
      if (context_->LiteralIsTrue(var)) {
        if (!sat_solver->AddUnitClause({convert(var)})) return unsat();
      } else {
        if (!sat_solver->AddUnitClause({convert(NegatedRef(var))})) {
          return unsat();
        }
      }
    }
  }

  std::vector<Literal> clause;
  int num_removed_constraints = 0;
  int num_ignored_constraints = 0;
  const bool load_amo = context_->params().load_at_most_ones_in_sat_presolve();
  std::vector<int> amo_or_exo_still_present;
  std::vector<std::vector<int>> temp_var_enforcements;
  {
    DeterministicTimer2<{.scale1 = 4.4e-08, .scale2 = 6.4e-08}> timer(
        time_limit_, context_->NumConstraints(), 0);
    for (int c = 0; c < context_->NumConstraints(); ++c) {
      const ConstraintProto& ct = context_->Constraint(c);

      if (ct.constraint_case() == ConstraintProto::kBoolOr) {
        ++num_removed_constraints;
        timer.Advance(0, ct.bool_or().literals().size() +
                             ct.enforcement_literal().size());
        clause.clear();
        for (const int ref : ct.bool_or().literals()) {
          clause.push_back(convert(ref));
        }
        for (const int ref : ct.enforcement_literal()) {
          clause.push_back(convert(ref).Negated());
        }
        sat_solver->AddProblemClause(clause);

        context_->ClearConstraint(c);
        continue;
      }

      // TODO(user): we should probably make sure we don't have empty amo.
      if (ct.constraint_case() == ConstraintProto::kAtMostOne &&
          ct.enforcement_literal().empty() &&
          !ct.at_most_one().literals().empty()) {
        if (load_amo) {
          timer.Advance(0, ct.at_most_one().literals().size());
          clause.clear();
          for (const int ref : ct.at_most_one().literals()) {
            clause.push_back(convert(ref));
          }
          if (!graph->AddAtMostOne(clause)) return unsat();

          ++num_removed_constraints;
          context_->ClearConstraint(c);
          continue;
        } else {
          amo_or_exo_still_present.push_back(c);
        }
      }

      if (ct.constraint_case() == ConstraintProto::kExactlyOne &&
          ct.enforcement_literal().empty()) {
        if (load_amo) {
          timer.Advance(0, ct.exactly_one().literals().size());
          clause.clear();
          for (const int ref : ct.exactly_one().literals()) {
            clause.push_back(convert(ref));
          }

          // We load it as two constraints.
          if (!graph->AddAtMostOne(clause)) return unsat();
          sat_solver->AddProblemClause(clause);

          ++num_removed_constraints;
          context_->ClearConstraint(c);
          continue;
        } else {
          amo_or_exo_still_present.push_back(c);
        }
      }

      if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
        ++num_removed_constraints;
        const int left_size = ct.enforcement_literal().size();
        const int right_size = ct.bool_and().literals().size();
        timer.Advance(0, left_size + right_size);
        clause.clear();
        clause.reserve(left_size + 1);
        for (const int ref : ct.enforcement_literal()) {
          clause.push_back(convert(ref).Negated());
        }

        // Encode multi-enforced bool_and with a temporary non-removable Boolean
        // variable whenever doing so uses fewer literals than direct expansion.
        const int64_t expanded_literals =
            static_cast<int64_t>(left_size + 1) * right_size;
        const int64_t encoded_literals = (left_size + 1) + 2 * right_size;
        if (encoded_literals < expanded_literals) {
          const BooleanVariable temp_var = sat_solver->NewBooleanVariable();
          DCHECK_EQ(temp_var.value(), num_variables);
          ++num_variables;
          new_to_old_index.push_back(-1);
          temp_var_enforcements.emplace_back(ct.enforcement_literal().begin(),
                                             ct.enforcement_literal().end());

          const Literal implied(temp_var, true);
          for (const int ref : ct.bool_and().literals()) {
            sat_solver->AddProblemClause({implied.Negated(), convert(ref)});
          }
          clause.push_back(implied);
          sat_solver->AddProblemClause(clause);
        } else {
          // The last literal will be replaced below.
          clause.push_back(Literal(kNoLiteralIndex));
          for (const int ref : ct.bool_and().literals()) {
            clause.back() = convert(ref);
            sat_solver->AddProblemClause(clause);
          }
        }

        context_->ClearConstraint(c);
        continue;
      }

      if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
        continue;
      }

      ++num_ignored_constraints;
    }
  }
  if (sat_solver->ModelIsUnsat()) return unsat();

  // Abort early if there was no Boolean constraints.
  if (num_removed_constraints == 0) return kOk;

  // Compact cleared SAT constraints early when no saved indices remain in
  // `amo_or_exo_still_present`, avoiding graph erasures and freeing constraint
  // slots before running the SAT presolver.
  if (amo_or_exo_still_present.empty()) {
    context_->MaybeCompactEmptyConstraints(/*num_to_add=*/0);
  }

  // Mark the variables appearing elsewhere or in the objective as non-removable
  // by the sat presolver. Temporary bool_and Booleans in
  // [num_proto_variables, num_variables) stay non-removable (but fixable).
  //
  // TODO(user): do not remove variable that appear in the decision heuristic?
  // TODO(user): We could go further for variable with only one polarity by
  // removing variable from the objective if they can be set to their "low"
  // objective value, and also removing enforcement literal that can be set to
  // false and don't appear elsewhere.
  int num_in_extra_constraints = 0;
  std::vector<bool> can_be_removed(num_variables, false);
  {
    DeterministicTimer<{.scale = 5.0e-08}> timer(time_limit_,
                                                 num_proto_variables);
    for (int i = 0; i < num_proto_variables; ++i) {
      const int var = new_to_old_index[i];
      if (context_->VarToConstraints(var).empty()) {
        can_be_removed[i] = true;
      } else {
        // That might correspond to the objective or a variable with an affine
        // relation that is still in the model.
        ++num_in_extra_constraints;
      }
    }
  }

  // The "full solver" postsolve does not support changing the value of a
  // variable from the solution of the presolved problem, and we do need this
  // for blocked clause. It should be possible to allow for this by adding extra
  // variable to the mapping model at presolve and some linking constraints, but
  // this is messy.
  //
  // We also disable this if the user asked for tightened domain as this might
  // fix variable to a potentially infeasible value, and just correct them later
  // during postsolve of a particular solution.
  SatParameters sat_params = context_->params();
  if (sat_params.debug_postsolve_with_full_solver() ||
      sat_params.fill_tightened_domains_in_response()) {
    sat_params.set_presolve_blocked_clause(false);
  }

  // This option is only supported by the custom postsolve code.
  if (!sat_params.debug_postsolve_with_full_solver()) {
    sat_params.set_filter_sat_postsolve_clauses(true);
  }

  SatPostsolver sat_postsolver(num_variables);

  // If the problem is a pure-SAT problem, we run the new SAT presolver.
  // This takes more time but it is usually worthwhile.
  //
  // Note that the probing that it does is faster than the
  // ProbeAndFindEquivalentLiteral() call below, but does not do equivalence
  // detection as completely, so we still apply the other "probing" code
  // afterwards even if it will not fix more literals, but it will do one pass
  // of proper equivalence detection.
  util_intops::StrongVector<LiteralIndex, LiteralIndex> equiv_map;
  if (!context_->params().debug_postsolve_with_full_solver() &&
      num_ignored_variables == 0 && num_ignored_constraints == 0 &&
      num_in_extra_constraints == 0) {
    // Some problems are formulated in such a way that our SAT heuristics
    // simply works without conflict. Get them out of the way first because it
    // is possible that the presolve lose this "lucky" ordering. This is in
    // particular the case on the SAT14.crafted.complete-xxx-... problems.
    if (!LookForTrivialSatSolution(/*deterministic_time_limit=*/5.0,
                                   &local_model, logger_)) {
      return unsat();
    }
    if (sat_solver->LiteralTrail().Index() == num_variables) {
      // Problem solved! We should be able to assign the solution.
      CHECK_EQ(FixFromAssignment(sat_solver->Assignment(), new_to_old_index,
                                 context_),
               kOk);
      return kOk;
    }

    SatPresolveOptions options;
    options.log_info = true;  // log_info;
    options.extract_binary_clauses_in_probing = false;
    options.use_transitive_reduction = false;
    options.deterministic_time_limit =
        context_->params().presolve_probing_deterministic_time_limit();
    options.use_equivalence_sat_sweeping =
        context_->params().inprocessing_use_sat_sweeping();

    auto* inprocessing = local_model.GetOrCreate<Inprocessing>();
    inprocessing->ProvideLogger(logger_);
    if (!inprocessing->PresolveLoop(options)) return unsat();
    for (const auto& c : local_model.GetOrCreate<PostsolveClauses>()->clauses) {
      sat_postsolver.Add(c[0], c);
    }

    // Probe + find equivalent literals.
    // TODO(user): Use a derived time limit in the probing phase.
    ProbeAndFindEquivalentLiteral(sat_solver, &sat_postsolver, &equiv_map,
                                  logger_);

    if (sat_solver->ModelIsUnsat()) return unsat();
  } else {
    // TODO(user): BVA takes time and does not seem to help on the minizinc
    // benchmarks. So we currently disable it, except if we are on a pure-SAT
    // problem, where we follow the default (true) or the user specified value.
    sat_params.set_presolve_use_bva(false);
  }

  // Disable BVA if we want to keep the symmetries.
  //
  // TODO(user): We could still do it, we just need to do in a symmetric way
  // and also update the generators to take into account the new variables. This
  // does not seem that easy.
  if (context_->params().keep_symmetry_in_presolve()) {
    sat_params.set_presolve_use_bva(false);
  }

  // Update the time limit of the initial propagation.
  if (!sat_solver->ResetToLevelZero()) return unsat();
  dtime_accounting.AccountNow();

  auto get_or_create_proto_var = [&](int v) -> int {
    if (new_to_old_index[v] == -1) {
      DCHECK_GE(v, num_proto_variables);
      DCHECK_LT(v, num_variables);
      new_to_old_index[v] = context_->NewBoolVarWithConjunction(
          temp_var_enforcements[v - num_proto_variables]);
    }
    return new_to_old_index[v];
  };

  // The "old" SAT presolve do not read at_most_ones.
  // So extract them back from the sat_solver, and only continue with submodel.
  graph->CleanupAllRemovedAndFixedVariables();
  graph->ResetAtMostOneIterator();
  std::vector<int> amo_proto_lits;
  while (true) {
    absl::Span<const Literal> amo = graph->NextAtMostOne();
    if (amo.empty()) break;

    amo_proto_lits.clear();
    amo_proto_lits.reserve(amo.size());
    for (Literal l : amo) {
      // TODO(user): ProbeAndFindEquivalentLiteral() do not register newly
      // found equivalence to the BinaryImplicationGraph, It should so that
      // we already get cleaned AMO here.
      if (l.Index() < equiv_map.size()) {
        l = Literal(equiv_map[l]);
      }

      const int var = get_or_create_proto_var(l.Variable().value());
      amo_proto_lits.push_back(l.IsPositive() ? var : NegatedRef(var));

      // These cannot be removed anymore by the old SAT presolver.
      can_be_removed[l.Variable().value()] = false;
    }

    // Re-add the amo to the proto.
    context_->AddConstraint([&amo_proto_lits](ConstraintProto* new_ct) {
      *new_ct->mutable_at_most_one()->mutable_literals() = {
          amo_proto_lits.begin(), amo_proto_lits.end()};
    });
  }

  // Apply the "old" SAT presolve.
  SatPresolver sat_presolver(&sat_postsolver, logger_);
  sat_presolver.SetNumVariables(num_variables);
  if (!equiv_map.empty()) {
    sat_presolver.SetEquivalentLiteralMapping(equiv_map);
  }
  sat_presolver.SetTimeLimit(time_limit_);
  sat_presolver.SetParameters(sat_params);

  // Load in the presolver.
  // Register the fixed variables with the postsolver.
  for (int i = 0; i < sat_solver->LiteralTrail().Index(); ++i) {
    sat_postsolver.FixVariable(sat_solver->LiteralTrail()[i]);
  }
  if (!sat_solver->ExtractClauses(&sat_presolver)) return unsat();

  // Run the presolve for a small number of passes.
  // TODO(user): Add a local time limit? this can be slow on big SAT problem.
  for (int i = 0; i < 1; ++i) {
    const int old_num_clause = sat_postsolver.NumClauses();
    if (!sat_presolver.Presolve(can_be_removed)) return unsat();
    if (old_num_clause == sat_postsolver.NumClauses()) break;
  }

  // Add any new variables to our internal structure.
  const int new_num_variables = sat_presolver.NumVariables();
  if (new_num_variables > num_variables) {
    VLOG(1) << "New variables added by the SAT presolver.";
    for (int i = num_variables; i < new_num_variables; ++i) {
      new_to_old_index.push_back(context_->NumVariables());
      context_->NewBoolVar("BVA");
    }

    // TODO(user): NewBoolVar() already call this each time.
    // Provide a batch interface? or we don't care.
    if (context_->InitializeNewDomains().unsat()) return kUnsat;
  }

  // Fold temporary bool_and Booleans back into kBoolAnd constraints when
  // possible, or materialize them into the model otherwise.
  const int num_temp_variables = num_variables - num_proto_variables;
  std::vector<uint8_t> skip_clause;
  std::vector<int> unit_literals_to_fix;
  std::vector<std::vector<int>> extra_clauses;
  std::vector<ReconstructedBoolAnd> reconstructed_bool_ands;
  if (num_temp_variables > 0) {
    for (int i = 0; i < sat_postsolver.NumClauses(); ++i) {
      for (const Literal l : sat_postsolver.Clause(i)) {
        get_or_create_proto_var(l.Variable().value());
      }
    }

    const int num_clauses = sat_presolver.NumClauses();
    std::vector<std::vector<int>> pos_clauses(num_temp_variables);
    std::vector<std::vector<int>> neg_clauses(num_temp_variables);
    for (int ci = 0; ci < num_clauses; ++ci) {
      int first_temp_var = -1;
      for (const Literal l : sat_presolver.Clause(ci)) {
        const int v = l.Variable().value();
        if (new_to_old_index[v] != -1) continue;
        if (first_temp_var == -1) {
          first_temp_var = v;
          const int t = v - num_proto_variables;
          if (l.IsPositive()) {
            pos_clauses[t].push_back(ci);
          } else {
            neg_clauses[t].push_back(ci);
          }
        } else {
          get_or_create_proto_var(first_temp_var);
          get_or_create_proto_var(v);
        }
      }
    }

    auto to_proto_ref = [&new_to_old_index](Literal l) -> int {
      const int var = new_to_old_index[l.Variable().value()];
      DCHECK_GE(var, 0);
      return l.IsPositive() ? var : NegatedRef(var);
    };

    skip_clause.assign(num_clauses, 0);
    for (int t = 0; t < num_temp_variables; ++t) {
      const int v = num_proto_variables + t;
      if (new_to_old_index[v] != -1) continue;
      if (pos_clauses[t].empty() || neg_clauses[t].empty()) {
        for (const int ci : pos_clauses[t]) skip_clause[ci] = 1;
        for (const int ci : neg_clauses[t]) skip_clause[ci] = 1;
        continue;
      }

      if (pos_clauses[t].size() != 1 ||
          !absl::c_all_of(neg_clauses[t], [&](int ci) {
            return sat_presolver.Clause(ci).size() == 2;
          })) {
        get_or_create_proto_var(v);
        continue;
      }

      const int pos_ci = pos_clauses[t][0];
      skip_clause[pos_ci] = 1;
      for (const int ci : neg_clauses[t]) skip_clause[ci] = 1;

      std::vector<int> enforcements;
      const auto& pos_c = sat_presolver.Clause(pos_ci);
      enforcements.reserve(pos_c.size() - 1);
      for (const Literal l : pos_c) {
        if (l.Variable().value() == v) continue;
        enforcements.push_back(to_proto_ref(l.Negated()));
      }
      gtl::STLSortAndRemoveDuplicates(&enforcements);

      std::vector<int> rhs_literals;
      rhs_literals.reserve(neg_clauses[t].size());
      for (const int ci : neg_clauses[t]) {
        const auto& neg_c = sat_presolver.Clause(ci);
        const Literal rhs_l =
            neg_c[0].Variable().value() == v ? neg_c[1] : neg_c[0];
        rhs_literals.push_back(to_proto_ref(rhs_l));
      }
      gtl::STLSortAndRemoveDuplicates(&rhs_literals);

      const bool rhs_contradiction =
          SortedLiteralsHaveOppositePair(rhs_literals) ||
          SortedLiteralsHaveOppositeAcross(enforcements, rhs_literals);
      if (rhs_contradiction) {
        if (enforcements.empty()) return unsat();
        if (enforcements.size() == 1) {
          unit_literals_to_fix.push_back(NegatedRef(enforcements[0]));
        } else {
          for (int& enf : enforcements) enf = NegatedRef(enf);
          extra_clauses.push_back(std::move(enforcements));
        }
        continue;
      }

      std::vector<int> filtered_rhs;
      filtered_rhs.reserve(rhs_literals.size());
      int enf_idx = 0;
      for (const int rhs : rhs_literals) {
        while (enf_idx < enforcements.size() && enforcements[enf_idx] < rhs) {
          ++enf_idx;
        }
        if (enf_idx >= enforcements.size() || enforcements[enf_idx] != rhs) {
          filtered_rhs.push_back(rhs);
        }
      }

      if (filtered_rhs.empty()) continue;
      if (enforcements.empty()) {
        for (const int rhs : filtered_rhs) {
          unit_literals_to_fix.push_back(rhs);
        }
      } else if (enforcements.size() == 1) {
        const int neg_enf = NegatedRef(enforcements[0]);
        for (const int rhs : filtered_rhs) {
          extra_clauses.push_back({neg_enf, rhs});
        }
      } else if (filtered_rhs.size() == 1) {
        for (int& enf : enforcements) enf = NegatedRef(enf);
        enforcements.push_back(filtered_rhs[0]);
        extra_clauses.push_back(std::move(enforcements));
      } else {
        reconstructed_bool_ands.push_back(
            {std::move(enforcements), std::move(filtered_rhs)});
      }
    }
  }

  // Fix variables if any.
  if (FixFromAssignment(sat_postsolver.assignment(), new_to_old_index, context_)
          .unsat()) {
    return kUnsat;
  }
  for (const int lit : unit_literals_to_fix) {
    if (context_->SetLiteralToTrue(lit).unsat()) return kUnsat;
  }

  // Add the presolver clauses back into the model.
  ExtractClausesToContext(amo_or_exo_still_present, new_to_old_index,
                          sat_presolver, context_, skip_clause, extra_clauses,
                          reconstructed_bool_ands);

  // Add the sat_postsolver clauses to mapping_model.
  return ExtractClausesToMappingModelProto(new_to_old_index, sat_postsolver,
                                           context_, time_limit_);
}

namespace {
class BasicClauseContainer {
 public:
  void SetNumVariables(int /*num_variables*/) {}
  void AddBinaryClause(Literal a, Literal b) { AddClause({a, b}); }
  void AddClause(absl::Span<const Literal> clause) { clauses_.Add(clause); }

  int NumClauses() const { return clauses_.size(); }
  absl::Span<const Literal> Clause(int index) const { return clauses_[index]; }

 private:
  CompactVectorVector<int, Literal> clauses_;
};
}  // namespace

FeasibilityStatus CpModelPresolver::PresolvePureSatProblem() {
  if (context_->params().keep_all_feasible_solutions_in_presolve() ||
      !context_->WorkingModel().assumptions().empty()) {
    return kOk;
  }
  const auto unsat = [this]() {
    return context_->NotifyUnsat("Proved Infeasible during SAT presolve");
  };

  Model local_model;
  LratProofHandler* lrat_proof_handler = context_->lrat_proof_handler();
  if (lrat_proof_handler != nullptr) {
    local_model.Register<LratProofHandler>(lrat_proof_handler);
  }
  local_model.GetOrCreate<TimeLimit>()->MergeWithGlobalTimeLimit(time_limit_);
  // Count the deterministic time spent on the local model, on all exit paths.
  ScopedDeterministicTimeAccounting dtime_accounting(
      time_limit_, local_model.GetOrCreate<TimeLimit>());
  auto* sat_solver = local_model.GetOrCreate<SatSolver>();
  const int num_variables = context_->NumVariables();
  sat_solver->SetNumVariables(num_variables);

  std::vector<int> new_to_old_index;
  new_to_old_index.reserve(num_variables);
  for (int i = 0; i < num_variables; ++i) {
    new_to_old_index.push_back(i);
  }

  // 1) Load the problem in the SAT solver.
  auto ref_to_literal = [](int ref) {
    return Literal(BooleanVariable(PositiveRef(ref)), RefIsPositive(ref));
  };
  std::vector<Literal> clause;
  for (int i = 0; i < context_->NumConstraints(); ++i) {
    const ConstraintProto& ct = context_->Constraint(i);
    CHECK_EQ(ct.constraint_case(), ConstraintProto::kBoolOr);
    clause.clear();
    for (const int ref : ct.enforcement_literal()) {
      clause.push_back(ref_to_literal(ref).Negated());
    }
    for (const int ref : ct.bool_or().literals()) {
      clause.push_back(ref_to_literal(ref));
    }
    sat_solver->AddProblemClause(clause, /*one_based_cnf_index=*/i + 1);
    context_->ClearConstraint(i);
  }
  if (sat_solver->ModelIsUnsat()) return unsat();
  context_->MaybeCompactEmptyConstraints(/*num_to_add=*/0);

  // Some problems are formulated in such a way that our SAT heuristics
  // simply works without conflict. Get them out of the way first because it
  // is possible that the presolve lose this "lucky" ordering. This is in
  // particular the case on the SAT14.crafted.complete-xxx-... problems.
  if (!LookForTrivialSatSolution(/*deterministic_time_limit=*/5.0, &local_model,
                                 logger_)) {
    return unsat();
  }
  if (sat_solver->LiteralTrail().Index() == num_variables) {
    // Problem solved! We should be able to assign the solution.
    CHECK_EQ(
        FixFromAssignment(sat_solver->Assignment(), new_to_old_index, context_),
        kOk);
    return kOk;
  }

  // 2) Do a few rounds of inprocessing.
  SatPresolveOptions options;
  options.log_info = true;  // log_info;
  options.extract_binary_clauses_in_probing = false;
  options.use_transitive_reduction = false;
  options.deterministic_time_limit =
      context_->params().presolve_probing_deterministic_time_limit();
  options.use_equivalence_sat_sweeping =
      context_->params().inprocessing_use_sat_sweeping();

  auto* inprocessing = local_model.GetOrCreate<Inprocessing>();
  inprocessing->ProvideLogger(logger_);
  // TODO(user): re-index the variables to remove the unused ones between
  // each iteration?
  for (int i = 0; i < context_->params().max_presolve_iterations(); ++i) {
    if (time_limit_->LimitReached()) break;
    context_->UpdateRuleStats("presolve: iteration");
    if (!inprocessing->PresolveLoop(options)) return unsat();
    dtime_accounting.AccountNow();
  }

  // 3) Extract the new clauses.
  SatPostsolver sat_postsolver(num_variables);
  for (const auto& c : local_model.GetOrCreate<PostsolveClauses>()->clauses) {
    sat_postsolver.Add(c[0], c);
  }
  for (int i = 0; i < sat_solver->LiteralTrail().Index(); ++i) {
    sat_postsolver.FixVariable(sat_solver->LiteralTrail()[i]);
  }
  if (FixFromAssignment(sat_postsolver.assignment(), new_to_old_index, context_)
          .unsat()) {
    return kUnsat;
  }
  // TODO(user): can we improve ExtractClausesToContext() to avoid the
  // intermediate container?
  BasicClauseContainer clauses_container;
  if (!sat_solver->ExtractClauses(&clauses_container)) return unsat();
  ExtractClausesToContext({}, new_to_old_index, clauses_container, context_);
  return ExtractClausesToMappingModelProto(new_to_old_index, sat_postsolver,
                                           context_, time_limit_);
}

FeasibilityStatus CpModelPresolver::ShiftObjectiveWithExactlyOnes() {
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  // The objective is already loaded in the context, but we re-canonicalize
  // it with the latest information.
  if (context_->CanonicalizeObjective().unsat()) {
    return kUnsat;
  }

  std::vector<int> exos;
  const int num_constraints = context_->NumConstraints();
  DeterministicTimer2<{.scale1 = 1.9e-08, .scale2 = 2.1e-08, .offset = 1.1e-07}>
      timer(time_limit_, num_constraints, 0);
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      exos.push_back(c);
    }
  }

  // This is not the same from what we do in ExpandObjective() because we do not
  // make the minimum cost zero but the second minimum. Note that when we do
  // that, we still do not degrade the trivial objective bound as we would if we
  // went any further.
  //
  // One reason why this might be beneficial is that it lower the maximum cost
  // magnitude, making more Booleans with the same cost and thus simplifying
  // the core optimizer job. I am not 100% sure.
  //
  // TODO(user): We need to loop a few time to reach a fixed point. Understand
  // exactly if there is a fixed-point and how to reach it in a nicer way.
  int num_shifts = 0;
  for (int i = 0; i < 3; ++i) {
    for (const int c : exos) {
      const ConstraintProto& ct = context_->Constraint(c);
      const int num_terms = ct.exactly_one().literals().size();
      if (num_terms <= 1) continue;
      timer.Advance(0, num_terms);
      int64_t min_obj = kint64max;
      int64_t second_min = kint64max;
      for (int i = 0; i < num_terms; ++i) {
        const int literal = ct.exactly_one().literals(i);
        const int64_t var_obj = context_->ObjectiveCoeff(PositiveRef(literal));
        const int64_t obj = RefIsPositive(literal) ? var_obj : -var_obj;
        if (obj < min_obj) {
          second_min = min_obj;
          min_obj = obj;
        } else if (obj < second_min) {
          second_min = obj;
        }
      }
      if (second_min == 0) continue;
      if (!context_->ShiftCostInExactlyOne(ct.exactly_one().literals(),
                                           second_min)) {
        continue;
      }
      ++num_shifts;
    }
  }
  if (num_shifts > 0) {
    context_->UpdateRuleStats("objective: shifted cost with exactly ones",
                              num_shifts);
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::PropagateObjective() {
  if (!context_->WorkingModel().has_objective()) return kOk;
  context_->WriteObjectiveToProto();

  int64_t min_activity = 0;
  int64_t max_variation = 0;
  const CpObjectiveProto& objective = context_->WorkingModel().objective();
  const int num_terms = objective.vars().size();
  for (int i = 0; i < num_terms; ++i) {
    const int var = objective.vars(i);
    const int64_t coeff = objective.coeffs(i);
    CHECK_NE(coeff, 0);

    const int64_t domain_min = context_->MinOf(var);
    const int64_t domain_max = context_->MaxOf(var);
    if (coeff > 0) {
      min_activity += coeff * domain_min;
    } else {
      min_activity += coeff * domain_max;
    }
    const int64_t variation = std::abs(coeff) * (domain_max - domain_min);
    max_variation = std::max(max_variation, variation);
  }

  // Infeasible ?
  const int64_t slack =
      CapSub(ReadDomainFromProto(objective).Max(), min_activity);
  if (slack < 0) {
    return context_->NotifyUnsat("infeasible while propagating objective");
  }

  // No propagation ?
  if (max_variation <= slack) return kOk;

  int num_propagations = 0;
  for (int i = 0; i < num_terms; ++i) {
    const int var = objective.vars(i);
    const int64_t coeff = objective.coeffs(i);
    const int64_t domain_min = context_->MinOf(var);
    const int64_t domain_max = context_->MaxOf(var);

    const int64_t new_diff = slack / std::abs(coeff);
    if (new_diff >= domain_max - domain_min) continue;

    ++num_propagations;
    if (coeff > 0) {
      if (context_
              ->IntersectDomainWith(var,
                                    Domain(domain_min, domain_min + new_diff))
              .unsat()) {
        return kUnsat;
      }
    } else {
      if (context_
              ->IntersectDomainWith(var,
                                    Domain(domain_max - new_diff, domain_max))
              .unsat()) {
        return kUnsat;
      }
    }
  }
  CHECK_GT(num_propagations, 0);

  context_->UpdateRuleStats("objective: restricted var domains by propagation",
                            num_propagations);
  return kOk;
}

namespace {

bool IsLinearEqualityConstraint(const ConstraintProto& ct) {
  return ct.constraint_case() == ConstraintProto::kLinear &&
         ct.linear().domain().size() == 2 &&
         ct.linear().domain(0) == ct.linear().domain(1) &&
         ct.enforcement_literal().empty();
}

}  // namespace

// Expand the objective expression in some easy cases.
//
// The ideas is to look at all the "tight" equality constraints. These should
// give a topological order on the variable in which we can perform
// substitution.
//
// Basically, we will only use constraints of the form X' = sum ci * Xi' with ci
// > 0 and the variable X' being shifted version >= 0. Note that if there is a
// cycle with these constraints, all variables involved must be equal to each
// other and likely zero. Otherwise, we can express everything in terms of the
// leaves.
//
// This assumes we are more or less at the propagation fix point, even if we
// try to address cases where we are not.
FeasibilityStatus CpModelPresolver::ExpandObjective() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // The objective is already loaded in the context, but we re-canonicalize
  // it with the latest information. CanonicalizeObjective() can itself fix a
  // variable or add a constraint when the objective domain is fixed, so loop
  // until both constraints and objective are canonical.
  while (true) {
    if (context_->CanonicalizeObjective().unsat()) return kUnsat;
    if (!context_->NeedsCanonicalization()) break;
    if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  }

  const int num_variables = context_->NumVariables();
  const int num_constraints = context_->NumConstraints();

  // We consider two types of shifted variables (X - LB(X)) and (UB(X) - X).
  const auto get_index = [](int var, bool to_lb) {
    return 2 * var + (to_lb ? 0 : 1);
  };
  const auto get_lit_index = [](int lit) {
    return RefIsPositive(lit) ? 2 * lit : 2 * PositiveRef(lit) + 1;
  };
  const int num_nodes = 2 * num_variables;
  std::vector<std::vector<int>> index_graph(num_nodes);

  // TODO(user): instead compute how much each constraint can be further
  // expanded?
  std::vector<int> index_to_best_c(num_nodes, -1);
  std::vector<int> index_to_best_size(num_nodes, 0);

  // Let's see first if there are "tight" constraints and for which variables.
  // We stop processing constraint if we have too many entries.
  int num_entries = 0;
  int num_propagations = 0;
  int num_tight_variables = 0;
  int num_tight_constraints = 0;
  const int kNumEntriesThreshold = 1e8;
  {
    DeterministicTimer2<{
        .scale1 = 1.8e-08, .scale2 = 4.1e-08, .offset = 1.2e-06}>
        timer(time_limit_, num_constraints, 0);
    for (int c = 0; c < num_constraints; ++c) {
      if (num_entries > kNumEntriesThreshold) break;

      const ConstraintProto& ct = context_->Constraint(c);
      if (!ct.enforcement_literal().empty()) continue;

      // Deal with exactly one.
      // An exactly one is always tight on the upper bound of one term.
      // The canonicalization loop above guarantees there are no fixed
      // variables in canonical exactly_one constraints.
      if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        const int num_terms = ct.exactly_one().literals().size();
        timer.Advance(0, num_terms);
        ++num_tight_constraints;
        num_tight_variables += num_terms;
        for (int i = 0; i < num_terms; ++i) {
          if (num_entries > kNumEntriesThreshold) break;
          const int neg_index = get_lit_index(ct.exactly_one().literals(i)) ^ 1;

          const int old_c = index_to_best_c[neg_index];
          if (old_c == -1 || num_terms > index_to_best_size[neg_index]) {
            index_to_best_c[neg_index] = c;
            index_to_best_size[neg_index] = num_terms;
          }

          DeterministicTimer<{.scale = 7.6e-09, .offset = 2.0e-07}>
              entries_timer(time_limit_, num_terms);
          for (int j = 0; j < num_terms; ++j) {
            if (j == i) continue;
            const int other_index = get_lit_index(ct.exactly_one().literals(j));
            ++num_entries;
            index_graph[neg_index].push_back(other_index);
          }
        }
        continue;
      }

      // Skip everything that is not a linear equality constraint.
      if (!IsLinearEqualityConstraint(ct)) continue;

      // Let see for which variable is it "tight". We need a coeff of 1, and
      // that the implied bounds match exactly.
      const auto [min_activity, max_activity] =
          context_->ComputeMinMaxActivity(ct.linear());

      bool is_tight = false;
      const int64_t rhs = ct.linear().domain(0);
      const int num_terms = ct.linear().vars_size();
      timer.Advance(0, num_terms);
      for (int i = 0; i < num_terms; ++i) {
        const int var = ct.linear().vars(i);
        const int64_t coeff = ct.linear().coeffs(i);
        if (std::abs(coeff) != 1) continue;
        if (num_entries > kNumEntriesThreshold) break;

        const int index = get_index(var, coeff > 0);

        const int64_t var_range = context_->MaxOf(var) - context_->MinOf(var);
        const int64_t implied_shifted_ub = rhs - min_activity;
        if (implied_shifted_ub <= var_range) {
          if (implied_shifted_ub < var_range) ++num_propagations;
          is_tight = true;
          ++num_tight_variables;

          const int neg_index = index ^ 1;
          const int old_c = index_to_best_c[neg_index];
          if (old_c == -1 || num_terms > index_to_best_size[neg_index]) {
            index_to_best_c[neg_index] = c;
            index_to_best_size[neg_index] = num_terms;
          }

          for (int j = 0; j < num_terms; ++j) {
            if (j == i) continue;
            const int other_index =
                get_index(ct.linear().vars(j), ct.linear().coeffs(j) > 0);
            ++num_entries;
            index_graph[neg_index].push_back(other_index);
          }
        }
        const int64_t implied_shifted_lb = max_activity - rhs;
        if (implied_shifted_lb <= var_range) {
          if (implied_shifted_lb < var_range) ++num_propagations;
          is_tight = true;
          ++num_tight_variables;

          const int old_c = index_to_best_c[index];
          if (old_c == -1 || num_terms > index_to_best_size[index]) {
            index_to_best_c[index] = c;
            index_to_best_size[index] = num_terms;
          }

          for (int j = 0; j < num_terms; ++j) {
            if (j == i) continue;
            const int other_index =
                get_index(ct.linear().vars(j), ct.linear().coeffs(j) < 0);
            ++num_entries;
            index_graph[index].push_back(other_index);
          }
        }
      }
      if (is_tight) ++num_tight_constraints;
    }
  }

  // NOTE(user): We assume the fixed point was already reached by the linear
  // presolve, so we don't add extra code here for that. But we still abort if
  // some are left to cover corner cases where linear are still not propagated.
  if (num_propagations > 0) {
    context_->UpdateRuleStats("TODO objective: propagation possible!");
    return kOk;
  }

  // In most cases, we should have no cycle and thus a topo order.
  //
  // In case there is a cycle, then all members of a strongly connected
  // component must be equivalent, this is because from X to Y, if we follow the
  // chain we will have X = non_negative_sum + Y and Y = non_negative_sum + X.
  //
  // Moreover, many shifted variables will need to be zero once we start to have
  // equivalence.
  //
  // TODO(user): Make the fixing to zero? or at least when this happens redo
  // a presolve pass?
  //
  // TODO(user): Densify index to only look at variables that can be substituted
  // further.
  const auto topo_order = util::graph::FastTopologicalSort(index_graph);
  if (!topo_order.ok()) {
    // Tricky: We need to cache all domains to derive the proper relations.
    // This is because StoreAffineRelation() might propagate them.
    std::vector<int64_t> var_min(num_variables);
    std::vector<int64_t> var_max(num_variables);
    for (int var = 0; var < num_variables; ++var) {
      var_min[var] = context_->MinOf(var);
      var_max[var] = context_->MaxOf(var);
    }

    std::vector<std::vector<int>> components;
    FindStronglyConnectedComponents(static_cast<int>(index_graph.size()),
                                    index_graph, &components);
    for (const std::vector<int>& compo : components) {
      if (compo.size() == 1) continue;

      const int rep_var = compo[0] / 2;
      const bool rep_to_lp = (compo[0] % 2) == 0;
      int num_added = 0;
      for (int i = 1; i < compo.size(); ++i) {
        const int var = compo[i] / 2;
        const bool to_lb = (compo[i] % 2) == 0;

        // (rep - rep_lb) | (rep_ub - rep) == (var - var_lb) | (var_ub - var)
        // +/- rep = +/- var + offset.
        const int64_t rep_coeff = rep_to_lp ? 1 : -1;
        const int64_t var_coeff = to_lb ? 1 : -1;
        if (!context_->CanStoreAffineRelationWithoutOverflow(
                rep_var, var, rep_coeff * var_coeff)) {
          continue;
        }
        const int64_t offset =
            (to_lb ? -var_min[var] : var_max[var]) -
            (rep_to_lp ? -var_min[rep_var] : var_max[rep_var]);
        if (context_
                ->StoreAffineRelation(rep_var, var, rep_coeff * var_coeff,
                                      rep_coeff * offset)
                .unsat()) {
          return kUnsat;
        }
        ++num_added;
      }
      if (num_added > 0) {
        context_->UpdateRuleStats("objective: detected equivalence", num_added);
      }
    }
    return kOk;
  }

  // If the removed variable is now unique, we could remove it if it is implied
  // free. But this should already be done by RemoveSingletonInLinear(), so we
  // don't redo it here.
  int num_expands = 0;
  int num_issues = 0;
  for (const int index : *topo_order) {
    if (index_graph[index].empty()) continue;

    const int var = index / 2;
    const int64_t obj_coeff = context_->ObjectiveCoeff(var);
    if (obj_coeff == 0) continue;

    const bool to_lb = (index % 2) == 0;
    if ((obj_coeff > 0) == to_lb) {
      const ConstraintProto& ct = context_->Constraint(index_to_best_c[index]);
      if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        int64_t shift = 0;
        for (const int lit : ct.exactly_one().literals()) {
          if (PositiveRef(lit) == var) {
            shift = RefIsPositive(lit) ? obj_coeff : -obj_coeff;
            break;
          }
        }
        if (shift == 0) {
          ++num_issues;
          continue;
        }
        if (!context_->ShiftCostInExactlyOne(ct.exactly_one().literals(),
                                             shift)) {
          ++num_issues;
          continue;
        }
        CHECK_EQ(context_->ObjectiveCoeff(var), 0);
        ++num_expands;
        continue;
      }

      int64_t objective_coeff_in_expanded_constraint = 0;
      const int num_terms = ct.linear().vars().size();
      for (int i = 0; i < num_terms; ++i) {
        if (ct.linear().vars(i) == var) {
          objective_coeff_in_expanded_constraint = ct.linear().coeffs(i);
          break;
        }
      }
      if (objective_coeff_in_expanded_constraint == 0) {
        ++num_issues;
        continue;
      }

      const ChangeStatus status = context_->SubstituteVariableInObjective(
          var, objective_coeff_in_expanded_constraint, ct);
      if (status.unsat()) return kUnsat;
      if (!status.modified()) {
        ++num_issues;
        continue;
      }

      ++num_expands;
    }
  }

  if (num_expands > 0) {
    context_->UpdateRuleStats("objective: expanded via tight equality",
                              num_expands);
  }

  logger.AddCounter("propagations", num_propagations);
  logger.AddCounter("entries", num_entries);
  logger.AddCounter("tight_variables", num_tight_variables);
  logger.AddCounter("tight_constraints", num_tight_constraints);
  logger.AddCounter("expands", num_expands);
  logger.AddCounter("issues", num_issues);
  return kOk;
}

FeasibilityStatus CpModelPresolver::ExpandLinMaxInObjective() {
  if (time_limit_->LimitReached()) return kOk;
  if (!context_->WorkingModel().has_objective()) return kOk;
  if (context_->params().keep_all_feasible_solutions_in_presolve()) {
    return kOk;
  }
  if (context_->ObjectiveDomainIsConstraining()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  if (context_->CanonicalizeObjective().unsat()) return kUnsat;

  const int num_constraints = context_->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinMax) continue;
    if (HasEnforcementLiteral(ct)) continue;
    const LinearExpressionProto& target = ct.lin_max().target();
    if (!ExpressionContainsSingleRef(target)) continue;

    const int target_var = target.vars(0);
    if (!context_->VariableWithCostIsUniqueAndRemovable(target_var) ||
        (target.coeffs(0) > 0) != (context_->ObjectiveCoeff(target_var) > 0)) {
      continue;
    }

    if (!LinMaxAffineTargetCanBeEliminated(ct, *context_)) continue;

    context_->UpdateRuleStats("lin_max: rewrite with precedences");
    const int first_new_c = context_->NumConstraints();
    for (const LinearExpressionProto& expr : ct.lin_max().exprs()) {
      const int new_c = context_->AddConstraint([&](ConstraintProto* new_ct) {
        LinearConstraintProto* prec = new_ct->mutable_linear();
        prec->add_domain(0);
        prec->add_domain(kint64max);
        AddLinearExpressionToLinearConstraint(target, 1, prec);
        AddLinearExpressionToLinearConstraint(expr, -1, prec);
      });
      if (context_->CanonicalizeConstraint(new_c).unsat()) return kUnsat;
    }
    expanded_objective_lin_max_.push_back(ct.lin_max());
    context_->NewMappingConstraint(ct, __FILE__, __LINE__);
    context_->ClearConstraint(c);

    const int end_new_c = context_->NumConstraints();
    for (int new_c = first_new_c; new_c < end_new_c; ++new_c) {
      if (constraint_presolver_->PresolveOneConstraint(new_c).unsat()) {
        return kUnsat;
      }
    }
  }
  return kOk;
}

ModificationStatus CpModelPresolver::MergeCliqueConstraintsHelper(
    std::vector<std::vector<Literal>>& cliques, std::string_view entry_name,
    ScopedTimeLogger& logger) {
  if (cliques.empty()) return kUnchanged;  // Nothing has changed.
  const int old_num_clique_constraints = cliques.size();
  int old_num_entries = 0;
  int num_variables = 0;
  for (const std::vector<Literal>& clique : cliques) {
    old_num_entries += clique.size();
    for (const Literal l : clique) {
      num_variables = std::max(num_variables, l.Variable().value() + 1);
    }
  }

  // We reuse the max-clique code from sat.
  Model local_model;
  local_model.GetOrCreate<Trail>()->Resize(num_variables);
  local_model.GetOrCreate<TimeLimit>()->MergeWithGlobalTimeLimit(time_limit_);
  // Count the deterministic time spent on the local model.
  ScopedDeterministicTimeAccounting dtime_accounting(
      time_limit_, local_model.GetOrCreate<TimeLimit>());
  auto* graph = local_model.GetOrCreate<BinaryImplicationGraph>();
  graph->Resize(num_variables);
  for (const std::vector<Literal>& clique : cliques) {
    // All variables at false is always a valid solution of the local model,
    // so this should never return UNSAT.
    CHECK(graph->AddAtMostOne(clique));
  }

  // We shouldn't be UNSAT here.
  CHECK(graph->DetectEquivalences());
  CHECK(graph->TransformIntoMaxCliques(
      &cliques,
      SafeDoubleToInt64(context_->params().merge_no_overlap_work_limit())));
  time_limit_->ResetHistory();

  // Update the number of constraints and entries after the max-clique.
  int new_num_clique_constraints = 0;
  int new_num_entries = 0;
  for (const std::vector<Literal>& clique : cliques) {
    if (clique.empty()) continue;
    new_num_clique_constraints++;
    new_num_entries += clique.size();
  }

  if (old_num_clique_constraints != new_num_clique_constraints ||
      old_num_entries != new_num_entries) {
    logger.AddMessage(absl::StrCat(
        "Merged ", Plural(old_num_clique_constraints, "constraint"), " with ",
        Plural(old_num_entries, entry_name), " into ",
        Plural(new_num_clique_constraints, "constraint"), " with ",
        Plural(new_num_entries, entry_name)));
    return kModified;
  }

  return kUnchanged;  // Nothing has changed.
}

FeasibilityStatus CpModelPresolver::MergeNoOverlapConstraints() {
  ScopedTimeLogger logger("MergeNoOverlap", logger_, time_limit_);
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  const absl::Span<const int> no_overlap_cts =
      context_->ConstraintsOfType(ConstraintProto::kNoOverlap);
  if (no_overlap_cts.empty()) return kOk;

  // Extract the no-overlap constraints with no enforcement literals.
  // TODO(user): generalize this to merge constraints with the same
  // enforcement literals?
  std::vector<int> disjunctive_index;
  std::vector<std::vector<Literal>> cliques;
  for (const int c : no_overlap_cts) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;
    std::vector<Literal> clique;
    for (const int i : ct.no_overlap().intervals()) {
      clique.push_back(Literal(BooleanVariable(i), true));
    }
    cliques.push_back(clique);
    disjunctive_index.push_back(c);
  }

  if (!MergeCliqueConstraintsHelper(cliques, "interval", logger).modified()) {
    return kOk;  // Nothing to do.
  }

  // Remove previous no_overlap constraints and add the new recomputed ones.
  for (int i = 0; i < cliques.size(); ++i) {
    context_->ClearConstraint(disjunctive_index[i]);
  }
  for (int i = 0; i < cliques.size(); ++i) {
    if (cliques[i].empty()) continue;
    context_->AddConstraint([&](ConstraintProto* new_ct) {
      for (const Literal l : cliques[i]) {
        CHECK(l.IsPositive());
        new_ct->mutable_no_overlap()->add_intervals(l.Variable().value());
      }
    });
  }
  context_->UpdateRuleStats("no_overlap: merged constraints");
  return kOk;
}

FeasibilityStatus CpModelPresolver::MergeNoOverlap2DConstraints() {
  ScopedTimeLogger logger("MergeNoOverlap2D", logger_, time_limit_);
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  const absl::Span<const int> no_overlap2d_cts =
      context_->ConstraintsOfType(ConstraintProto::kNoOverlap2D);
  if (no_overlap2d_cts.empty()) return kOk;

  // Extract the no-overlap constraints with no enforcement literals.
  // TODO(user): generalize this to merge constraints with the same
  // enforcement literals?
  std::vector<int> no_overlap2d_index;
  std::vector<std::vector<Literal>> cliques;
  absl::flat_hash_map<std::pair<int, int>, int> rectangle_to_index;
  std::vector<std::pair<int, int>> index_to_rectangle;
  for (const int c : no_overlap2d_cts) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;
    std::vector<Literal> clique;
    for (int i = 0; i < ct.no_overlap_2d().x_intervals_size(); ++i) {
      const std::pair<int, int> rect = {ct.no_overlap_2d().x_intervals(i),
                                        ct.no_overlap_2d().y_intervals(i)};
      const auto [it, inserted] =
          rectangle_to_index.insert({rect, rectangle_to_index.size()});
      if (inserted) index_to_rectangle.push_back(rect);
      clique.push_back(Literal(BooleanVariable(it->second), true));
    }
    cliques.push_back(clique);
    no_overlap2d_index.push_back(c);
  }

  if (!MergeCliqueConstraintsHelper(cliques, "rectangle", logger).modified()) {
    return kOk;  // Nothing to do.
  }

  // Remove previous no_overlap constraints and add the new recomputed ones.
  for (int i = 0; i < cliques.size(); ++i) {
    context_->ClearConstraint(no_overlap2d_index[i]);
  }
  for (int i = 0; i < cliques.size(); ++i) {
    if (cliques[i].empty()) continue;
    context_->AddConstraint([&](ConstraintProto* new_ct) {
      for (const Literal l : cliques[i]) {
        CHECK(l.IsPositive());
        const std::pair<int, int> rect =
            index_to_rectangle[l.Variable().value()];
        new_ct->mutable_no_overlap_2d()->add_x_intervals(rect.first);
        new_ct->mutable_no_overlap_2d()->add_y_intervals(rect.second);
      }
    });
  }
  context_->UpdateRuleStats("no_overlap_2d: merged constraints");
  return kOk;
}

FeasibilityStatus CpModelPresolver::DetectEncodedComplexDomains() {
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  std::vector<VariableEncodingLocalModel> local_models =
      CreateVariableEncodingLocalModels(context_);
  for (VariableEncodingLocalModel& local_model : local_models) {
    if (time_limit_->LimitReached()) return kOk;
    if (DetectAllEncodedComplexDomain(context_, local_model).unsat()) {
      return kUnsat;
    }
  }
  return kOk;
}

// TODO(user): Should we take into account the exactly_one constraints? note
// that such constraint cannot be extended. If if a literal implies two literals
// at one inside an exactly one constraint then it must be false. Similarly if
// it implies all literals at zero inside the exactly one.
FeasibilityStatus CpModelPresolver::TransformIntoMaxCliques() {
  if (context_->params().merge_at_most_one_work_limit() <= 0.0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  auto convert = [](int ref) {
    if (RefIsPositive(ref)) return Literal(BooleanVariable(ref), true);
    return Literal(BooleanVariable(NegatedRef(ref)), false);
  };
  const int num_constraints = context_->NumConstraints();

  // Extract the bool_and and at_most_one constraints.
  // TODO(user): use probing info?
  std::vector<std::vector<Literal>> cliques;

  {
    DeterministicTimer2<{.scale1 = 2.7e-08, .scale2 = 3.6e-08}> timer(
        time_limit_, num_constraints, 0);
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = context_->Constraint(c);
      if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
        timer.Advance(0, ct.at_most_one().literals().size());
        std::vector<Literal> clique;
        for (const int ref : ct.at_most_one().literals()) {
          clique.push_back(convert(ref));
        }
        cliques.push_back(clique);
        context_->ClearConstraint(c);
      } else if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
        if (ct.enforcement_literal().size() != 1) continue;
        timer.Advance(0, ct.bool_and().literals().size());
        const Literal enforcement = convert(ct.enforcement_literal(0));
        for (const int ref : ct.bool_and().literals()) {
          if (ref == ct.enforcement_literal(0)) continue;
          cliques.push_back({enforcement, convert(ref).Negated()});
        }
        context_->ClearConstraint(c);
      }
    }
  }

  int64_t num_literals_before = 0;
  const int num_old_cliques = cliques.size();

  // We reuse the max-clique code from sat.
  Model local_model;
  const int num_variables = context_->NumVariables();
  local_model.GetOrCreate<Trail>()->Resize(num_variables);
  local_model.GetOrCreate<TimeLimit>()->MergeWithGlobalTimeLimit(time_limit_);
  // Count the deterministic time spent on the local model, on all exit paths.
  ScopedDeterministicTimeAccounting dtime_accounting(
      time_limit_, local_model.GetOrCreate<TimeLimit>());
  auto* graph = local_model.GetOrCreate<BinaryImplicationGraph>();
  graph->Resize(num_variables);
  {
    DeterministicTimer2<{.scale1 = 5.1e-08, .scale2 = 5.3e-09}> timer(
        time_limit_);
    for (const std::vector<Literal>& clique : cliques) {
      num_literals_before += clique.size();
      if (!graph->AddAtMostOne(clique)) {
        return context_->NotifyUnsat();
      }
    }
    timer.Advance(cliques.size(), num_literals_before);
  }
  if (!graph->DetectEquivalences()) {
    return context_->NotifyUnsat();
  }
  graph->MergeAtMostOnes(
      absl::MakeSpan(cliques),
      SafeDoubleToInt64(context_->params().merge_at_most_one_work_limit()));

  // Add the Boolean variable equivalence detected by DetectEquivalences().
  // Those are needed because TransformIntoMaxCliques() will replace all
  // variable by its representative.
  {
    DeterministicTimer<{.scale = 4.0e-09}> timer(time_limit_, num_variables);
    for (int var = 0; var < num_variables; ++var) {
      const Literal l = Literal(BooleanVariable(var), true);
      if (graph->RepresentativeOf(l) != l) {
        const Literal r = graph->RepresentativeOf(l);
        if (context_
                ->StoreBooleanEqualityRelation(
                    var, r.IsPositive() ? r.Variable().value()
                                        : NegatedRef(r.Variable().value()))
                .unsat()) {
          return kUnsat;
        }
      }
    }
  }

  const int64_t num_cliques_to_add = absl::c_count_if(
      cliques,
      [](const std::vector<Literal>& clique) { return !clique.empty(); });
  context_->MaybeCompactEmptyConstraints(num_cliques_to_add);

  int num_new_cliques = 0;
  int64_t num_literals_after = 0;
  {
    DeterministicTimer<{.scale = 7.3e-08}> timer(time_limit_);
    for (const std::vector<Literal>& clique : cliques) {
      if (clique.empty()) continue;
      num_new_cliques++;
      num_literals_after += clique.size();
      const int new_c = context_->AddConstraint([&](ConstraintProto* new_ct) {
        for (const Literal literal : clique) {
          if (literal.IsPositive()) {
            new_ct->mutable_at_most_one()->add_literals(
                literal.Variable().value());
          } else {
            new_ct->mutable_at_most_one()->add_literals(
                NegatedRef(literal.Variable().value()));
          }
        }
      });

      // Make sure we do not have duplicate variable reference.
      //
      // Tricky: note that it is important to not use dual reduction here as not
      // all constraints are in the proto during the loop.
      if (context_->CanonicalizeConstraint(new_c).unsat()) return kUnsat;
    }
    timer.Advance(num_literals_after);
  }
  if (num_new_cliques != num_old_cliques) {
    context_->UpdateRuleStats("at_most_one: transformed into max clique");
  }

  if (num_old_cliques != num_new_cliques ||
      num_literals_before != num_literals_after) {
    SOLVER_LOG(logger_, "[MaxClique] Merged ", num_old_cliques, " with ",
               num_literals_before, " literals) into ", num_new_cliques, "(",
               num_literals_after, " literals) at_most_ones.");
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::SplitNoOverlapAndCumulativeConstraints() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);
  std::vector<int> all_no_overlap_intervals;
  std::vector<int> all_no_overlap_or_cumulative_constraints;
  {
    const absl::Span<const int> no_overlap_cts =
        context_->ConstraintsOfType(ConstraintProto::kNoOverlap);
    const absl::Span<const int> cumulative_cts =
        context_->ConstraintsOfType(ConstraintProto::kCumulative);
    if (no_overlap_cts.empty() && cumulative_cts.empty()) return kOk;

    DeterministicTimer<{.scale = 1.5e-08, .offset = 3.7e-08}> timer(
        time_limit_, no_overlap_cts.size() + cumulative_cts.size());
    for (const int c : no_overlap_cts) {
      all_no_overlap_or_cumulative_constraints.push_back(c);
      for (const int interval :
           context_->Constraint(c).no_overlap().intervals()) {
        all_no_overlap_intervals.push_back(interval);
      }
    }
    for (const int c : cumulative_cts) {
      all_no_overlap_or_cumulative_constraints.push_back(c);
      for (const int interval :
           context_->Constraint(c).cumulative().intervals()) {
        all_no_overlap_intervals.push_back(interval);
      }
    }
  }

  if (all_no_overlap_intervals.empty()) return kOk;

  int num_split_constraints = 0;
  gtl::STLSortAndRemoveDuplicates(&all_no_overlap_intervals);
  const std::vector<std::pair<int, int>> precedences =
      DetectIntervalPrecedences(context_->WorkingModel(),
                                constraint_presolver_->known_model_linear2(),
                                all_no_overlap_intervals);
  std::vector<IndexedInterval> intervals;
  for (const int c : all_no_overlap_or_cumulative_constraints) {
    if (time_limit_->LimitReached()) return kOk;
    intervals.clear();
    const ConstraintProto& ct = context_->Constraint(c);
    const bool is_no_overlap =
        (ct.constraint_case() == ConstraintProto::kNoOverlap);

    const google::protobuf::RepeatedField<int32_t>& interval_indices =
        is_no_overlap ? ct.no_overlap().intervals()
                      : ct.cumulative().intervals();
    intervals.reserve(interval_indices.size());
    bool has_complex_enforced_interval = false;
    for (const int interval : interval_indices) {
      const ConstraintProto& interval_ct = context_->Constraint(interval);
      if (!interval_ct.enforcement_literal().empty()) {
        const LinearExpressionProto& start = interval_ct.interval().start();
        const LinearExpressionProto& end = interval_ct.interval().end();
        if (start.vars().size() != 1 || end.vars().size() != 1 ||
            start.coeffs(0) != end.coeffs(0) || start.vars(0) != end.vars(0) ||
            start.offset() > end.offset()) {
          has_complex_enforced_interval = true;
        }
      }
      intervals.push_back(IndexedInterval{
          .index = interval,
          .start = context_->MinOf(interval_ct.interval().start()),
          .end = context_->MaxOf(interval_ct.interval().end()),
      });
    }

    // TODO(user): Handle the case of non-trivial intervals with enforcement.
    // The problem is that the code below implicitly assume that for an
    // interval, start <= end, which is not necessarily true if the interval is
    // not performed.
    if (has_complex_enforced_interval) continue;

    const auto components =
        IntervalsNonOverlappingComponents(intervals, precedences, time_limit_);

    if (components.size() == 1 && components[0].size() == intervals.size()) {
      continue;
    }

    const ConstraintProto orig_ct = ct;

    absl::flat_hash_map<int, int> interval_to_orig_index;
    if (!is_no_overlap) {
      interval_to_orig_index.reserve(interval_indices.size());
      for (int i = 0; i < interval_indices.size(); ++i) {
        auto [it, inserted] =
            interval_to_orig_index.insert({interval_indices[i], i});
        if (!inserted) {
          context_->UpdateRuleStats(
              "TODO: ignored duplicate interval in "
              "cumulative constraint");
          return kOk;
        }
      }
    }

    context_->UpdateRuleStats(
        absl::StrCat((is_no_overlap ? "no_overlap" : "cumulative"),
                     ": split using precedences"));
    ++num_split_constraints;

    context_->ClearConstraint(c);
    for (const auto& component : components) {
      if (is_no_overlap && component.size() <= 1) {
        continue;
      }
      context_->AddEnforcedConstraint(orig_ct, [&](ConstraintProto* new_ct) {
        if (is_no_overlap) {
          for (const int interval : component) {
            new_ct->mutable_no_overlap()->mutable_intervals()->Add(interval);
          }
        } else {
          *new_ct->mutable_cumulative()->mutable_capacity() =
              orig_ct.cumulative().capacity();

          for (const int interval : component) {
            new_ct->mutable_cumulative()->mutable_intervals()->Add(interval);

            const auto it = interval_to_orig_index.find(interval);
            DCHECK(it != interval_to_orig_index.end());
            *new_ct->mutable_cumulative()->add_demands() =
                orig_ct.cumulative().demands(it->second);
          }
        }
      });
    }
  }
  logger.AddCounter("num_split_constraints", num_split_constraints);
  return kOk;
}

FeasibilityStatus CpModelPresolver::TransformClausesToExactlyOne() {
  if (!context_->params().find_clauses_that_are_exactly_one()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  auto convert = [](int ref) {
    if (RefIsPositive(ref)) return Literal(BooleanVariable(ref), true);
    return Literal(BooleanVariable(NegatedRef(ref)), false);
  };
  const int num_constraints = context_->NumConstraints();

  // We reuse the BinaryImplicationGraph code to "propagate" 2-SAT.
  Model local_model;
  const int num_variables = context_->NumVariables();
  local_model.GetOrCreate<Trail>()->Resize(num_variables);
  local_model.GetOrCreate<TimeLimit>()->MergeWithGlobalTimeLimit(time_limit_);
  // Count the deterministic time spent on the local model, on all exit paths.
  ScopedDeterministicTimeAccounting dtime_accounting(
      time_limit_, local_model.GetOrCreate<TimeLimit>());
  auto* graph = local_model.GetOrCreate<BinaryImplicationGraph>();
  graph->Resize(num_variables);

  // Extract the bool_and and at_most_one constraints.
  // TODO(user): use probing info?
  int num_amos = 0;
  std::vector<Literal> tmp_clique;
  std::vector<int> clause_indices;
  std::vector<std::vector<Literal>> clauses;
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
      tmp_clique.clear();
      for (const int ref : ct.at_most_one().literals()) {
        tmp_clique.push_back(convert(ref));
      }
      ++num_amos;
      if (!graph->AddAtMostOne(tmp_clique)) {
        return context_->NotifyUnsat();
      }
    } else if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      if (ct.enforcement_literal().size() != 1) continue;
      const Literal enforcement = convert(ct.enforcement_literal(0));
      for (const int ref : ct.bool_and().literals()) {
        if (ref == ct.enforcement_literal(0)) continue;
        ++num_amos;
        if (!graph->AddAtMostOne({enforcement, convert(ref).Negated()})) {
          return context_->NotifyUnsat();
        }
      }
    } else if (ct.constraint_case() == ConstraintProto::kBoolOr) {
      if (!ct.enforcement_literal().empty()) continue;
      clause_indices.push_back(c);
      std::vector<Literal> clause;
      clause.reserve(ct.bool_or().literals().size());
      for (const int ref : ct.bool_or().literals()) {
        clause.push_back(convert(ref));
      }
      clauses.push_back(std::move(clause));
    }
  }

  if (!graph->DetectEquivalences()) {
    return context_->NotifyUnsat();
  }

  // Add the Boolean variable equivalence detected by DetectEquivalences().
  // Those are needed because TransformIntoMaxCliques() will replace all
  // variable by its representative.
  for (int var = 0; var < num_variables; ++var) {
    const Literal l = Literal(BooleanVariable(var), true);
    if (graph->RepresentativeOf(l) != l) {
      const Literal r = graph->RepresentativeOf(l);
      if (context_
              ->StoreBooleanEqualityRelation(
                  var, r.IsPositive() ? r.Variable().value()
                                      : NegatedRef(r.Variable().value()))
              .unsat()) {
        return kUnsat;
      }
    }
  }

  auto signature = [](absl::Span<const Literal> literals) {
    uint64_t result = 0;
    for (const Literal l : literals) {
      result |= (l.Index().value()) & 63;
    }
    return result;
  };
  auto implied_signature = [](absl::Span<const Literal> literals) {
    uint64_t result = literals[0].Index().value() & 63;
    for (const Literal l : literals.subspan(1)) {
      result |= (l.NegatedIndex().value()) & 63;
    }
    return result;
  };

  // Probe variables (using only amo graph) and filter clauses.
  //
  // TODO(user): be faster. with one "probing" we can look at all the clauses
  // containing that literal and filter them.
  int num_transformed = 0;
  int num_checked = 0;
  util_intops::StrongVector<LiteralIndex, int> count(2 * num_variables, 0);
  util_intops::StrongVector<LiteralIndex, int> signatures(2 * num_variables, 0);
  for (int i = 0; i < clauses.size(); ++i) {
    ++num_checked;
    bool is_exo = true;
    const int clause_size = clauses[i].size();

    // First heuristic scan.
    const uint64_t clause_signature = signature(clauses[i]);
    {
      DeterministicTimer<{.scale = 4.0e-10, .offset = 3.3e-08}> timer(
          time_limit_, clause_size);
      for (const Literal l : clauses[i]) {
        if (count[l] == 0) continue;
        if (count[l] < clause_size || (clause_signature & ~signatures[l])) {
          is_exo = false;
          break;
        }
      }
    }
    if (!is_exo) continue;

    {
      DeterministicTimer<{.scale = 3.2e-09, .offset = 3.0e-07}> timer(
          time_limit_);
      uint64_t graph_work = 0;
      for (const Literal l : clauses[i]) {
        graph->ResetWorkDone();
        absl::Span<const Literal> implied = graph->GetAllImpliedLiterals(l);
        CHECK_GT(implied.size(), 0);  // Always contain l.
        count[l] = implied.size();
        signatures[l] = implied_signature(implied);
        graph_work += graph->WorkDone();
        if (implied.size() < clause_size ||
            (clause_signature & ~signatures[l])) {
          is_exo = false;
          break;
        }
        {
          DeterministicTimer<{.scale = 5.5e-10, .offset = 2.0e-08}> loop_timer(
              time_limit_, clause_size);
          for (const Literal o : clauses[i]) {
            if (o == l) continue;
            if (!graph->LiteralIsImplied(o.Negated())) {
              is_exo = false;
              break;
            }
          }
        }
        if (!is_exo) break;
      }
      timer.Advance(graph_work);
    }
    if (is_exo) {
      ++num_transformed;
      context_->UpdateRuleStats("clauses: transformed into exactly one");
      context_->SetTypeAndBoolArgument(
          clause_indices[i], ConstraintProto::kExactlyOne,
          context_->Constraint(clause_indices[i]).bool_or().literals());
    }
    if (logger.WorkLimitIsReached()) break;
  }

  logger.AddCounter("num_amos", num_amos);
  logger.AddCounter("num_clauses", clauses.size());
  logger.AddCounter("num_transformed", num_transformed);
  logger.AddCounter("num_checked", num_checked);
  return kOk;
}

FeasibilityStatus CpModelPresolver::ProcessSetPPCSubset(
    int subset_c, int superset_c, absl::flat_hash_set<int>* tmp_set,
    bool* remove_subset, bool* remove_superset,
    bool* stop_processing_superset) {
  const ConstraintProto& subset_ct = context_->Constraint(subset_c);
  const ConstraintProto& superset_ct = context_->Constraint(superset_c);

  if ((subset_ct.constraint_case() == ConstraintProto::kBoolOr ||
       subset_ct.constraint_case() == ConstraintProto::kExactlyOne) &&
      (superset_ct.constraint_case() == ConstraintProto::kAtMostOne ||
       superset_ct.constraint_case() == ConstraintProto::kExactlyOne)) {
    context_->UpdateRuleStats("setppc: bool_or in at_most_one");

    tmp_set->clear();
    if (subset_ct.constraint_case() == ConstraintProto::kBoolOr) {
      tmp_set->insert(subset_ct.bool_or().literals().begin(),
                      subset_ct.bool_or().literals().end());
    } else {
      tmp_set->insert(subset_ct.exactly_one().literals().begin(),
                      subset_ct.exactly_one().literals().end());
    }

    // Fix extras in superset_c to 0, note that these will be removed from the
    // constraint later.
    for (const int literal :
         superset_ct.constraint_case() == ConstraintProto::kAtMostOne
             ? superset_ct.at_most_one().literals()
             : superset_ct.exactly_one().literals()) {
      if (tmp_set->contains(literal)) continue;
      if (context_->SetLiteralToFalse(literal).unsat()) return kUnsat;
      context_->UpdateRuleStats("setppc: fixed variables");
    }

    // Change superset_c to exactly_one if not already.
    if (superset_ct.constraint_case() != ConstraintProto::kExactlyOne) {
      context_->SetTypeAndBoolArgument(superset_c, ConstraintProto::kExactlyOne,
                                       superset_ct.at_most_one().literals());
    }

    *remove_subset = true;
    return kOk;
  }

  if ((subset_ct.constraint_case() == ConstraintProto::kBoolOr ||
       subset_ct.constraint_case() == ConstraintProto::kExactlyOne) &&
      superset_ct.constraint_case() == ConstraintProto::kBoolOr) {
    context_->UpdateRuleStats("setppc: removed dominated constraints");
    *remove_superset = true;
    return kOk;
  }

  if (subset_ct.constraint_case() == ConstraintProto::kAtMostOne &&
      (superset_ct.constraint_case() == ConstraintProto::kAtMostOne ||
       superset_ct.constraint_case() == ConstraintProto::kExactlyOne)) {
    context_->UpdateRuleStats("setppc: removed dominated constraints");
    *remove_subset = true;
    return kOk;
  }

  // NOTE(user): Only the exactly one should really be needed, the intersection
  // is taken care of by ProcessAtMostOneAndLinear() in a better way.
  if (subset_ct.constraint_case() == ConstraintProto::kExactlyOne &&
      superset_ct.constraint_case() == ConstraintProto::kLinear) {
    tmp_set->clear();
    // Earlier inclusions in ProcessSetPPC() may have fixed literals of
    // `subset_ct` without recanonicalizing `subset_ct` or `superset_ct`. Skip
    // stale subsets so every matched term in `superset_ct` still has domain
    // [0, 1] and was counted by LinearOverflowChecker (preventing repeated
    // `coeff -= best` shifts on fixed-to-0 terms from overflowing).
    for (const int lit : subset_ct.exactly_one().literals()) {
      if (context_->IsFixed(lit)) return kOk;
      tmp_set->insert(lit);
    }
    int64_t min_sum = kint64max;
    int64_t max_sum = kint64min;

    // Compute the min/max on the subset of the sum that correspond the exo.
    int num_matches = 0;
    temp_ct_.Clear();
    Domain reachable(0);
    std::vector<std::pair<int64_t, int>> coeff_counts;
    DeterministicTimer<{.scale = 1.6e-07}> linear_timer(
        time_limit_, superset_ct.linear().vars().size());
    for (int i = 0; i < superset_ct.linear().vars().size(); ++i) {
      const int var = superset_ct.linear().vars(i);
      const int64_t coeff = superset_ct.linear().coeffs(i);
      if (tmp_set->contains(var)) {
        ++num_matches;
        min_sum = std::min(min_sum, coeff);
        max_sum = std::max(max_sum, coeff);
        coeff_counts.push_back({superset_ct.linear().coeffs(i), 1});
      } else {
        reachable =
            reachable
                .AdditionWith(
                    context_->DomainOf(var).ContinuousMultiplicationBy(coeff))
                .RelaxIfTooComplex();
        temp_ct_.mutable_linear()->add_vars(var);
        temp_ct_.mutable_linear()->add_coeffs(coeff);
      }
    }

    // If a linear constraint contains more than one at_most_one or exactly_one,
    // after processing one, we might no longer have an inclusion.
    //
    // TODO(user): If we have multiple disjoint inclusions, we can propagate
    // more. For instance on neos-1593097.mps we basically have a
    // weighted_sum_over_at_most_one1 >= weighted_sum_over_at_most_one2.
    if (num_matches != tmp_set->size()) return kOk;
    if (subset_ct.constraint_case() == ConstraintProto::kExactlyOne) {
      context_->UpdateRuleStats("setppc: exactly_one included in linear");
    } else {
      context_->UpdateRuleStats("setppc: at_most_one included in linear");
    }

    reachable = reachable.AdditionWith(Domain(min_sum, max_sum));
    const Domain superset_rhs = ReadDomainFromProto(superset_ct.linear());
    if (reachable.IsIncludedIn(superset_rhs)) {
      // The constraint is trivial !
      context_->UpdateRuleStats("setppc: removed trivial linear constraint");
      *remove_superset = true;
      return kOk;
    }
    if (reachable.IntersectionWith(superset_rhs).IsEmpty()) {
      // TODO(user): constraint might become bool_or.
      *stop_processing_superset = true;
      return constraint_presolver_->MarkConstraintAsFalse(
          superset_c, "setppc: removed infeasible linear constraint");
    }

    // We reuse the normal linear constraint code to propagate domains of
    // the other variable using the inclusion information.
    if (superset_ct.enforcement_literal().empty()) {
      CHECK_GT(num_matches, 0);
      FillDomainInProto(ReadDomainFromProto(superset_ct.linear())
                            .AdditionWith(Domain(-max_sum, -min_sum)),
                        temp_ct_.mutable_linear());
      if (constraint_presolver_->PropagateDomainsInLinear(&temp_ct_).unsat()) {
        return kUnsat;
      }
    }

    // If we have an exactly one in a linear, we can shift the coefficients of
    // all these variables by any constant value. We select a value that reduces
    // the number of terms the most.
    std::sort(coeff_counts.begin(), coeff_counts.end());
    int new_size = 0;
    for (int i = 0; i < coeff_counts.size(); ++i) {
      if (new_size > 0 &&
          coeff_counts[i].first == coeff_counts[new_size - 1].first) {
        coeff_counts[new_size - 1].second++;
        continue;
      }
      coeff_counts[new_size++] = coeff_counts[i];
    }
    coeff_counts.resize(new_size);
    int64_t best = 0;
    int64_t best_count = 0;
    for (const auto [coeff, count] : coeff_counts) {
      if (count > best_count) {
        best = coeff;
        best_count = count;
      }
    }
    if (best != 0) {
      LinearConstraintProto new_ct = superset_ct.linear();
      int new_size = 0;
      for (int i = 0; i < new_ct.vars().size(); ++i) {
        const int var = new_ct.vars(i);
        int64_t coeff = new_ct.coeffs(i);
        if (tmp_set->contains(var)) {
          if (coeff == best) continue;  // delete term.
          // Both `coeff` and `best` are coefficients of Booleans in
          // `superset_ct`, which satisfies LinearOverflowChecker
          // (sum_max - sum_min <= kint64max / 2), so |coeff - best| <=
          // kint64max / 2 cannot overflow.
          coeff -= best;
        }
        new_ct.set_vars(new_size, var);
        new_ct.set_coeffs(new_size, coeff);
        ++new_size;
      }

      new_ct.mutable_vars()->Truncate(new_size);
      new_ct.mutable_coeffs()->Truncate(new_size);
      Domain new_rhs;
      if (SafeAddDomains(ReadDomainFromProto(new_ct), Domain(-best),
                         &new_rhs) &&
          !context_->PossibleIntegerOverflow(new_ct.vars(), new_ct.coeffs())) {
        // Keep the shifted linear RHS inside [-kint64max / 2, kint64max / 2]
        // (matching CanonicalizeLinear()), which cannot cut solutions since
        // PossibleIntegerOverflow() above guarantees min/max activity lies in
        // this range.
        new_rhs =
            new_rhs.IntersectionWith(Domain(-kint64max / 2, kint64max / 2));
        if (new_rhs.IsEmpty()) {
          *stop_processing_superset = true;
          return constraint_presolver_->MarkConstraintAsFalse(
              superset_c, "setppc: removed infeasible linear constraint");
        }
        FillDomainInProto(new_rhs, &new_ct);
        context_->ModifyConstraint(
            superset_c, [&](ConstraintProto* mutable_ct) {
              *mutable_ct->mutable_linear() = std::move(new_ct);
            });
        context_->UpdateRuleStats("setppc: reduced linear coefficients");
      }
    }

    return kOk;
  }

  // We can't deduce anything in the last remaining cases, like an at most one
  // in an at least one.
  return kOk;
}

// TODO(user): TransformIntoMaxCliques() convert the bool_and to
// at_most_one, but maybe also duplicating them into bool_or would allow this
// function to do more presolving.
//
// TODO(user): If an exactly_one of size n and a clause/amo share n - 1 terms,
// then we can simplify the clause by using the last term of the exactly_one
// inside it instead.
FeasibilityStatus CpModelPresolver::ProcessSetPPC() {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // TODO(user): compute on the fly instead of temporary storing variables?
  CompactVectorVector<int> storage;
  InclusionDetector detector(storage, time_limit_);
  detector.SetWorkLimit(context_->params().presolve_inclusion_work_limit());

  // We use an encoding of literal that allows to index arrays.
  std::vector<int> temp_literals;
  const int num_constraints = context_->NumConstraints();
  std::vector<int> relevant_constraints;
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    const auto type = ct.constraint_case();
    if (type == ConstraintProto::kBoolOr ||
        type == ConstraintProto::kAtMostOne ||
        type == ConstraintProto::kExactlyOne) {
      temp_literals.clear();
      for (const int ref :
           type == ConstraintProto::kAtMostOne ? ct.at_most_one().literals()
           : type == ConstraintProto::kBoolOr  ? ct.bool_or().literals()
                                               : ct.exactly_one().literals()) {
        temp_literals.push_back(
            Literal(BooleanVariable(PositiveRef(ref)), RefIsPositive(ref))
                .Index()
                .value());
      }
      relevant_constraints.push_back(c);
      detector.AddPotentialSet(storage.Add(temp_literals));
    } else if (type == ConstraintProto::kLinear) {
      // We also want to test inclusion with the pseudo-Boolean part of
      // linear constraints of size at least 3. Exactly one of size two are
      // equivalent literals, and we already deal with this case.
      //
      // TODO(user): This is not ideal as we currently only process exactly one
      // included into linear, and we add overhead by detecting all the other
      // cases that we ignore later. That said, we could just propagate a bit
      // more the domain if we know at_least_one or at_most_one between literals
      // in a linear constraint.
      const int size = ct.linear().vars().size();
      if (size <= 2) continue;

      // TODO(user): We only deal with positive var here. Ideally we should
      // match the VARIABLES of the at_most_one/exactly_one with the VARIABLES
      // of the linear, and complement all variables to have a literal
      // inclusion.
      temp_literals.clear();
      for (int i = 0; i < size; ++i) {
        const int var = ct.linear().vars(i);
        if (!context_->CanBeUsedAsLiteral(var)) continue;
        temp_literals.push_back(
            Literal(BooleanVariable(var), true).Index().value());
      }
      if (temp_literals.size() > 2) {
        // Note that we only care about the linear being the superset.
        relevant_constraints.push_back(c);
        detector.AddPotentialSuperset(storage.Add(temp_literals));
      }
    }
  }

  absl::flat_hash_set<int> tmp_set;
  int64_t num_inclusions = 0;
  bool unsat = false;
  temp_ct_.Clear();
  detector.DetectInclusions([&](int subset, int superset) {
    ++num_inclusions;
    bool remove_subset = false;
    bool remove_superset = false;
    bool stop_processing_superset = false;
    const int subset_c = relevant_constraints[subset];
    const int superset_c = relevant_constraints[superset];
    detector.IncreaseWorkDone(storage[subset].size());
    detector.IncreaseWorkDone(storage[superset].size());
    if (ProcessSetPPCSubset(subset_c, superset_c, &tmp_set, &remove_subset,
                            &remove_superset, &stop_processing_superset)
            .unsat()) {
      unsat = true;
      detector.Stop();
      return;
    }
    if (remove_subset) {
      context_->ClearConstraint(subset_c);
      detector.StopProcessingCurrentSubset();
    }
    if (remove_superset) {
      context_->ClearConstraint(superset_c);
      detector.StopProcessingCurrentSuperset();
    }
    if (stop_processing_superset) {
      detector.StopProcessingCurrentSuperset();
    }
  });
  if (unsat) return kUnsat;

  logger.AddCounter("relevant_constraints", relevant_constraints.size());
  logger.AddCounter("num_inclusions", num_inclusions);
  return kOk;
}

FeasibilityStatus CpModelPresolver::DetectIncludedEnforcement() {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // TODO(user): compute on the fly instead of temporary storing variables?
  std::vector<int> relevant_constraints;
  CompactVectorVector<int> storage;
  InclusionDetector detector(storage, time_limit_);
  detector.SetWorkLimit(context_->params().presolve_inclusion_work_limit());

  std::vector<int> temp_literals;
  const int num_constraints = context_->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (ct.enforcement_literal().size() <= 1) continue;

    // Make sure there is no x => x.
    if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      if (constraint_presolver_->PresolveOneConstraint(c).unsat()) {
        return kUnsat;
      }
    }

    // We use an encoding of literal that allows to index arrays.
    temp_literals.clear();
    for (const int ref : ct.enforcement_literal()) {
      temp_literals.push_back(
          Literal(BooleanVariable(PositiveRef(ref)), RefIsPositive(ref))
              .Index()
              .value());
    }
    relevant_constraints.push_back(c);

    // We only deal with bool_and included in other. Not the other way around,
    // Although linear enforcement included in bool_and does happen.
    if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      detector.AddPotentialSet(storage.Add(temp_literals));
    } else {
      detector.AddPotentialSuperset(storage.Add(temp_literals));
    }
  }

  int64_t num_inclusions = 0;
  bool unsat = false;
  detector.DetectInclusions([&](int subset, int superset) {
    ++num_inclusions;
    const int subset_c = relevant_constraints[subset];
    const int superset_c = relevant_constraints[superset];
    const ConstraintProto& subset_ct = context_->Constraint(subset_c);
    const ConstraintProto& superset_ct = context_->Constraint(superset_c);
    if (subset_ct.constraint_case() != ConstraintProto::kBoolAnd) return;

    detector.IncreaseWorkDone(subset_ct.bool_and().literals().size());
    tmp_literal_set_.clear();
    for (const int ref : subset_ct.bool_and().literals()) {
      tmp_literal_set_.insert(ref);
    }

    // Filter superset enforcement.
    {
      const auto& enf = superset_ct.enforcement_literal();
      detector.IncreaseWorkDone(enf.size());
      bool filtered = false;
      for (int i = 0; i < enf.size(); ++i) {
        const int ref = enf[i];
        if (tmp_literal_set_.contains(ref)) {
          if (!filtered) {
            filtered = true;
            tmp_kept_literals_.assign(enf.begin(), enf.begin() + i);
          }
          context_->UpdateRuleStats("bool_and: filtered enforcement");
        } else if (tmp_literal_set_.contains(NegatedRef(ref))) {
          context_->UpdateRuleStats("bool_and: never enforced");
          context_->ClearConstraint(superset_c);
          detector.StopProcessingCurrentSuperset();
          return;
        } else if (filtered) {
          tmp_kept_literals_.push_back(ref);
        }
      }
      if (filtered) {
        context_->SetEnforcementLiterals(superset_c, tmp_kept_literals_);
      }
    }

    if (superset_ct.constraint_case() == ConstraintProto::kBoolAnd) {
      const auto& lits = superset_ct.bool_and().literals();
      detector.IncreaseWorkDone(lits.size());
      bool filtered = false;
      for (int i = 0; i < lits.size(); ++i) {
        const int ref = lits[i];
        if (tmp_literal_set_.contains(ref)) {
          if (!filtered) {
            filtered = true;
            tmp_kept_literals_.assign(lits.begin(), lits.begin() + i);
          }
          context_->UpdateRuleStats("bool_and: filtered literal");
        } else if (tmp_literal_set_.contains(NegatedRef(ref))) {
          if (constraint_presolver_
                  ->MarkConstraintAsFalse(superset_c, "bool_and: must be false")
                  .unsat()) {
            unsat = true;
            detector.Stop();
            return;
          }
          detector.StopProcessingCurrentSuperset();
          return;
        } else if (filtered) {
          tmp_kept_literals_.push_back(ref);
        }
      }
      if (filtered) {
        context_->SetTypeAndBoolArgument(superset_c, ConstraintProto::kBoolAnd,
                                         tmp_kept_literals_);
      }
    }

    if (superset_ct.constraint_case() == ConstraintProto::kLinear) {
      context_->UpdateRuleStats("TODO bool_and enforcement in linear enf");
    }
  });
  if (unsat) return kUnsat;

  logger.AddCounter("relevant_constraints", relevant_constraints.size());
  logger.AddCounter("num_inclusions", num_inclusions);
  return kOk;
}

// Note that because we remove the linear constraint, this will not be called
// often, so it is okay to use "heavy" data structure here.
//
// TODO(user): in the at most one case, consider always creating an associated
// literal (l <=> var == rhs), and add the exactly_one = at_most_one U not(l)?
// This constraint is implicit from what we create, however internally we will
// not recover it easily, so we might not add the linear relaxation
// corresponding to the constraint we just removed.
FeasibilityStatus CpModelPresolver::ProcessEncodingFromLinear(
    const int linear_encoding_ct_index,
    const ConstraintProto& at_most_or_exactly_one, int64_t* num_unique_terms,
    int64_t* num_multiple_terms) {
  // Preprocess exactly or at most one.
  bool in_exactly_one = false;
  absl::flat_hash_map<int, int> var_to_ref;
  if (at_most_or_exactly_one.constraint_case() == ConstraintProto::kAtMostOne) {
    for (const int ref : at_most_or_exactly_one.at_most_one().literals()) {
      CHECK(!var_to_ref.contains(PositiveRef(ref)));
      var_to_ref[PositiveRef(ref)] = ref;
    }
  } else {
    CHECK_EQ(at_most_or_exactly_one.constraint_case(),
             ConstraintProto::kExactlyOne);
    in_exactly_one = true;
    for (const int ref : at_most_or_exactly_one.exactly_one().literals()) {
      CHECK(!var_to_ref.contains(PositiveRef(ref)));
      var_to_ref[PositiveRef(ref)] = ref;
    }
  }

  // Preprocess the linear constraints.
  const ConstraintProto& linear_encoding =
      context_->Constraint(linear_encoding_ct_index);
  int64_t rhs = linear_encoding.linear().domain(0);
  int target_var = -1;
  int64_t target_coeff = 0;
  std::vector<std::pair<int, int64_t>> ref_to_coeffs;
  const int num_terms = linear_encoding.linear().vars().size();
  for (int i = 0; i < num_terms; ++i) {
    const int var = linear_encoding.linear().vars(i);
    const int64_t coeff = linear_encoding.linear().coeffs(i);
    const auto it = var_to_ref.find(var);

    if (it == var_to_ref.end()) {
      CHECK_EQ(target_var, -1) << "Uniqueness";
      CHECK_EQ(std::abs(coeff), 1);
      target_var = var;
      target_coeff = coeff;
      continue;
    }

    // We transform the constraint so that the Boolean reference match exactly
    // what is in the at most one.
    if (it->second == var) {
      // The term in the constraint is the same as in the at_most_one.
      ref_to_coeffs.push_back({var, coeff});
    } else {
      // We replace "coeff * var" by "coeff - coeff * (1 - var)"
      rhs -= coeff;
      ref_to_coeffs.push_back({NegatedRef(var), -coeff});
    }
  }
  if (target_var == -1 || context_->CanBeUsedAsLiteral(target_var)) {
    // We didn't find the unique integer variable. This might have happened
    // because by processing other encoding we might end up with a fully boolean
    // constraint. Just abort, it will be presolved later.
    context_->UpdateRuleStats("encoding: candidate linear is all boolean now");
    return kOk;
  }

  // Extract the encoding.
  // We have `target_coeff * target_var + sum coeff * lit == rhs`, so when `lit`
  // is true, `target_var == target_coeff * (rhs - coeff)` (with
  // `target_coeff` in {-1, 1}).
  const int64_t default_value = target_coeff * rhs;
  std::vector<int64_t> all_values;
  absl::btree_map<int64_t, std::vector<int>> value_to_refs;
  for (const auto& [ref, coeff] : ref_to_coeffs) {
    const int64_t value = target_coeff * (rhs - coeff);
    all_values.push_back(value);
    value_to_refs[value].push_back(ref);
    var_to_ref.erase(PositiveRef(ref));
  }
  // The one not used "encodes" the default value.
  for (const auto& [var, ref] : var_to_ref) {
    all_values.push_back(default_value);
    value_to_refs[default_value].push_back(ref);
  }
  if (!in_exactly_one) {
    // To cover the corner case when the inclusion is an equality. For an at
    // most one, the default value should be always reachable when all Booleans
    // are false.
    all_values.push_back(default_value);
  }

  // Make sure the target domain is up to date.
  const Domain new_domain = Domain::FromValues(all_values);
  bool domain_reduced = false;
  if (context_->IntersectDomainWith(target_var, new_domain, &domain_reduced)
          .unsat()) {
    return kUnsat;
  }
  if (domain_reduced) {
    context_->UpdateRuleStats("encoding: reduced target domain");
  }

  if (context_->CanBeUsedAsLiteral(target_var)) {
    // If target is now a literal, let's not process it here.
    context_->UpdateRuleStats("encoding: candidate linear is all boolean now");
    return kOk;
  }

  // Encode the encoding.
  absl::flat_hash_set<int64_t> value_set;
  for (const int64_t v : context_->DomainOf(target_var).Values()) {
    value_set.insert(v);
  }
  for (auto& [value, literals] : value_to_refs) {
    // For determinism.
    absl::c_sort(literals);

    // If the value is not in the domain, just set all literals to false.
    if (!value_set.contains(value)) {
      for (const int lit : literals) {
        if (context_->SetLiteralToFalse(lit).unsat()) return kUnsat;
      }
      continue;
    }

    if (literals.size() == 1 && (in_exactly_one || value != default_value)) {
      // Optimization if there is just one literal for this value.
      // Note that for the "at most one" case, we can't do that for the rhs.
      ++*num_unique_terms;
      if (context_->InsertVarValueEncoding(literals[0], target_var, value)
              .unsat()) {
        return kUnsat;
      }
    } else {
      ++*num_multiple_terms;
      const int associated_lit =
          context_->GetOrCreateVarValueEncoding(target_var, value);
      for (const int lit : literals) {
        context_->AddImplication(context_->GetLiteralRepresentative(lit),
                                 associated_lit);
      }

      // All false means associated_lit is false too.
      // But not for the rhs case if we are not in exactly one.
      if (in_exactly_one || value != default_value) {
        // TODO(user): Instead of bool_or + implications, we could add an
        // exactly one! Experiment with this. In particular it might capture
        // more structure for later heuristic to add the exactly one instead.
        // This also applies to automata/table/element expansion.
        context_->AddConstraint([&](ConstraintProto* new_ct) {
          auto* bool_or = new_ct->mutable_bool_or();
          for (const int lit : literals) {
            bool_or->add_literals(context_->GetLiteralRepresentative(lit));
          }
          bool_or->add_literals(NegatedRef(associated_lit));
        });
      }
    }
  }

  // Remove linear constraint now that it is fully encoded.
  context_->ClearConstraint(linear_encoding_ct_index);
  return kOk;
}

// Note that our symmetry-detector will also identify full permutation group
// for these columns, but it is better to handle that even before. We can
// also detect variables with different domains but with identical columns.
FeasibilityStatus CpModelPresolver::DetectDuplicateColumns() {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().keep_all_feasible_solutions_in_presolve()) {
    return kOk;
  }
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);
  DeterministicTimer2<{.scale1 = 1.6e-08, .scale2 = 2.7e-08, .offset = 6.5e-09}>
      timer(time_limit_);

  const int num_vars = context_->NumVariables();
  const int num_constraints = context_->NumConstraints();
  int64_t work2 = 0;

  if (context_->WorkingModel().has_objective()) {
    context_->WriteObjectiveToProto();
  }

  // We will only support columns that include:
  // - objective (using kObjectiveConstraint = -1)
  // - linear (non-enforced part)
  // - at_most_one/exactly_one/clauses (but with positive variable only).
  //
  // TODO(user): deal with enforcement_literal, especially bool_and. It is a bit
  // annoying to have to deal with all kind of constraints. Maybe convert
  // bool_and to at_most_one first? We already do that in other places. Note
  // however that an at most one of size 2 means at most 2 columns can be
  // identical. If we have a bool and with many terms on the left, all columns
  // could be identical, but we have to linearize the constraint first.
  //
  // TODO(user): deal with equivalent column with different objective value.
  // It might not be easy to presolve, but we can at least have a single
  // variable = sum of var appearing only in objective. And we can transfer the
  // min cost.
  auto scan_supported_entries = [&](auto&& on_entry) {
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = context_->Constraint(c);
      absl::Span<const int> literals;

      bool is_amo = false;
      if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
        is_amo = true;
        literals = ct.at_most_one().literals();
      } else if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        is_amo = true;  // That works here.
        literals = ct.exactly_one().literals();
      } else if (ct.constraint_case() == ConstraintProto::kBoolOr) {
        literals = ct.bool_or().literals();
      }

      if (!literals.empty()) {
        work2 += literals.size();
        for (const int lit : literals) {
          // It is okay to ignore terms (the columns will not be full).
          if (!RefIsPositive(lit)) continue;
          on_entry(lit, c, /*coeff=*/int64_t{1}, /*is_bool=*/true, is_amo);
        }
        continue;
      }

      if (ct.constraint_case() == ConstraintProto::kLinear) {
        const int num_terms = ct.linear().vars().size();
        work2 += num_terms;
        for (int i = 0; i < num_terms; ++i) {
          on_entry(ct.linear().vars(i), c, ct.linear().coeffs(i),
                   /*is_bool=*/false, /*is_amo=*/false);
        }
        continue;
      }
    }

    if (context_->WorkingModel().has_objective()) {
      const int num_terms = context_->WorkingModel().objective().vars().size();
      work2 += num_terms;
      for (int i = 0; i < num_terms; ++i) {
        on_entry(context_->WorkingModel().objective().vars(i),
                 kObjectiveConstraint,
                 context_->WorkingModel().objective().coeffs(i),
                 /*is_bool=*/false, /*is_amo=*/false);
      }
    }
  };

  // Pass 1: compute an incremental 64-bit fingerprint and size per column in
  // O(num_vars) memory so we only materialize columns whose hashes collide.
  std::vector<uint64_t> col_hash(num_vars, kDefaultFingerprintSeed);
  std::vector<int> col_size(num_vars, 0);
  std::vector<bool> appear_in_amo(num_vars, false);
  std::vector<bool> appear_in_bool_constraint(num_vars, false);
  scan_supported_entries(
      [&](int var, int c, int64_t coeff, bool is_bool, bool is_amo) {
        if (is_bool) {
          if (is_amo) appear_in_amo[var] = true;
          appear_in_bool_constraint[var] = true;
        }
        const std::array<uint64_t, 2> entry = {static_cast<uint64_t>(c),
                                               static_cast<uint64_t>(coeff)};
        col_hash[var] = FingerprintSingleField(entry, col_hash[var]);
        ++col_size[var];
      });

  // Only consider "full" columns.
  std::vector<std::pair<uint64_t, int>> hash_and_var;
  for (int var = 0; var < num_vars; ++var) {
    const int size_seen = col_size[var];
    if (size_seen == 0) continue;
    if (size_seen != context_->VarToConstraints(var).size()) continue;

    // TODO(user): If we have duplicate columns appearing in Boolean constraints
    // we can only easily substitute if the sum of columns is a Boolean (i.e. if
    // it appears in an at-most-one or exactly_one). Otherwise we will need to
    // transform such constraint to linear, do that?
    if (appear_in_bool_constraint[var] && !appear_in_amo[var]) {
      context_->UpdateRuleStats(
          "TODO duplicate: duplicate columns in Boolean constraints");
      continue;
    }

    work2 += size_seen;
    hash_and_var.push_back({col_hash[var], var});
  }
  gtl::STLClearObject(&col_hash);
  gtl::STLClearObject(&appear_in_bool_constraint);

  std::sort(hash_and_var.begin(), hash_and_var.end());

  std::vector<int> var_to_cand_idx(num_vars, -1);
  std::vector<int> cand_vars;
  std::vector<int> group_ends;
  std::vector<int64_t> col_starts;
  int64_t total_candidate_nnz = 0;
  for (int next, start = 0; start < hash_and_var.size(); start = next) {
    next = start + 1;
    while (next < hash_and_var.size() &&
           hash_and_var[next].first == hash_and_var[start].first) {
      ++next;
    }
    if (next - start < 2) continue;
    for (int i = start; i < next; ++i) {
      const int var = hash_and_var[i].second;
      var_to_cand_idx[var] = static_cast<int>(cand_vars.size());
      cand_vars.push_back(var);
      col_starts.push_back(total_candidate_nnz);
      total_candidate_nnz += col_size[var];
    }
    group_ends.push_back(static_cast<int>(cand_vars.size()));
  }
  gtl::STLClearObject(&hash_and_var);
  gtl::STLClearObject(&col_size);

  if (cand_vars.empty()) {
    timer.Advance(num_constraints + num_vars, work2);
    logger.AddCounter("num_equiv_classes", 0);
    logger.AddCounter("num_removed_vars", 0);
    return kOk;
  }

  // Pass 2: materialize only colliding-hash columns into a single exact-sized
  // buffer and verify exact column equality within each hash group.
  CompactVectorVectorBuilder<int, int> rep_to_dups_builder;
  {
    col_starts.push_back(total_candidate_nnz);
    std::vector<int64_t> write_pos = col_starts;
    std::vector<std::pair<int, int64_t>> candidate_entries(total_candidate_nnz);
    scan_supported_entries(
        [&](int var, int c, int64_t coeff, bool /*is_bool*/, bool /*is_amo*/) {
          const int idx = var_to_cand_idx[var];
          if (idx != -1) {
            candidate_entries[write_pos[idx]++] = {c, coeff};
          }
        });
    gtl::STLClearObject(&var_to_cand_idx);
    for (int idx = 0; idx < cand_vars.size(); ++idx) {
      DCHECK_EQ(write_pos[idx], col_starts[idx + 1]);
    }
    gtl::STLClearObject(&write_pos);

    auto get_column = [&](int idx) {
      return absl::MakeConstSpan(candidate_entries.data() + col_starts[idx],
                                 col_starts[idx + 1] - col_starts[idx]);
    };
    std::vector<std::pair<int, int>> group_reps;
    int group_start = 0;
    for (const int group_end : group_ends) {
      group_reps.clear();
      for (int idx = group_start; idx < group_end; ++idx) {
        const int var = cand_vars[idx];
        const absl::Span<const std::pair<int, int64_t>> col = get_column(idx);
        int matched_rep = -1;
        for (const auto [rep_var, rep_idx] : group_reps) {
          if (get_column(rep_idx) == col) {
            matched_rep = rep_var;
            break;
          }
        }
        if (matched_rep != -1) {
          rep_to_dups_builder.Add(matched_rep, var);
        } else {
          group_reps.push_back({var, idx});
        }
      }
      group_start = group_end;
    }
  }
  gtl::STLClearObject(&cand_vars);
  gtl::STLClearObject(&group_ends);
  gtl::STLClearObject(&col_starts);

  // Process duplicates.
  int num_equivalent_classes = 0;
  const CompactVectorVector<int, int> rep_to_dups(rep_to_dups_builder);
  std::vector<std::pair<int, int64_t>> definition;
  std::vector<int> var_to_remove;
  std::vector<int> var_to_rep(num_vars, -1);
  for (int var = 0; var < rep_to_dups.size(); ++var) {
    if (rep_to_dups[var].empty()) continue;

    // Since columns are the same, we can introduce a new variable = sum all
    // columns. Note that the linear expression will not overflow, but the
    // overflow check also requires that max_sum < int_max/2, which might
    // happen.
    //
    // In the corner case where there is a lot of holes in the domain, and the
    // sum domain is too complex, we skip. Hopefully this should be rare.
    definition.clear();
    definition.push_back({var, 1});
    Domain domain = context_->DomainOf(var);
    for (const int other_var : rep_to_dups[var]) {
      definition.push_back({other_var, 1});
      domain = domain.AdditionWith(context_->DomainOf(other_var));
      if (domain.NumIntervals() > 100) break;
    }
    if (domain.NumIntervals() > 100) {
      context_->UpdateRuleStats(
          "TODO duplicate: domain of the sum is too complex");
      continue;
    }
    if (appear_in_amo[var]) {
      domain = domain.IntersectionWith(Domain(0, 1));
    }
    if (domain.IsEmpty()) {
      return context_->NotifyUnsat(
          "duplicate: empty domain for the sum of variables");
    }
    const int new_var = context_->NewIntVarWithDefinition(
        domain, definition, /*append_constraint_to_mapping_model=*/true);
    if (new_var == -1) {
      context_->UpdateRuleStats("TODO duplicate: possible overflow");
      continue;
    }

    var_to_remove.push_back(var);
    CHECK_EQ(var_to_rep[var], -1);
    var_to_rep[var] = new_var;
    for (const int other_var : rep_to_dups[var]) {
      var_to_remove.push_back(other_var);
      CHECK_EQ(var_to_rep[other_var], -1);
      var_to_rep[other_var] = new_var;
    }

    // Deal with objective right away.
    const int64_t obj_coeff = context_->ObjectiveCoeff(var);
    if (obj_coeff != 0) {
      context_->RemoveVariableFromObjective(var);
      for (const int other_var : rep_to_dups[var]) {
        CHECK_EQ(context_->ObjectiveCoeff(other_var), obj_coeff);
        context_->RemoveVariableFromObjective(other_var);
      }
      context_->AddToObjective(new_var, obj_coeff);
    }

    num_equivalent_classes++;
  }

  // Let's rescan the model, and remove all variables, replacing them by
  // the sum. We do that in one O(model size) pass.
  if (!var_to_remove.empty()) {
    absl::flat_hash_set<int> seen;
    std::vector<int> kept_literals;
    std::vector<std::pair<int, int64_t>> new_terms;
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = context_->Constraint(c);

      seen.clear();
      new_terms.clear();

      // Deal with bool case.
      // TODO(user): maybe converting to linear + single code is better?
      const BoolArgumentProto* arg = nullptr;
      if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
        arg = &ct.at_most_one();
      } else if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        arg = &ct.exactly_one();
      } else if (ct.constraint_case() == ConstraintProto::kBoolOr) {
        arg = &ct.bool_or();
      }
      if (arg != nullptr) {
        kept_literals.clear();
        const int num_terms = arg->literals().size();
        work2 += num_terms;
        for (const int lit : arg->literals()) {
          const int rep = var_to_rep[PositiveRef(lit)];
          if (rep != -1) {
            CHECK(RefIsPositive(lit));
            const auto [_, inserted] = seen.insert(rep);
            if (inserted) new_terms.push_back({rep, 1});
            continue;
          }
          kept_literals.push_back(lit);
        }
        if (kept_literals.size() == num_terms) continue;  // skip.

        // TODO(user): clear amo/exo of size 1.
        for (const auto [var, coeff] : new_terms) {
          kept_literals.push_back(var);
        }
        context_->SetTypeAndBoolArgument(c, ct.constraint_case(),
                                         kept_literals);
        continue;
      }

      // Deal with linear case.
      if (ct.constraint_case() == ConstraintProto::kLinear) {
        const LinearConstraintProto& lin = ct.linear();
        const int num_terms = lin.vars().size();
        work2 += num_terms;
        bool has_replaced_var = false;
        for (int i = 0; i < num_terms; ++i) {
          if (var_to_rep[lin.vars(i)] != -1) {
            has_replaced_var = true;
            break;
          }
        }
        if (!has_replaced_var) continue;

        context_->ModifyConstraint(c, [&](ConstraintProto* mutable_ct) {
          LinearConstraintProto* mut_lin = mutable_ct->mutable_linear();
          int new_size = 0;
          for (int i = 0; i < num_terms; ++i) {
            const int var = mut_lin->vars(i);
            const int64_t coeff = mut_lin->coeffs(i);
            const int rep = var_to_rep[var];
            if (rep != -1) {
              const auto [_, inserted] = seen.insert(rep);
              if (inserted) new_terms.push_back({rep, coeff});
              continue;
            }
            mut_lin->set_vars(new_size, var);
            mut_lin->set_coeffs(new_size, coeff);
            ++new_size;
          }
          mut_lin->mutable_vars()->Truncate(new_size);
          mut_lin->mutable_coeffs()->Truncate(new_size);
          for (const auto [var, coeff] : new_terms) {
            mut_lin->add_vars(var);
            mut_lin->add_coeffs(coeff);
          }
        });
        continue;
      }
    }
  }

  // We removed all occurrence of "var_to_remove" so we can remove them now.
  // Note that since we introduce a new variable per equivalence class, we
  // remove one less for each equivalent class.
  const int num_var_reduction = var_to_remove.size() - num_equivalent_classes;
  for (const int var : var_to_remove) {
    CHECK(context_->VarToConstraints(var).empty());
    context_->MarkVariableAsRemoved(var);
  }
  if (num_var_reduction > 0) {
    context_->UpdateRuleStats("duplicate: removed duplicated column",
                              num_var_reduction);
  }

  timer.Advance(num_constraints + num_vars, work2);
  logger.AddCounter("num_equiv_classes", num_equivalent_classes);
  logger.AddCounter("num_removed_vars", num_var_reduction);
  return kOk;
}

namespace {

// Deduplicates reverse-orientation `circuit` (or dimension-free `routes`)
// constraints whose transposed arc list canonicalizes to an already-seen
// constraint of the same type.
void RemoveReverseGraphDuplicates(absl::Span<const int> ct_indices,
                                  bool is_routes, PresolveContext* context) {
  if (ct_indices.size() < 2) return;
  using GraphKey = std::tuple<std::vector<int>, std::vector<int>,
                              std::vector<int>, std::vector<int>>;
  absl::flat_hash_set<GraphKey> seen;
  seen.reserve(ct_indices.size());
  for (const int c : ct_indices) {
    const ConstraintProto& ct = context->Constraint(c);
    const auto& tails = is_routes ? ct.routes().tails() : ct.circuit().tails();
    const auto& heads = is_routes ? ct.routes().heads() : ct.circuit().heads();
    const auto& lits =
        is_routes ? ct.routes().literals() : ct.circuit().literals();
    if (lits.size() <= 1) continue;

    google::protobuf::RepeatedField<int32_t> rev_tails = heads;
    google::protobuf::RepeatedField<int32_t> rev_heads = tails;
    google::protobuf::RepeatedField<int32_t> rev_lits = lits;
    const bool has_true_arc = absl::c_any_of(
        rev_lits, [context](int lit) { return context->LiteralIsTrue(lit); });
    const int true_lit = has_true_arc ? context->GetTrueLiteral()
                                      : std::numeric_limits<int>::max();
    CanonicalizeGraphArcsAndNodes(&rev_tails, &rev_heads, &rev_lits,
                                  /*keep_node_zero_index=*/is_routes, true_lit);
    std::vector<int> enf(ct.enforcement_literal().begin(),
                         ct.enforcement_literal().end());
    GraphKey rev_key(enf, std::vector<int>(rev_tails.begin(), rev_tails.end()),
                     std::vector<int>(rev_heads.begin(), rev_heads.end()),
                     std::vector<int>(rev_lits.begin(), rev_lits.end()));
    if (seen.contains(rev_key)) {
      context->ClearConstraint(c);
      context->UpdateRuleStats(
          is_routes ? "duplicate: removed reverse routes constraint"
                    : "duplicate: removed reverse circuit constraint");
      continue;
    }
    seen.emplace(std::move(enf), std::vector<int>(tails.begin(), tails.end()),
                 std::vector<int>(heads.begin(), heads.end()),
                 std::vector<int>(lits.begin(), lits.end()));
  }
}

}  // namespace

FeasibilityStatus CpModelPresolver::DetectDuplicateConstraints() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // We need the objective written for this.
  if (context_->WorkingModel().has_objective()) {
    if (context_->CanonicalizeObjective().unsat()) return kUnsat;
    context_->WriteObjectiveToProto();
  }

  // If we detect duplicate intervals, we will remap constraints using them.
  std::vector<int> interval_mapping;
  std::vector<int> new_target_equalities;

  // Remove duplicate constraints.
  // Note that at this point the objective in the proto should be up to date.
  //
  // TODO(user): We might want to do that earlier so that our count of variable
  // usage is not biased by duplicate constraints.
  const std::vector<std::pair<int, int>> duplicates = FindDuplicateConstraints(
      context_->WorkingModel(), /*ignore_enforcement=*/false,
      /*ignore_linear_domain=*/true, /*ignore_target_of_expression=*/true,
      time_limit_);
  logger.AddCounter("duplicates", duplicates.size());
  for (const auto& [dup, rep] : duplicates) {
    // Note that it is important to look at the type of the representative in
    // case the constraint became empty.
    DCHECK_LT(kObjectiveConstraint, 0);
    const int type = rep == kObjectiveConstraint
                         ? kObjectiveConstraint
                         : context_->Constraint(rep).constraint_case();

    if (type == ConstraintProto::kInterval) {
      interval_mapping.resize(context_->NumConstraints(), -1);
      CHECK_EQ(interval_mapping[rep], -1);
      interval_mapping[dup] = rep;
    }

    // For linear constraint, we merge their rhs since it was ignored in the
    // FindDuplicateConstraints() call.
    if (type == ConstraintProto::kLinear) {
      const Domain rep_domain =
          ReadDomainFromProto(context_->Constraint(rep).linear());
      const Domain d = ReadDomainFromProto(context_->Constraint(dup).linear());
      if (rep_domain != d) {
        context_->UpdateRuleStats("duplicate: merged rhs of linear constraint");
        const Domain rhs = rep_domain.IntersectionWith(d);
        if (rhs.IsEmpty()) {
          if (constraint_presolver_
                  ->MarkConstraintAsFalse(rep, "duplicate: false after merging")
                  .unsat()) {
            return kUnsat;
          }

          // The representative constraint is no longer a linear constraint,
          // so we will not enter this type case again and will just remove
          // all subsequent duplicate linear constraints.
          continue;
        }
        context_->SetLinearDomain(rep, rhs);
      }
    }

    if (type == kObjectiveConstraint) {
      context_->UpdateRuleStats(
          "duplicate: linear constraint parallel to objective");
      const Domain d = ReadDomainFromProto(context_->Constraint(dup).linear());
      if (context_->RestrictObjectiveDomain(d).unsat()) return kUnsat;
    }

    // Deal with A = F(exprs) and B = F(exprs) which implies A <=> B.
    const LinearExpressionProto* a = nullptr;
    const LinearExpressionProto* b = nullptr;
    if (type == ConstraintProto::kIntProd) {
      a = &context_->Constraint(rep).int_prod().target();
      b = &context_->Constraint(dup).int_prod().target();
    } else if (type == ConstraintProto::kLinMax) {
      a = &context_->Constraint(rep).lin_max().target();
      b = &context_->Constraint(dup).lin_max().target();
    } else if (type == ConstraintProto::kIntMod) {
      a = &context_->Constraint(rep).int_mod().target();
      b = &context_->Constraint(dup).int_mod().target();
    } else if (type == ConstraintProto::kIntDiv) {
      a = &context_->Constraint(rep).int_div().target();
      b = &context_->Constraint(dup).int_div().target();
    }
    if (a != nullptr) {
      // If they are equal, we fall back to the default case.
      if (!LinearExpressionProtosAreExactlyEqual(*a, *b)) {
        const std::string rule_name = absl::StrCat(
            "duplicate: new equivalence via X = Y = ",
            ConstraintCaseName(context_->Constraint(rep).constraint_case()),
            "(vars)");

        // We don't know what to do if there are enforcement.
        //
        // The code is still correct for the case of longer linear, but I am not
        // sure it is always a simplification. In any case, it shouldn't
        // happened often as in most situation our "targets" should be linear1.
        if (!context_->Constraint(rep).enforcement_literal().empty() ||
            (a->vars().size() > 1 && !b->vars().empty()) ||
            (b->vars().size() > 1 && !a->vars().empty())) {
          context_->UpdateRuleStats(absl::StrCat("TODO ", rule_name));
          continue;
        }

        // TODO(user): Do substitution right away? that would require some
        // refactoring as our code to handle complex u X + v Y = rhs is not so
        // easy to use.
        LinearConstraintProto linear;
        linear.add_domain(0);
        linear.add_domain(0);
        if (!SafeAddLinearExpressionToLinearConstraint(*a, 1, &linear) ||
            !SafeAddLinearExpressionToLinearConstraint(*b, -1, &linear) ||
            context_->PossibleIntegerOverflow(linear.vars(), linear.coeffs())) {
          continue;
        }
        const int new_ct_index =
            context_->AddConstraint([&linear](ConstraintProto* new_ct) {
              *new_ct->mutable_linear() = std::move(linear);
            });

        // Note that we clear the duplicate constraint below.
        context_->UpdateRuleStats(rule_name);

        // This makes sure that if we have a long-linear and a constant for
        // instance, we keep the constant = f(vars) and not the other one.
        // Note that b always correspond to the "dup" constraint.
        if (b->vars().size() < a->vars().size()) {
          context_->SwapConstraints(rep, dup);
        }

        // Defer `PresolveSmallLinear` until after the `duplicates` loop so
        // storing affine relations does not demote variables referenced by
        // remaining `(dup, rep)` pairs in this pass.
        new_target_equalities.push_back(new_ct_index);
      }
    }

    // Remove the duplicate constraint.
    context_->ClearConstraint(dup);
    context_->UpdateRuleStats("duplicate: removed constraint");
  }

  for (const int new_ct_index : new_target_equalities) {
    if (context_->CanonicalizeConstraint(new_ct_index).unsat()) return kUnsat;
    if (constraint_presolver_->PresolveSmallLinear(new_ct_index).unsat()) {
      return kUnsat;
    }
  }

  if (!interval_mapping.empty()) {
    context_->UpdateRuleStats("duplicate: remapped duplicate intervals");
    const int num_constraints = context_->NumConstraints();
    for (int c = 0; c < num_constraints; ++c) {
      if (!absl::c_any_of(UsedIntervals(context_->Constraint(c)), [&](int ref) {
            return interval_mapping[ref] != -1;
          })) {
        continue;
      }
      if (context_->CanonicalizeConstraint(c).unsat()) return kUnsat;
      context_->ModifyConstraint(
          c, [&interval_mapping](ConstraintProto* mutable_ct) {
            ApplyToAllIntervalIndices(
                [&interval_mapping](int* ref) {
                  const int new_ref = interval_mapping[*ref];
                  if (new_ref != -1) *ref = new_ref;
                },
                mutable_ct);
          });
    }
  }

  RemoveReverseGraphDuplicates(
      context_->ConstraintsOfType(ConstraintProto::kCircuit),
      /*is_routes=*/false, context_);
  std::vector<int> dim_free_routes;
  for (const int c : context_->ConstraintsOfType(ConstraintProto::kRoutes)) {
    if (context_->Constraint(c).routes().dimensions().empty()) {
      dim_free_routes.push_back(c);
    }
  }
  RemoveReverseGraphDuplicates(dim_free_routes, /*is_routes=*/true, context_);
  return kOk;
}

// Detect complementary pairs of unenforced size-2 lin_max constraints:
//   T1 = max(A, B)   and   T2 = max(-A, -B) = -min(A, B).
// Since max(A, B) + min(A, B) = A + B for any A and B, the second lin_max
// constraint can be replaced by the exact linear equality T1 - T2 = A + B.
FeasibilityStatus CpModelPresolver::DetectComplementaryLinMaxConstraints() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  using ExprKey = std::tuple<std::vector<int>, std::vector<int64_t>, int64_t>;
  const auto can_negate_expr = [](const LinearExpressionProto& expr) {
    if (expr.offset() == kint64min) return false;
    for (const int64_t coeff : expr.coeffs()) {
      if (coeff == kint64min) return false;
    }
    return true;
  };
  const auto make_expr_key = [](const LinearExpressionProto& expr,
                                int64_t scale) -> ExprKey {
    const std::vector<int> vars(expr.vars().begin(), expr.vars().end());
    std::vector<int64_t> coeffs(expr.coeffs_size());
    for (int i = 0; i < expr.coeffs_size(); ++i) {
      coeffs[i] = CapProd(expr.coeffs(i), scale);
    }
    return {vars, std::move(coeffs), CapProd(expr.offset(), scale)};
  };
  const absl::Span<const int> lin_max_span =
      context_->ConstraintsOfType(ConstraintProto::kLinMax);
  if (lin_max_span.size() < 2) return kOk;
  const std::vector<int> lin_max_cts_copy(lin_max_span.begin(),
                                          lin_max_span.end());
  absl::flat_hash_map<std::pair<ExprKey, ExprKey>, int> lin_max2_map;
  for (const int c : lin_max_cts_copy) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    if (ct.lin_max().exprs_size() != 2) continue;
    if (!can_negate_expr(ct.lin_max().exprs(0)) ||
        !can_negate_expr(ct.lin_max().exprs(1))) {
      continue;
    }

    // Since `lin_max` is in canonical form, `exprs(0) <= exprs(1)` already
    // holds; only `{-A, -B}` may swap order when coefficients are negated.
    const std::pair<ExprKey, ExprKey> pos_pair = {
        make_expr_key(ct.lin_max().exprs(0), 1),
        make_expr_key(ct.lin_max().exprs(1), 1)};

    const ExprKey neg0 = make_expr_key(ct.lin_max().exprs(0), -1);
    const ExprKey neg1 = make_expr_key(ct.lin_max().exprs(1), -1);
    const std::pair<ExprKey, ExprKey> neg_pair =
        neg1 < neg0 ? std::make_pair(neg1, neg0) : std::make_pair(neg0, neg1);

    // Skip self-complementary expressions where {A, B} == {-A, -B}
    // (i.e. B = -A, which encodes T = |A|); duplicates of |A| are already
    // handled by DetectDuplicateConstraints().
    if (pos_pair == neg_pair) continue;

    const auto it = lin_max2_map.find(neg_pair);
    if (it != lin_max2_map.end()) {
      // Found `rep_ct` with T1 = max(A, B) and `ct` with T2 = max(-A, -B).
      // Replace `ct` with the linear equality T1 - T2 - A - B == 0.
      const ConstraintProto& rep_ct = context_->Constraint(it->second);
      ConstraintProto candidate_ct;
      LinearConstraintProto* lin = candidate_ct.mutable_linear();
      lin->add_domain(0);
      lin->add_domain(0);
      const bool overflow = !SafeAddLinearExpressionToLinearConstraint(
                                rep_ct.lin_max().target(), 1, lin) ||
                            !SafeAddLinearExpressionToLinearConstraint(
                                ct.lin_max().target(), -1, lin) ||
                            !SafeAddLinearExpressionToLinearConstraint(
                                rep_ct.lin_max().exprs(0), -1, lin) ||
                            !SafeAddLinearExpressionToLinearConstraint(
                                rep_ct.lin_max().exprs(1), -1, lin);
      // Note that we must not canonicalize (which can have side effects on the
      // model) a constraint whose construction overflowed.
      if (overflow ||
          context_->PossibleIntegerOverflow(lin->vars(), lin->coeffs())) {
        continue;
      }
      if (context_->CanonicalizeDetachedConstraint(&candidate_ct).unsat()) {
        return kUnsat;
      }
      const int new_ct_index =
          context_->AddConstraint([&candidate_ct](ConstraintProto* new_ct) {
            *new_ct = std::move(candidate_ct);
          });
      if (constraint_presolver_->PresolveSmallLinear(new_ct_index).unsat()) {
        return kUnsat;
      }
      context_->ClearConstraint(c);
      context_->UpdateRuleStats(
          "duplicate: max(a, b) and max(-a, -b) to linear equality");
    } else {
      lin_max2_map.emplace(pos_pair, c);
    }
  }
  return kOk;
}

namespace {

// Compares two canonicalized constraints for equality while ignoring `name`,
// and optionally ignoring enforcement literals, linear domains, or expression
// targets (matching `FindDuplicateConstraints`).
bool AreConstraintsEqualForDuplicateDetection(
    const ConstraintProto& ct_a, const ConstraintProto& ct_b,
    bool ignore_enforcement, bool ignore_linear_domain,
    bool ignore_target_of_expression) {
  if (ct_a.constraint_case() != ct_b.constraint_case()) return false;
  if (!ignore_enforcement) {
    if (absl::MakeSpan(ct_a.enforcement_literal()) !=
        absl::MakeSpan(ct_b.enforcement_literal())) {
      return false;
    }
  }
  const auto compare_linear_argument = [ignore_target_of_expression](
                                           const LinearArgumentProto& a,
                                           const LinearArgumentProto& b) {
    if (!ignore_target_of_expression) {
      if (!LinearExpressionProtosAreExactlyEqual(a.target(), b.target())) {
        return false;
      }
    }
    if (a.exprs().size() != b.exprs().size()) return false;
    for (int i = 0; i < a.exprs().size(); ++i) {
      if (!LinearExpressionProtosAreExactlyEqual(a.exprs(i), b.exprs(i))) {
        return false;
      }
    }
    return true;
  };
  switch (ct_a.constraint_case()) {
    case ConstraintProto::kLinear:
      // We ignore domain for linear constraint when requested, because if the
      // rest of the constraint is the same we can just intersect them.
      if (!ignore_linear_domain && absl::MakeSpan(ct_a.linear().domain()) !=
                                       absl::MakeSpan(ct_b.linear().domain())) {
        return false;
      }
      return absl::MakeSpan(ct_a.linear().vars()) ==
                 absl::MakeSpan(ct_b.linear().vars()) &&
             absl::MakeSpan(ct_a.linear().coeffs()) ==
                 absl::MakeSpan(ct_b.linear().coeffs());
    case ConstraintProto::kBoolAnd:
      return absl::MakeSpan(ct_a.bool_and().literals()) ==
             absl::MakeSpan(ct_b.bool_and().literals());
    case ConstraintProto::kBoolOr:
      return absl::MakeSpan(ct_a.bool_or().literals()) ==
             absl::MakeSpan(ct_b.bool_or().literals());
    case ConstraintProto::kAtMostOne:
      return absl::MakeSpan(ct_a.at_most_one().literals()) ==
             absl::MakeSpan(ct_b.at_most_one().literals());
    case ConstraintProto::kExactlyOne:
      return absl::MakeSpan(ct_a.exactly_one().literals()) ==
             absl::MakeSpan(ct_b.exactly_one().literals());
    case ConstraintProto::kBoolXor:
      return absl::MakeSpan(ct_a.bool_xor().literals()) ==
             absl::MakeSpan(ct_b.bool_xor().literals());
    case ConstraintProto::kInterval:
      return LinearExpressionProtosAreExactlyEqual(ct_a.interval().start(),
                                                   ct_b.interval().start()) &&
             LinearExpressionProtosAreExactlyEqual(ct_a.interval().size(),
                                                   ct_b.interval().size()) &&
             LinearExpressionProtosAreExactlyEqual(ct_a.interval().end(),
                                                   ct_b.interval().end());
    case ConstraintProto::kIntProd:
      return compare_linear_argument(ct_a.int_prod(), ct_b.int_prod());
    case ConstraintProto::kLinMax:
      return compare_linear_argument(ct_a.lin_max(), ct_b.lin_max());
    case ConstraintProto::kIntDiv:
      return compare_linear_argument(ct_a.int_div(), ct_b.int_div());
    case ConstraintProto::kIntMod:
      return compare_linear_argument(ct_a.int_mod(), ct_b.int_mod());
    case ConstraintProto::kAllDiff:
      if (ct_a.all_diff().exprs_size() != ct_b.all_diff().exprs_size()) {
        return false;
      }
      for (int i = 0; i < ct_a.all_diff().exprs_size(); ++i) {
        if (!LinearExpressionProtosAreExactlyEqual(ct_a.all_diff().exprs(i),
                                                   ct_b.all_diff().exprs(i))) {
          return false;
        }
      }
      return true;
    default: {
      // Slow (hopefully comparably rare) path.
      ConstraintProto copy_a = ct_a;
      ConstraintProto copy_b = ct_b;
      copy_a.clear_name();
      copy_b.clear_name();
      if (ignore_enforcement) {
        copy_a.mutable_enforcement_literal()->Clear();
        copy_b.mutable_enforcement_literal()->Clear();
      }
      return copy_a.SerializeAsString() == copy_b.SerializeAsString();
    }
  }
}

bool AreEqualIgnoringEnforcement(const ConstraintProto& ct_a,
                                 const ConstraintProto& ct_b) {
  return AreConstraintsEqualForDuplicateDetection(
      ct_a, ct_b, /*ignore_enforcement=*/true, /*ignore_linear_domain=*/false,
      /*ignore_target_of_expression=*/false);
}

}  // namespace

FeasibilityStatus
CpModelPresolver::DetectDuplicateConstraintsWithDifferentEnforcements(
    const CpModelMapping* mapping, BinaryImplicationGraph* implication_graph,
    Trail* trail) {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // We need the objective written for this.
  if (context_->WorkingModel().has_objective()) {
    if (context_->CanonicalizeObjective().unsat()) return kUnsat;
    context_->WriteObjectiveToProto();
  }

  absl::flat_hash_set<Literal> enforcement_vars;
  std::vector<std::pair<Literal, Literal>> implications_used;
  // TODO(user): We can also do similar stuff to linear constraint that just
  // differ at a singleton variable. Or that are equalities. Like if expr + X =
  // cte and expr + Y = other_cte, we can see that X is in affine relation with
  // Y.
  const std::vector<std::pair<int, int>> duplicates_without_enforcement =
      FindDuplicateConstraints(context_->WorkingModel(),
                               /*ignore_enforcement=*/true,
                               /*ignore_linear_domain=*/false,
                               /*ignore_target_of_expression=*/false,
                               time_limit_);
  logger.AddCounter("without_enforcements",
                    duplicates_without_enforcement.size());
  for (const auto& [dup, rep] : duplicates_without_enforcement) {
    if (logger.WorkLimitIsReached()) break;
    const ConstraintProto& dup_ct = context_->Constraint(dup);
    const ConstraintProto& rep_ct = context_->Constraint(rep);

    if (dup_ct.constraint_case() == ConstraintProto::kInterval) {
      context_->UpdateRuleStats(
          "TODO interval: same interval with different enforcement?");
      continue;
    }

    // Constraints are canonical at loop entry, and CanonicalizeConstraint() is
    // a no-op (with a ConstraintIsCanonical() DCHECK) while nothing is dirty,
    // but earlier iterations of this loop can fix literals, merge equivalent
    // Booleans, or clear enforcement on a unary linear constraint.
    if (context_->CanonicalizeConstraint(dup).unsat()) return kUnsat;
    if (context_->CanonicalizeConstraint(rep).unsat()) return kUnsat;

    // Skip this pair if one of the constraints was removed, or if an earlier
    // transformation in this loop rewrote one of them (e.g., turning an
    // infeasible constraint into a bool_or) so they are no longer duplicates.
    if (rep_ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET ||
        dup_ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET ||
        !AreEqualIgnoringEnforcement(dup_ct, rep_ct)) {
      continue;
    }

    // If one of them has no enforcement, then the other can be ignored.
    // We always keep rep, but clear its enforcement if any.
    if (dup_ct.enforcement_literal().empty() ||
        rep_ct.enforcement_literal().empty()) {
      context_->UpdateRuleStats("duplicate: removed enforced constraint");
      context_->SetEnforcementLiterals(rep, {});
      context_->ClearConstraint(dup);
      continue;
    }

    const int a = rep_ct.enforcement_literal(0);
    const int b = dup_ct.enforcement_literal(0);

    if (a == NegatedRef(b) && rep_ct.enforcement_literal().size() == 1 &&
        dup_ct.enforcement_literal().size() == 1) {
      context_->UpdateRuleStats(
          "duplicate: both with enforcement and its negation");
      context_->SetEnforcementLiterals(rep, {});
      context_->ClearConstraint(dup);
      continue;
    }

    // Special case. This looks specific but users might reify with a cost
    // a duplicate constraint. In this case, no need to have two variables,
    // we can make them equal by duality argument.
    //
    // TODO(user): Deal with more general situation? Note that we already
    // do something similar in dual_bound_strengthening.Strengthen() were we
    // are more general as we just require an unique blocking constraint rather
    // than a singleton variable.
    //
    // But we could detect that "a <=> constraint" and "b <=> constraint", then
    // we can also add the equality. Alternatively, we can just introduce a new
    // variable and merge all duplicate constraint into 1 + bunch of boolean
    // constraints liking enforcements.
    if (context_->VariableWithCostIsUniqueAndRemovable(a) &&
        context_->VariableWithCostIsUniqueAndRemovable(b)) {
      // Both these cases should be presolved before, but it is easy to deal
      // with if we encounter them here in some corner cases. And the code after
      // 'continue' uses this, in particular to update the hint.
      bool skip = false;
      if (RefIsPositive(a) == (context_->ObjectiveCoeff(PositiveRef(a)) > 0)) {
        context_->UpdateRuleStats("duplicate: dual fixing enforcement");
        if (context_->SetLiteralToFalse(a).unsat()) return kUnsat;
        skip = true;
      }
      if (RefIsPositive(b) == (context_->ObjectiveCoeff(PositiveRef(b)) > 0)) {
        context_->UpdateRuleStats("duplicate: dual fixing enforcement");
        if (context_->SetLiteralToFalse(b).unsat()) return kUnsat;
        skip = true;
      }
      if (skip) continue;

      // If there are more than one enforcement literal, then the Booleans
      // are not necessarily equivalent: if a constraint is disabled by other
      // literal, we don't want to put a or b at 1 and pay an extra cost.
      //
      // TODO(user): If a is alone, then b==1 can imply a == 1.
      // We can also replace [(b, others) => constraint] with (b, others) <=> a.
      //
      // TODO(user): If the other enforcements are the same, we can also add
      // the equivalence and remove the duplicate constraint.
      if (rep_ct.enforcement_literal().size() > 1 ||
          dup_ct.enforcement_literal().size() > 1) {
        context_->UpdateRuleStats(
            "TODO duplicate: identical constraint with unique enforcement "
            "cost");
        continue;
      }

      // Sign is correct, i.e. ignoring the constraint is expensive.
      // The two enforcement can be made equivalent.
      context_->UpdateRuleStats("duplicate: dual equivalence of enforcement");
      // If `a` and `b` hints are different then the whole hint satisfies
      // the enforced constraint. We can thus change them to true (this cannot
      // increase the objective value thanks to the `skip` test above -- the
      // objective domain is non-constraining, but this only guarantees that
      // singleton variables can freely *decrease* the objective).
      solution_crush_.UpdateLiteralsToFalseIfDifferent(NegatedRef(a),
                                                       NegatedRef(b));
      if (context_->StoreBooleanEqualityRelation(a, b).unsat()) return kUnsat;

      // We can also remove duplicate constraint now. It will be done later but
      // it seems more efficient to just do it now.
      if (dup_ct.enforcement_literal().size() == 1 &&
          rep_ct.enforcement_literal().size() == 1) {
        context_->ClearConstraint(dup);
        continue;
      }
    }

    // Check if the enforcement of one constraint implies the ones of the other.
    if (implication_graph != nullptr && mapping != nullptr &&
        trail != nullptr) {
      for (int i = 0; i < 2; i++) {
        // When A and B only differ on their enforcement literals and the
        // enforcements of constraint A imply the enforcements of constraint
        // B, then constraint A is redundant and we can remove it.
        const int c_a = i == 0 ? dup : rep;
        const int c_b = i == 0 ? rep : dup;
        const auto& ct_a = context_->Constraint(c_a);
        const auto& ct_b = context_->Constraint(c_b);

        enforcement_vars.clear();
        implications_used.clear();
        for (const int proto_lit : ct_b.enforcement_literal()) {
          const Literal lit = mapping->Literal(proto_lit);
          DCHECK(!trail->Assignment().LiteralIsAssigned(lit));
          enforcement_vars.insert(lit);
        }
        {
          DeterministicTimer<{.scale = 1.2e-08, .offset = 1.5e-06}> timer(
              time_limit_);
          uint64_t work_done = 0;
          for (const int proto_lit : ct_a.enforcement_literal()) {
            const Literal lit = mapping->Literal(proto_lit);
            DCHECK(!trail->Assignment().LiteralIsAssigned(lit));
            absl::Span<const Literal> implied =
                implication_graph->DirectImplications(lit);
            work_done += implied.size();
            for (const Literal implication_lit : implied) {
              auto extracted = enforcement_vars.extract(implication_lit);
              if (!extracted.empty() && lit != implication_lit) {
                implications_used.push_back({lit, implication_lit});
              }
            }
          }
          timer.Advance(work_done);
        }
        if (enforcement_vars.empty()) {
          // Tricky: Because we keep track of literal <=> var == value, we
          // cannot easily simplify linear1 here. This is because a scenario
          // like this can happen:
          //
          // We have registered the fact that a <=> X=1 because we saw two
          // constraints a => X=1 and not(a) => X!= 1
          //
          // Now, we are here and we have:
          // a => X=1, b => X=1, a => b
          // So we rewrite this as
          // a => b, b => X=1
          //
          // But later, the PresolveLinearOfSizeOne() see
          // b => X=1 and just rewrite this as b => a since (a <=> X=1).
          // This is wrong because the constraint "b => X=1" is needed for the
          // equivalence (a <=> X=1), but we lost that fact.
          //
          // NOTE(user): In the scenario above we can see that a <=> b, and if
          // we know that fact, then the transformation is correctly handled.
          // The bug was triggered when the Probing finished early due to time
          // limit and we never detected that equivalence.
          //
          // TODO(user): Try to find a cleaner way to handle this. We could
          // query our HasVarValueEncoding() directly here and directly detect a
          // <=> b. However we also need to figure the case of
          // half-implications.
          {
            if (ct_a.constraint_case() == ConstraintProto::kLinear &&
                ct_a.linear().vars().size() == 1 &&
                ct_a.enforcement_literal().size() == 1) {
              const int var = ct_a.linear().vars(0);
              const Domain var_domain = context_->DomainOf(var);
              const Domain rhs =
                  ReadDomainFromProto(ct_a.linear())
                      .InverseMultiplicationBy(ct_a.linear().coeffs(0))
                      .IntersectionWith(var_domain);

              // IsFixed() do not work on empty domain.
              //
              // Note that in the two cases below both constraints are modified,
              // so we must not look at them again for i = 1 (this could swap
              // and clear the clause created by MarkConstraintAsFalse(rep)).
              if (rhs.IsEmpty()) {
                if (constraint_presolver_
                        ->MarkConstraintAsFalse(rep,
                                                "duplicate: linear1 infeasible")
                        .unsat() ||
                    constraint_presolver_
                        ->MarkConstraintAsFalse(dup,
                                                "duplicate: linear1 infeasible")
                        .unsat()) {
                  return kUnsat;
                }
                break;
              }
              if (rhs == var_domain) {
                context_->UpdateRuleStats("duplicate: linear1 always true");
                context_->ClearConstraint(rep);
                context_->ClearConstraint(dup);
                break;
              }

              // We skip if it is a var == value or var != value constraint.
              if (rhs.IsFixed() ||
                  rhs.Complement().IntersectionWith(var_domain).IsFixed()) {
                context_->UpdateRuleStats(
                    "TODO duplicate: skipped identical encoding constraints");
                continue;
              }
            }
          }

          context_->UpdateRuleStats(
              "duplicate: identical constraint with implied enforcements");
          if (c_a == rep) {
            // We don't want to remove the representative element of the
            // duplicates detection, so swap the constraints before clearing
            // dup.
            context_->SwapConstraints(rep, dup);
          }
          context_->ClearConstraint(dup);
          // Subtle point: we need to add the implications we used back to the
          // graph. This is because in some cases the implications are only true
          // in the presence of the "duplicated" constraints.
          for (const auto& [a, b] : implications_used) {
            const int proto_lit_a = mapping->GetProtoLiteralFromLiteral(a);
            const int proto_lit_b = mapping->GetProtoLiteralFromLiteral(b);
            context_->AddImplication(proto_lit_a, proto_lit_b);
          }
          break;
        }
      }
    }
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::DetectDifferentVariables() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // Try to find identical linear constraint with incompatible domains.
  // This works really well on neos16.mps.gz where we have
  // a <=> x <= y
  // b <=> x >= y
  // and a => not(b),
  // Because of this presolve, we detect that not(a) => b and thus that a and
  // not(b) are equivalent. We can thus simplify the problem to just
  // a => x < y
  // not(a) => x > y
  std::vector<std::pair<uint64_t, int>> hashes;
  SimpleDuplicateImplicationDetector implications;
  const int num_constraints = context_->NumConstraints();
  {
    DeterministicTimer2<{
        .scale1 = 7.3e-09, .scale2 = 1.8e-07, .offset = 2.4e-06}>
        timer(time_limit_);
    uint64_t work2 = 0;
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = context_->Constraint(c);
      if (ct.enforcement_literal().empty() &&
          ct.constraint_case() == ConstraintProto::kAtMostOne) {
        work2 += ct.at_most_one().literals().size();
        implications.AddAtMostOneImplicationsIfNotTooBig(
            ct.at_most_one().literals());
        continue;
      }
      if (ct.enforcement_literal().empty() &&
          ct.constraint_case() == ConstraintProto::kExactlyOne) {
        work2 += ct.exactly_one().literals().size();
        implications.AddAtMostOneImplicationsIfNotTooBig(
            ct.exactly_one().literals());
        continue;
      }
      if (ct.enforcement_literal().size() == 1 &&
          ct.constraint_case() == ConstraintProto::kBoolAnd) {
        work2 += ct.bool_and().literals().size();
        for (const int ref : ct.bool_and().literals()) {
          implications.AddImplication(ct.enforcement_literal(0), ref);
        }
      }

      if (ct.constraint_case() != ConstraintProto::kLinear) continue;
      if (ct.linear().vars().size() == 1) continue;

      // TODO(user): Handle this case?
      if (ct.enforcement_literal().size() > 1) continue;

      work2 += ct.linear().vars().size();
      uint64_t hash = kDefaultFingerprintSeed;
      hash = FingerprintRepeatedField(ct.linear().vars(), hash);
      hash = FingerprintRepeatedField(ct.linear().coeffs(), hash);
      hashes.push_back({hash, c});
    }
    {
      const uint64_t n = hashes.size();
      work2 += n * absl::bit_width(n);
      std::sort(hashes.begin(), hashes.end());
    }
    for (int next, start = 0; start < hashes.size(); start = next) {
      next = start + 1;
      while (next < hashes.size() &&
             hashes[next].first == hashes[start].first) {
        ++next;
      }
      absl::Span<const std::pair<uint64_t, int>> range(&hashes[start],
                                                       next - start);
      if (range.size() <= 1) continue;
      if (range.size() > 10) continue;

      for (int i = 0; i < range.size(); ++i) {
        const ConstraintProto& ct1 = context_->Constraint(range[i].second);
        const int num_terms = ct1.linear().vars().size();
        for (int j = i + 1; j < range.size(); ++j) {
          const ConstraintProto& ct2 = context_->Constraint(range[j].second);
          work2 += num_terms;
          if (ct2.linear().vars().size() != num_terms) continue;
          if (!ReadDomainFromProto(ct1.linear())
                   .IntersectionWith(ReadDomainFromProto(ct2.linear()))
                   .IsEmpty()) {
            continue;
          }
          if (absl::MakeSpan(ct1.linear().vars().data(), num_terms) !=
              absl::MakeSpan(ct2.linear().vars().data(), num_terms)) {
            continue;
          }
          if (absl::MakeSpan(ct1.linear().coeffs().data(), num_terms) !=
              absl::MakeSpan(ct2.linear().coeffs().data(), num_terms)) {
            continue;
          }

          if (ct1.enforcement_literal().empty() &&
              ct2.enforcement_literal().empty()) {
            return context_->NotifyUnsat("two incompatible linear constraint");
          }
          if (ct1.enforcement_literal().empty()) {
            context_->UpdateRuleStats(
                "incompatible linear: set enforcement to false");
            if (context_->SetLiteralToFalse(ct2.enforcement_literal(0))
                    .unsat()) {
              return kUnsat;
            }
            continue;
          }
          if (ct2.enforcement_literal().empty()) {
            context_->UpdateRuleStats(
                "incompatible linear: set enforcement to false");
            if (context_->SetLiteralToFalse(ct1.enforcement_literal(0))
                    .unsat()) {
              return kUnsat;
            }
            continue;
          }

          const int lit1 = ct1.enforcement_literal(0);
          const int lit2 = ct2.enforcement_literal(0);

          // We really do not want to add already existing implication.
          if (lit1 != NegatedRef(lit2) &&
              !implications.ContainsClause2(NegatedRef(lit1),
                                            NegatedRef(lit2))) {
            context_->UpdateRuleStats("incompatible linear: add implication");
            context_->AddImplication(lit1, NegatedRef(lit2));
          }
        }
      }
    }
    timer.Advance(num_constraints, work2);
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::DetectDominatedLinearConstraints() {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // Because we only deal with linear constraints and we want to ignore the
  // enforcement part, we reuse the variable list in the inclusion detector.
  class Storage {
   public:
    explicit Storage(CpModelProto const* proto) : proto_(*proto) {}
    int size() const { return static_cast<int>(proto_.constraints().size()); }
    absl::Span<const int> operator[](int c) const {
      return absl::MakeSpan(proto_.constraints(c).linear().vars());
    }

   private:
    const CpModelProto& proto_;
  };
  Storage storage(&context_->WorkingModel());
  InclusionDetector detector(storage, time_limit_);
  detector.SetWorkLimit(context_->params().presolve_inclusion_work_limit());

  int num_redundant = 0;

  // Cache the linear expression domain.
  // TODO(user): maybe we should store this instead of recomputing it.
  absl::flat_hash_map<int, Domain> cached_expr_domain;

  const int num_constraints = context_->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;

    // We only look at long enforced constraint to avoid all the linear of size
    // one or two which can be numerous.
    if (!ct.enforcement_literal().empty()) {
      if (ct.linear().vars().size() < 3) continue;
    }

    detector.AddPotentialSet(c);

    const auto [min_activity, max_activity] =
        context_->ComputeMinMaxActivity(ct.linear());
    cached_expr_domain[c] = Domain(min_activity, max_activity);
  }

  int64_t num_inclusions = 0;
  bool unsat = false;
  absl::flat_hash_map<int, int64_t> coeff_map;
  detector.DetectInclusions([&](int subset_c, int superset_c) {
    ++num_inclusions;

    // Store the coeff of the subset linear constraint in a map.
    const ConstraintProto& subset_ct = context_->Constraint(subset_c);
    const LinearConstraintProto& subset_lin = subset_ct.linear();
    coeff_map.clear();
    detector.IncreaseWorkDone(subset_lin.vars().size());
    for (int i = 0; i < subset_lin.vars().size(); ++i) {
      coeff_map[subset_lin.vars(i)] += subset_lin.coeffs(i);
    }

    // We have a perfect match if 'factor_a * subset == factor_b * superset' on
    // the common positions. Note that assuming subset has been gcd reduced,
    // there is not point considering factor_b != 1.
    bool perfect_match = true;

    // Find interesting factor of the subset that cancels terms of the superset.
    int64_t factor = 0;
    int64_t min_pos_factor = kint64max;
    int64_t max_neg_factor = kint64min;

    // Let's compute the implied domain of the linear expression
    // "superset - subset". Note that we actually do not need exact inclusion
    // for this algorithm to work, but it is a heuristic to not try it with
    // all pairs of constraints.
    const ConstraintProto& superset_ct = context_->Constraint(superset_c);
    const LinearConstraintProto& superset_lin = superset_ct.linear();
    int64_t diff_min_activity = 0;
    int64_t diff_max_activity = 0;
    detector.IncreaseWorkDone(superset_lin.vars().size());
    for (int i = 0; i < superset_lin.vars().size(); ++i) {
      const int var = superset_lin.vars(i);
      int64_t coeff = superset_lin.coeffs(i);
      const auto it = coeff_map.find(var);

      if (it != coeff_map.end()) {
        const int64_t subset_coeff = it->second;

        const int64_t div = coeff / subset_coeff;
        if (div > 0) {
          min_pos_factor = std::min(div, min_pos_factor);
        } else {
          max_neg_factor = std::max(div, max_neg_factor);
        }

        if (perfect_match) {
          if (coeff % subset_coeff == 0) {
            if (factor == 0) {
              // Note that factor can be negative.
              factor = div;
            } else if (factor != div) {
              perfect_match = false;
            }
          } else {
            perfect_match = false;
          }
        }

        // TODO(user): compute the factor first in case it is != 1 ?
        coeff -= subset_coeff;
      }
      if (coeff == 0) continue;
      context_->CappedUpdateMinMaxActivity(var, coeff, &diff_min_activity,
                                           &diff_max_activity);
    }

    const Domain diff_domain(diff_min_activity, diff_max_activity);
    const Domain subset_rhs = ReadDomainFromProto(subset_lin);
    const Domain superset_rhs = ReadDomainFromProto(superset_lin);

    // Case 1: superset is redundant.
    // We process this one first as it let us remove the longest constraint.
    {
      const Domain implied_superset_domain =
          subset_rhs.AdditionWith(diff_domain)
              .IntersectionWith(cached_expr_domain[superset_c]);
      if (implied_superset_domain.IsIncludedIn(superset_rhs) &&
          std::includes(superset_ct.enforcement_literal().begin(),
                        superset_ct.enforcement_literal().end(),
                        subset_ct.enforcement_literal().begin(),
                        subset_ct.enforcement_literal().end())) {
        context_->UpdateRuleStats(absl::StrCat(
            "linear inclusion: redundant containing constraint",
            subset_ct.enforcement_literal().empty() ? ""
                                                    : " (with enforcement)"));
        context_->ClearConstraint(superset_c);
        ++num_redundant;
        detector.StopProcessingCurrentSuperset();
        return;
      }
    }

    // Case 2: subset is redundant.
    {
      const Domain implied_subset_domain =
          superset_rhs.AdditionWith(diff_domain.Negation())
              .IntersectionWith(cached_expr_domain[subset_c]);
      if (implied_subset_domain.IsIncludedIn(subset_rhs) &&
          std::includes(subset_ct.enforcement_literal().begin(),
                        subset_ct.enforcement_literal().end(),
                        superset_ct.enforcement_literal().begin(),
                        superset_ct.enforcement_literal().end())) {
        context_->UpdateRuleStats(absl::StrCat(
            "linear inclusion: redundant included constraint",
            superset_ct.enforcement_literal().empty() ? ""
                                                      : " (with enforcement)"));
        context_->ClearConstraint(subset_c);
        ++num_redundant;
        detector.StopProcessingCurrentSubset();
        return;
      }
    }

    // If the subset is an equality, and we can add a factor of it to the
    // superset so that the activity range is guaranteed to be tighter, we
    // always do it. This should both sparsify the problem but also lead to
    // tighter propagation.
    if (subset_rhs.IsFixed() && subset_ct.enforcement_literal().empty()) {
      const int64_t best_factor =
          max_neg_factor > -min_pos_factor ? max_neg_factor : min_pos_factor;

      // Compute the activity range before and after. Because our pos/neg factor
      // are the smallest possible, if one is undefined then we are guaranteed
      // to be tighter, and do not need to compute this.
      //
      // TODO(user): can we compute the best factor that makes this as tight as
      // possible instead? that looks doable.
      bool is_tigher = true;
      if (min_pos_factor != kint64max && max_neg_factor != kint64min) {
        int64_t min_before = 0;
        int64_t max_before = 0;
        int64_t min_after = CapProd(best_factor, subset_rhs.FixedValue());
        int64_t max_after = min_after;
        detector.IncreaseWorkDone(superset_lin.vars().size());
        for (int i = 0; i < superset_lin.vars().size(); ++i) {
          const int var = superset_lin.vars(i);
          const auto it = coeff_map.find(var);
          if (it == coeff_map.end()) continue;

          const int64_t coeff_before = superset_lin.coeffs(i);
          int64_t prod = 0;
          int64_t coeff_after = coeff_before;
          if (MulIntoOverflow(best_factor, it->second, &prod) ||
              AddIntoOverflow(-prod, &coeff_after) ||
              AtMinOrMaxInt64(coeff_after)) {
            is_tigher = false;
            break;
          }
          context_->CappedUpdateMinMaxActivity(var, coeff_before, &min_before,
                                               &max_before);
          context_->CappedUpdateMinMaxActivity(var, coeff_after, &min_after,
                                               &max_after);
        }
        is_tigher =
            is_tigher && min_after >= min_before && max_after <= max_before;
      }
      if (is_tigher && !AtMinOrMaxInt64(best_factor) && best_factor != 0) {
        detector.IncreaseWorkDone(superset_lin.vars().size());
        ConstraintProto candidate = superset_ct;
        if (AddLinearConstraintMultiple(-best_factor, subset_ct, &candidate) &&
            !context_->PossibleIntegerOverflow(candidate.linear().vars(),
                                               candidate.linear().coeffs())) {
          context_->UpdateRuleStats("linear inclusion: sparsify superset");
          context_->ReplaceConstraint(superset_c, candidate);
          ++num_redundant;
          detector.StopProcessingCurrentSuperset();
          return;
        }
      }
    }

    // We do a bit more if we have an exact match and factor * subset is exactly
    // a subpart of the superset constraint.
    if (perfect_match && subset_ct.enforcement_literal().empty() &&
        superset_ct.enforcement_literal().empty() && !AtMinOrMaxInt64(factor)) {
      CHECK_NE(factor, 0);

      bool exact = false;
      const Domain scaled_subset_rhs =
          subset_rhs.MultiplicationBy(-factor, &exact);
      Domain new_rhs;
      if (!exact ||
          !SafeAddDomains(superset_rhs, scaled_subset_rhs, &new_rhs)) {
        return;
      }

      // Propagate domain on the superset - subset variables.
      // TODO(user): We can probably still do that if the inclusion is not
      // perfect.
      DCHECK(temp_ct_.enforcement_literal().empty());
      auto* mutable_linear = temp_ct_.mutable_linear();
      mutable_linear->Clear();
      detector.IncreaseWorkDone(superset_lin.vars().size());
      for (int i = 0; i < superset_lin.vars().size(); ++i) {
        const int var = superset_lin.vars(i);
        const int64_t coeff = superset_lin.coeffs(i);
        const auto it = coeff_map.find(var);
        if (it != coeff_map.end()) continue;
        mutable_linear->add_vars(var);
        mutable_linear->add_coeffs(coeff);
      }
      FillDomainInProto(new_rhs, mutable_linear);
      if (constraint_presolver_->PropagateDomainsInLinear(&temp_ct_).unsat()) {
        unsat = true;
        detector.Stop();
        return;
      }

      if (superset_rhs.IsFixed()) {
        if (subset_lin.vars().size() + 1 == superset_lin.vars().size()) {
          // Because we propagated the equation on the singleton variable above,
          // and we have an equality, the subset is redundant!
          context_->UpdateRuleStats(
              "linear inclusion: subset + singleton is equality");
          context_->ClearConstraint(subset_c);
          ++num_redundant;
          detector.StopProcessingCurrentSubset();
          return;
        }

        // This one could make sense if subset is large vs superset.
        context_->UpdateRuleStats(
            "TODO linear inclusion: superset is equality");
      }
    }
  });
  if (unsat) return kUnsat;

  logger.AddCounter("relevant_constraints", detector.num_potential_supersets());
  logger.AddCounter("num_inclusions", num_inclusions);
  logger.AddCounter("num_redundant", num_redundant);
  return kOk;
}

namespace {

// A variable of C that also appears in the knapsack D, and whose move from its
// C-optimal bound toward its other bound reduces the knapsack activity by
// `knapsack_coeff` per unit while reducing the activity of C by `c_coeff` per
// unit. Both magnitudes are positive.
struct KnapsackReductionCandidate {
  int64_t c_coeff;
  int64_t knapsack_coeff;
  int64_t range;  // ub - lb of the variable, > 0.
};

struct KnapsackCTerm {
  int64_t coeff = 0;
  int64_t range = 0;  // ub - lb of the variable.
};

// Returns an upper bound on the maximum of
//   sum_{(var, a) in var_to_c_term} c_sign * a * var
// subject to the variable domains and to the extra knapsack constraint
//   sum_i knapsack_sign * knapsack.coeffs(i) * knapsack.vars(i) <= rhs.
// where c_sign and knapsack_sign are 1 or -1.
//
// `free_max_activity` must be the maximum activity of c_sign * c_terms under
// the variable domains only, and `knapsack_min_activity` must be the minimum
// activity of `knapsack_sign * knapsack` under the variable domains only, with
// `knapsack_min_activity <= rhs`. We start from the point achieving
// `free_max_activity`, with the variables of the knapsack not in C at the value
// minimizing the knapsack activity. If the knapsack is violated by `excess`, we
// repair it greedily by moving the variables with the smallest ratio |a| / |b|
// (cost in C activity per unit of knapsack reduction), which solves the
// continuous relaxation of the knapsack exactly and is thus a valid bound for
// the integer problem.
int64_t MaxActivityUnderKnapsack(
    absl::Span<const KnapsackCTerm> var_to_c_term, int64_t c_sign,
    int64_t free_max_activity, const LinearConstraintProto& knapsack,
    int64_t knapsack_sign, int64_t knapsack_min_activity, int64_t rhs,
    std::vector<KnapsackReductionCandidate>* candidates) {
  DCHECK(c_sign == 1 || c_sign == -1);
  DCHECK(knapsack_sign == 1 || knapsack_sign == -1);
  DCHECK_LE(knapsack_min_activity, rhs);
  candidates->clear();

  // By CP-SAT's overflow preconditions, every constraint's activity and
  // activity range fit in int64_t without overflow.
  int64_t knapsack_activity = knapsack_min_activity;
  int64_t coeff_or = 0;
  const int num_terms = knapsack.vars().size();
  for (int i = 0; i < num_terms; ++i) {
    const KnapsackCTerm c_term = var_to_c_term[knapsack.vars(i)];
    if (c_term.coeff == 0 || c_term.range == 0) continue;
    const int64_t a = c_sign * c_term.coeff;
    const int64_t b = knapsack_sign * knapsack.coeffs(i);
    if ((a > 0) != (b > 0)) continue;

    const int64_t abs_a = std::abs(a);
    const int64_t abs_b = std::abs(b);
    coeff_or |= abs_a | abs_b;
    knapsack_activity += abs_b * c_term.range;
    candidates->push_back({abs_a, abs_b, c_term.range});
  }
  if (knapsack_activity <= rhs) return free_max_activity;
  int64_t excess = knapsack_activity - rhs;

  // Greedy by increasing |a| / |b|. Cross-constraint products can exceed
  // int64_t only when some coefficient is >= 2^31.
  if (coeff_or < (int64_t{1} << 31)) {
    std::sort(candidates->begin(), candidates->end(),
              [](const KnapsackReductionCandidate& x,
                 const KnapsackReductionCandidate& y) {
                return x.c_coeff * y.knapsack_coeff <
                       y.c_coeff * x.knapsack_coeff;
              });
  } else {
    std::sort(candidates->begin(), candidates->end(),
              [](const KnapsackReductionCandidate& x,
                 const KnapsackReductionCandidate& y) {
                return absl::int128(x.c_coeff) * y.knapsack_coeff <
                       absl::int128(y.c_coeff) * x.knapsack_coeff;
              });
  }
  int64_t loss = 0;
  for (const KnapsackReductionCandidate& cand : *candidates) {
    const int64_t capacity = cand.knapsack_coeff * cand.range;
    if (capacity <= excess) {
      loss += cand.c_coeff * cand.range;
      excess -= capacity;
      if (excess == 0) break;
    } else {
      // Partial move. We round down the loss to stay on the safe side.
      // Use int128 for the cross-constraint product excess * c_coeff; the
      // quotient is bounded by cand.c_coeff * cand.range and fits in int64_t.
      loss += static_cast<int64_t>(absl::int128(excess) * cand.c_coeff /
                                   cand.knapsack_coeff);
      break;
    }
  }
  return free_max_activity - loss;
}

}  // namespace

FeasibilityStatus CpModelPresolver::DetectLinearRedundantUnderKnapsack() {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);
  DeterministicTimer2<{.scale1 = 6.6e-08, .scale2 = 0.0e+00, .offset = 8.9e-08}>
      timer(time_limit_);

  const int64_t work_limit = context_->params().presolve_inclusion_work_limit();
  int64_t work_done = 0;
  int num_redundant = 0;
  int num_tighter = 0;

  // We only consider as knapsack the linear constraints that are always
  // enforced, with at least this many terms (small constraints are unlikely to
  // bound much and would be numerous).
  constexpr int kMinKnapsackSize = 3;

  std::vector<KnapsackCTerm> var_to_c_term;
  // Lazily cached (min_activity, max_activity) per knapsack; min > max marks
  // uncomputed entries.
  std::vector<std::pair<int64_t, int64_t>> knapsack_min_max;
  std::vector<KnapsackReductionCandidate> candidates;
  std::vector<int> knapsack_indices;
  const int num_constraints = context_->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    if (work_done > work_limit) break;
    if (time_limit_->LimitReached()) break;

    const ConstraintProto& ct = context_->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const LinearConstraintProto& lin = ct.linear();
    const int num_terms = lin.vars().size();
    if (num_terms < 2) continue;

    const auto [min_activity, max_activity] =
        context_->ComputeMinMaxActivity(lin);
    work_done += num_terms;
    if (min_activity > max_activity ||
        min_activity == std::numeric_limits<int64_t>::min() ||
        max_activity == std::numeric_limits<int64_t>::max()) {
      continue;
    }

    const Domain rhs = ReadDomainFromProto(lin).IntersectionWith(
        Domain(min_activity, max_activity));
    if (rhs.IsEmpty()) continue;

    // If the constraint is already trivially true, other rules will deal with
    // it. Note that `rhs` may have holes, so we must check against its first
    // and last intervals rather than just [rhs.Min(), rhs.Max()].
    const bool need_max = max_activity > rhs.front().end;
    const bool need_min = min_activity < rhs.back().start;
    if (!need_max && !need_min) continue;

    // Candidate knapsacks are the linear constraints containing the variable
    // of C with the smallest number of constraints among a few sampled
    // positions. We require a knapsack to contain at least half of the terms
    // of C to be able to bound it significantly.
    knapsack_indices.clear();
    {
      int best_var = -1;
      int best_size = std::numeric_limits<int>::max();
      constexpr int kNumSamples = 5;
      for (int s = 0; s < kNumSamples; ++s) {
        const int i = static_cast<int>(
            (static_cast<int64_t>(s) * (num_terms - 1)) / (kNumSamples - 1));
        const int var = lin.vars(i);
        const int size = context_->VarToConstraints(var).size();
        // A variable only appearing in C cannot lead to a candidate.
        if (size < 2) continue;
        if (size < best_size) {
          best_size = size;
          best_var = var;
        }
      }
      if (best_var == -1) continue;
      // The scan below must be accounted for: on routing models, a 2-term
      // linear can have its best variable in thousands of enforced linears.
      work_done += best_size;
      for (const int d : context_->VarToConstraints(best_var)) {
        if (d < 0 || d == c) continue;
        const ConstraintProto& ct_d = context_->Constraint(d);
        if (ct_d.constraint_case() != ConstraintProto::kLinear) continue;
        if (!ct_d.enforcement_literal().empty()) continue;
        const int d_size = ct_d.linear().vars().size();
        if (d_size < kMinKnapsackSize) continue;
        if (2 * d_size < num_terms) continue;
        knapsack_indices.push_back(d);
      }
    }
    if (knapsack_indices.empty()) continue;

    if (var_to_c_term.empty()) {
      var_to_c_term.resize(context_->NumVariables());
      knapsack_min_max.resize(num_constraints, {1, 0});
    }

    // Note that the order of VarToConstraints() is not deterministic.
    std::sort(knapsack_indices.begin(), knapsack_indices.end());

    for (int i = 0; i < num_terms; ++i) {
      const int var = lin.vars(i);
      var_to_c_term[var] = {lin.coeffs(i),
                            context_->MaxOf(var) - context_->MinOf(var)};
    }

    int64_t new_min = min_activity;
    int64_t new_max = max_activity;
    for (const int d : knapsack_indices) {
      const LinearConstraintProto& knapsack = context_->Constraint(d).linear();
      if (knapsack_min_max[d].first > knapsack_min_max[d].second) {
        knapsack_min_max[d] = context_->ComputeMinMaxActivity(knapsack);
      }
      const auto [k_min, k_max] = knapsack_min_max[d];
      const Domain knapsack_rhs =
          ReadDomainFromProto(knapsack).IntersectionWith(Domain(k_min, k_max));
      if (knapsack_rhs.IsEmpty()) continue;
      work_done += num_terms + knapsack.vars().size();

      // Each tightening side of the knapsack constraint gives a bound.
      for (const int64_t knapsack_sign : {int64_t{1}, int64_t{-1}}) {
        if (knapsack_sign == 1 && knapsack_rhs.Max() == k_max) continue;
        if (knapsack_sign == -1 && knapsack_rhs.Min() == k_min) continue;
        const int64_t k_min_activity = knapsack_sign == 1 ? k_min : -k_max;
        const int64_t bound =
            knapsack_sign == 1 ? knapsack_rhs.Max() : -knapsack_rhs.Min();
        if (need_max && new_max > rhs.front().end) {
          new_max = std::min(
              new_max, MaxActivityUnderKnapsack(
                           var_to_c_term, /*c_sign=*/1, max_activity, knapsack,
                           knapsack_sign, k_min_activity, bound, &candidates));
        }
        if (need_min && new_min < rhs.back().start) {
          new_min = std::max(
              new_min,
              -MaxActivityUnderKnapsack(var_to_c_term, /*c_sign=*/-1,
                                        -min_activity, knapsack, knapsack_sign,
                                        k_min_activity, bound, &candidates));
        }
      }
      if (Domain(new_min, new_max).IsIncludedIn(rhs)) break;
    }

    for (int i = 0; i < num_terms; ++i) {
      var_to_c_term[lin.vars(i)].coeff = 0;
    }

    if (Domain(new_min, new_max).IsIncludedIn(rhs)) {
      context_->UpdateRuleStats("linear: redundant under knapsack");
      context_->ClearConstraint(c);
      ++num_redundant;
    } else if (new_max < max_activity || new_min > min_activity) {
      // TODO(user): we could use the tighter activity bounds to tighten the
      // rhs or the coefficients of the constraint.
      ++num_tighter;
    }
  }

  timer.Advance(work_done, 0);
  logger.AddCounter("num_redundant", num_redundant);
  logger.AddCounter("num_tighter", num_tighter);
  return kOk;
}

namespace {

int64_t FindVarCoeff(int var, const ConstraintProto& ct) {
  const int num_terms = ct.linear().vars().size();
  for (int k = 0; k < num_terms; ++k) {
    if (ct.linear().vars(k) == var) return ct.linear().coeffs(k);
  }
  return 0;
}

int64_t ComputeNonZeroReduction(size_t block_size, size_t common_part_size) {
  // We replace the block by a column of new variable.
  // But we also need to define this new variable.
  return static_cast<int64_t>(block_size * (common_part_size - 1) -
                              common_part_size - 1);
}

// Returns the literals of ct if it is an at_most_one or exactly_one of size > 2
// (size-2 at-most-ones represent binary implications rather than GUBs).
absl::Span<const int> NonTrivialAmoLiterals(
    const ConstraintProto& ct ABSL_ATTRIBUTE_LIFETIME_BOUND) {
  if (ct.constraint_case() == ConstraintProto::kAtMostOne &&
      ct.at_most_one().literals().size() > 2) {
    return ct.at_most_one().literals();
  }
  if (ct.constraint_case() == ConstraintProto::kExactlyOne &&
      ct.exactly_one().literals().size() > 2) {
    return ct.exactly_one().literals();
  }
  return {};
}

// Returns true if replacing common_var_coeff_map in block would hide a
// non-trivial GUB (size > 2 unfixed literals), either because:
// 1. Two GUB variables appear in common_var_coeff_map with different
//    coefficient magnitudes, or
// 2. Another unfixed variable of the GUB appears in a constraint of block with
//    a different non-zero coefficient magnitude.
//
// The work done is proportional to the number of terms in the block
// constraints, plus the size of the GUBs and of the constraint lists of the
// variables in boolean_common_terms, and it is charged to time_limit.
bool BlockHidesNonTrivialGub(
    const PresolveContext& context,
    absl::Span<const std::pair<int, int64_t>> boolean_common_terms,
    const absl::flat_hash_map<int, int64_t>& common_var_coeff_map,
    absl::Span<const std::pair<int, int64_t>> block, TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1e-08}> timer(time_limit);
  uint64_t work_done = 0;
  absl::Cleanup advance_time = [&timer, &work_done]() {
    timer.Advance(work_done);
  };

  absl::flat_hash_set<int> visited_amos;
  std::vector<int> amos;
  for (const auto [var, unused_coeff] : boolean_common_terms) {
    work_done += context.VarToConstraints(var).size();
    for (const int amo_c : context.VarToConstraints(var)) {
      if (amo_c < 0) continue;
      if (NonTrivialAmoLiterals(context.Constraint(amo_c)).empty()) continue;
      if (visited_amos.insert(amo_c).second) amos.push_back(amo_c);
    }
  }
  if (amos.empty()) return false;

  // For each unfixed variable u of a GUB of case 2 that is not in
  // common_var_coeff_map, the only coefficient magnitude it can have in a
  // block constraint of multiple m is |m| * (the common magnitude of the GUB
  // variables in common_var_coeff_map). We store this common magnitude, or -1
  // if u belongs to several such GUBs with different common magnitudes, in
  // which case u cannot appear in any block constraint since the multiples
  // are non-zero.
  absl::flat_hash_map<int, int64_t> outside_var_to_abs_coeff;
  std::vector<int> outside_vars;
  for (const int amo_c : amos) {
    int num_unfixed = 0;
    int64_t common_abs_coeff = 0;
    outside_vars.clear();
    const absl::Span<const int> literals =
        NonTrivialAmoLiterals(context.Constraint(amo_c));
    work_done += literals.size();
    for (const int lit : literals) {
      if (context.IsFixed(lit)) continue;
      ++num_unfixed;
      const int u = PositiveRef(lit);
      const auto it = common_var_coeff_map.find(u);
      if (it == common_var_coeff_map.end()) {
        outside_vars.push_back(u);
        continue;
      }
      const int64_t abs_coeff = std::abs(it->second);
      if (abs_coeff == 0) continue;
      if (common_abs_coeff == 0) {
        common_abs_coeff = abs_coeff;
      } else if (abs_coeff != common_abs_coeff) {
        common_abs_coeff = -1;
      }
    }
    if (num_unfixed <= 2) continue;
    if (common_abs_coeff < 0) return true;
    if (common_abs_coeff == 0) continue;
    for (const int u : outside_vars) {
      const auto [it, inserted] =
          outside_var_to_abs_coeff.insert({u, common_abs_coeff});
      if (!inserted && it->second != common_abs_coeff) it->second = -1;
    }
  }
  if (outside_var_to_abs_coeff.empty()) return false;

  // Note that scanning the block constraints once is a lot faster than
  // scanning the constraints of each outside variable, since these variables
  // can appear in a huge number of constraints (e.g. on
  // hawaiiv10-130.mps.gz). Note also that std::abs(multiple) * abs_coeff
  // cannot overflow since it is the magnitude of the coefficient of a common
  // variable in c.
  for (const auto [c, multiple] : block) {
    const LinearConstraintProto& lin = context.Constraint(c).linear();
    const int num_terms = lin.vars().size();
    work_done += num_terms;
    for (int k = 0; k < num_terms; ++k) {
      const auto it = outside_var_to_abs_coeff.find(lin.vars(k));
      if (it == outside_var_to_abs_coeff.end()) continue;
      const int64_t abs_coeff = it->second;
      if (abs_coeff < 0) return true;
      const int64_t abs_c_coeff = std::abs(lin.coeffs(k));
      if (abs_c_coeff != 0 && abs_c_coeff != std::abs(multiple) * abs_coeff) {
        return true;
      }
    }
  }
  return false;
}

// For each variable x, returns the sorted list of linear constraints c in which
// x belongs to a non-trivial GUB (size > 2 unfixed literals) whose variables
// appear in c with different non-zero coefficient magnitudes. Returns empty if
// scanning exceeds the deterministic work cap (~0.2d).
CompactVectorVector<int> ComputeVarToHeteroGubConstraints(
    const PresolveContext& context, TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1.8e-08}> timer(time_limit);
  constexpr uint64_t kMaxWorkDone = 40'000'000;
  uint64_t work_done = 0;
  const auto return_empty = [&]() {
    timer.Advance(work_done);
    return CompactVectorVector<int>();
  };

  int num_gubs = 0;
  CompactVectorVectorBuilder<int, int> var_to_gubs_builder;
  std::vector<int> unfixed_vars;
  for (int c = 0; c < context.NumConstraints(); ++c) {
    const absl::Span<const int> literals =
        NonTrivialAmoLiterals(context.Constraint(c));
    work_done += 1 + literals.size();
    if (work_done > kMaxWorkDone) return return_empty();
    if (literals.empty()) continue;
    unfixed_vars.clear();
    for (const int lit : literals) {
      if (!context.IsFixed(lit)) unfixed_vars.push_back(PositiveRef(lit));
    }
    if (unfixed_vars.size() <= 2) continue;
    for (const int var : unfixed_vars) {
      var_to_gubs_builder.Add(var, num_gubs);
    }
    ++num_gubs;
  }
  if (num_gubs == 0) return return_empty();

  const CompactVectorVector<int> var_to_gubs(std::move(var_to_gubs_builder),
                                             context.NumVariables());
  CompactVectorVectorBuilder<int, int> var_to_hetero_cts_builder;
  VectorWithSparseUsage<int64_t> sparse_gub_coeff;
  for (int c = 0; c < context.NumConstraints(); ++c) {
    if (++work_done > kMaxWorkDone) return return_empty();
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const int num_terms = ct.linear().vars().size();
    if (num_terms < 2) continue;

    work_done += num_terms;
    if (work_done > kMaxWorkDone) return return_empty();
    auto gub_coeff = sparse_gub_coeff.ClearedView(num_gubs);
    bool has_hetero_gub = false;
    for (int k = 0; k < num_terms; ++k) {
      const int var = ct.linear().vars(k);
      const int64_t abs_coeff = std::abs(ct.linear().coeffs(k));
      if (abs_coeff <= 0 || context.IsFixed(var)) continue;
      for (const int gub_id : var_to_gubs[var]) {
        ++work_done;
        int64_t& seen = gub_coeff[gub_id];
        if (seen == 0) {
          seen = abs_coeff;
        } else if (seen > 0 && seen != abs_coeff) {
          seen = -1;
          has_hetero_gub = true;
        }
      }
      if (work_done > kMaxWorkDone) return return_empty();
    }
    if (!has_hetero_gub) continue;

    for (int k = 0; k < num_terms; ++k) {
      const int var = ct.linear().vars(k);
      if (ct.linear().coeffs(k) == 0 || context.IsFixed(var)) continue;
      for (const int gub_id : var_to_gubs[var]) {
        ++work_done;
        if (gub_coeff[gub_id] < 0) {
          var_to_hetero_cts_builder.Add(var, c);
          break;
        }
      }
      if (work_done > kMaxWorkDone) return return_empty();
    }
  }
  timer.Advance(work_done);

  // Since c is visited in increasing order, each inner vector is sorted.
  return CompactVectorVector<int>(std::move(var_to_hetero_cts_builder));
}

}  // namespace

// TODO(user): Also substitute if this appear in the objective?
// TODO(user): In some case we only need common_part <= new_var.
bool CpModelPresolver::RemoveCommonPart(
    const absl::flat_hash_map<int, int64_t>& common_var_coeff_map,
    absl::Span<const std::pair<int, int64_t>> block,
    ActivityBoundHelper* helper) {
  int new_var;
  int64_t gcd = 0;
  int64_t offset = 0;

  // Compute the activity bounds of `common_var_coeff_map`. Since it is a
  // sub-expression of an existing valid linear constraint (scaled by 1 /
  // |multiple| <= 1), its terms satisfy LinearOverflowChecker and these sums
  // cannot overflow.
  auto compute_common_activity = [&]() -> std::pair<int64_t, int64_t> {
    int64_t min_act = 0;
    int64_t max_act = 0;
    for (const auto [var, coeff] : common_var_coeff_map) {
      if (coeff > 0) {
        min_act += coeff * context_->MinOf(var);
        max_act += coeff * context_->MaxOf(var);
      } else {
        min_act += coeff * context_->MaxOf(var);
        max_act += coeff * context_->MinOf(var);
      }
    }
    return {min_act, max_act};
  };

  // If the common part is expressable via one of the constraint in the block as
  // == gcd * X + offset, we can just use this variable instead of creating a
  // new variable.
  int definiting_equation = -1;
  for (const auto [c, multiple] : block) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (std::abs(multiple) != 1) continue;
    if (!IsLinearEqualityConstraint(ct)) continue;
    if (ct.linear().vars().size() != common_var_coeff_map.size() + 1) continue;

    // Find the missing term and its coefficient.
    int candidate_var = -1;
    int64_t coeff = 0;
    const int num_terms = ct.linear().vars().size();
    for (int k = 0; k < num_terms; ++k) {
      if (common_var_coeff_map.contains(ct.linear().vars(k))) continue;
      candidate_var = ct.linear().vars(k);
      coeff = ct.linear().coeffs(k);
      break;
    }
    CHECK_NE(coeff, 0);
    if (AtMinOrMaxInt64(coeff) || AtMinOrMaxInt64(ct.linear().domain(0))) {
      continue;
    }

    // We have multiple * common + coeff * X = constant.
    // So common = multiple^-1 * constant - multiple^-1 * coeff * X;
    const int64_t candidate_gcd = -multiple * coeff;
    const int64_t candidate_offset = multiple * ct.linear().domain(0);

    // Tighten candidate_var's domain using common_part's activity bounds.
    const auto [common_min, common_max] = compute_common_activity();
    Domain shifted_common;
    if (SafeAddDomains(Domain(common_min, common_max),
                       Domain(-candidate_offset), &shifted_common)) {
      const Domain implied =
          shifted_common.InverseMultiplicationBy(candidate_gcd);
      if (context_->IntersectDomainWith(candidate_var, implied).unsat()) {
        return false;
      }
    }

    // When candidate_offset == 0, candidate_gcd * candidate_var now lies within
    // [common_min, common_max], so substituting it into every constraint of
    // `block` can only preserve or shrink LinearOverflowChecker bounds. When
    // candidate_offset != 0, verify the substitution won't overflow (breaking
    // on failure to keep worst-case complexity O(block nonzeros)).
    if (candidate_offset != 0) {
      bool can_substitute = true;
      for (const auto [other_c, other_multiple] : block) {
        if (other_c == c) continue;
        int64_t added_coeff = 0;
        int64_t rhs_shift = 0;
        const LinearConstraintProto& lin =
            context_->Constraint(other_c).linear();
        if (MulIntoOverflow(candidate_gcd, other_multiple, &added_coeff) ||
            AtMinOrMaxInt64(added_coeff) ||
            MulIntoOverflow(-candidate_offset, other_multiple, &rhs_shift) ||
            AtMinOrMaxInt64(rhs_shift) ||
            !SafeAddDomains(ReadDomainFromProto(lin), Domain(rhs_shift),
                            nullptr)) {
          can_substitute = false;
          break;
        }
        LinearOverflowChecker checker;
        bool seen_candidate_var = false;
        for (int k = 0; k < lin.vars_size(); ++k) {
          const int var = lin.vars(k);
          if (common_var_coeff_map.contains(var)) continue;
          int64_t new_coeff = lin.coeffs(k);
          if (var == candidate_var) {
            seen_candidate_var = true;
            if (AddIntoOverflow(added_coeff, &new_coeff) ||
                AtMinOrMaxInt64(new_coeff)) {
              can_substitute = false;
              break;
            }
            if (new_coeff == 0) continue;
          }
          if (!checker.AddTerm(new_coeff, context_->MinOf(var),
                               context_->MaxOf(var))) {
            can_substitute = false;
            break;
          }
        }
        if (!can_substitute) break;
        if (!seen_candidate_var && added_coeff != 0 &&
            !checker.AddTerm(added_coeff, context_->MinOf(candidate_var),
                             context_->MaxOf(candidate_var))) {
          can_substitute = false;
          break;
        }
      }
      if (!can_substitute) break;
    }

    context_->UpdateRuleStats(
        "linear matrix: defining equation for common rectangle");
    definiting_equation = c;
    new_var = candidate_var;
    gcd = candidate_gcd;
    offset = candidate_offset;
    break;
  }

  // We need a new variable and defining equation.
  if (definiting_equation == -1) {
    offset = 0;
    gcd = 0;
    int64_t min_activity = 0;
    int64_t max_activity = 0;
    tmp_terms_.clear();
    std::vector<std::pair<int, int64_t>> common_part;
    for (const auto [var, coeff] : common_var_coeff_map) {
      common_part.push_back({var, coeff});
      gcd = std::gcd(gcd, std::abs(coeff));
      if (context_->CanBeUsedAsLiteral(var) && !context_->IsFixed(var)) {
        tmp_terms_.push_back({var, coeff});
        continue;
      }
      if (coeff > 0) {
        min_activity += coeff * context_->MinOf(var);
        max_activity += coeff * context_->MaxOf(var);
      } else {
        min_activity += coeff * context_->MaxOf(var);
        max_activity += coeff * context_->MinOf(var);
      }
    }

    // We isolated the Boolean in tmp_terms_, use the helper to get
    // more precise activity bounds. Note that while tmp_terms_ was built from
    // a hash map and is in an unspecified order, the Compute*Activity() helpers
    // will still return a deterministic result.
    if (!tmp_terms_.empty()) {
      min_activity += helper->ComputeMinActivity(tmp_terms_);
      max_activity += helper->ComputeMaxActivity(tmp_terms_);
    }

    if (gcd > 1) {
      min_activity /= gcd;
      max_activity /= gcd;
      for (int i = 0; i < common_part.size(); ++i) {
        common_part[i].second /= gcd;
      }
    }

    // For blocks with modest non-zero reduction (saved_nz < 1'000), avoid
    // replacing a weighted sum of Booleans with an integer variable when doing
    // so hides non-trivial at-most-one / exactly-one (GUB) structure from LP
    // cuts and implied-bound reasoning.
    if (max_activity - min_activity > 1 && !tmp_terms_.empty() &&
        ComputeNonZeroReduction(block.size(), common_var_coeff_map.size()) <
            1'000 &&
        BlockHidesNonTrivialGub(*context_, tmp_terms_, common_var_coeff_map,
                                block, time_limit_)) {
      return false;
    }

    // Create new variable. Replacing `multiple * common_part` with
    // `(gcd * multiple) * new_var` can only preserve or shrink each
    // constraint's LinearOverflowChecker bounds since `new_domain` is bounded
    // by `common_part`'s activity; NewIntVarWithDefinition() checks the
    // defining equation itself.
    const Domain new_domain(min_activity, max_activity);
    std::sort(common_part.begin(), common_part.end());
    new_var = context_->NewIntVarWithDefinition(new_domain, common_part);
    if (new_var == -1) return false;
  }

  // Replace in each constraint the common part by gcd * multiple * new_var !
  for (const auto [c, multiple] : block) {
    if (c == definiting_equation) continue;

    context_->ModifyConstraint(c, [&](ConstraintProto* mutable_ct) {
      LinearConstraintProto* mut_lin = mutable_ct->mutable_linear();
      const int num_terms = mut_lin->vars().size();
      int new_size = 0;
      bool new_var_already_seen = false;
      for (int k = 0; k < num_terms; ++k) {
        const int var = mut_lin->vars(k);
        if (common_var_coeff_map.contains(var)) {
          CHECK_EQ(common_var_coeff_map.at(var) * multiple, mut_lin->coeffs(k));
          continue;
        }

        // Tricky: the new variable can already be present in this
        // expression!
        int64_t new_coeff = mut_lin->coeffs(k);
        if (var == new_var) {
          new_var_already_seen = true;
          new_coeff += gcd * multiple;
          if (new_coeff == 0) continue;
        }

        mut_lin->set_vars(new_size, var);
        mut_lin->set_coeffs(new_size, new_coeff);
        ++new_size;
      }
      mut_lin->mutable_vars()->Truncate(new_size);
      mut_lin->mutable_coeffs()->Truncate(new_size);
      if (!new_var_already_seen) {
        mut_lin->add_vars(new_var);
        mut_lin->add_coeffs(gcd * multiple);
      }
      if (offset != 0) {
        FillDomainInProto(ReadDomainFromProto(*mut_lin).AdditionWith(
                              Domain(-offset * multiple)),
                          mut_lin);
      }
    });
  }
  return true;
}

// The idea is to find a set of literal in AMO relationship that appear in
// many linear constraints. If this is the case, we can create a new variable to
// make an exactly one constraint, and replace it in the linear.
FeasibilityStatus CpModelPresolver::FindBigAtMostOneAndLinearOverlap(
    ActivityBoundHelper* helper) {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  int64_t num_blocks = 0;
  int64_t nz_reduction = 0;
  std::vector<int> amo_cts;
  std::vector<int> amo_literals;

  std::vector<int> common_part;
  std::vector<int> best_common_part;

  std::vector<bool> common_part_sign;
  std::vector<bool> best_common_part_sign;

  // We store for each var if the literal was positive or not.
  absl::flat_hash_map<int, bool> var_in_amo;

  for (int x = 0; x < context_->NumVariables(); ++x) {
    // We pick a variable x that appear in some AMO.
    if (helper->NumAmoForVariable(x) == 0) continue;
    if (time_limit_->LimitReached()) break;
    if (logger.WorkLimitIsReached()) break;

    amo_cts.clear();
    {
      DeterministicTimer<{.scale = 3.3e-08, .offset = 4.8e-08}> timer(
          time_limit_);
      uint64_t work_done = 0;
      for (const int c : context_->VarToConstraints(x)) {
        if (c < 0) continue;
        work_done++;
        const ConstraintProto& ct = context_->Constraint(c);
        if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
          amo_cts.push_back(c);
        } else if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
          amo_cts.push_back(c);
        }
      }
      timer.Advance(work_done);
    }
    if (amo_cts.empty()) continue;

    // Pick a random AMO containing x.
    //
    // TODO(user): better algo!
    //
    // Note that we don't care about the polarity, for each linear constraint,
    // if the coeff magnitude are the same, we will just have two values
    // controlled by whether the AMO (or EXO subset) is at one or zero.
    var_in_amo.clear();
    amo_literals.clear();
    common_part.clear();
    common_part_sign.clear();
    int base_ct_index;
    {
      DeterministicTimer<{.scale = 3.2e-08, .offset = 8.9e-07}> timer(
          time_limit_);
      // For determinism.
      std::sort(amo_cts.begin(), amo_cts.end());
      const int random_c =
          absl::Uniform<int>(context_->random(), 0, amo_cts.size());
      base_ct_index = amo_cts[random_c];
      const ConstraintProto& ct = context_->Constraint(base_ct_index);
      const auto& literals = ct.constraint_case() == ConstraintProto::kAtMostOne
                                 ? ct.at_most_one().literals()
                                 : ct.exactly_one().literals();
      for (const int literal : literals) {
        amo_literals.push_back(literal);
        common_part.push_back(PositiveRef(literal));
        common_part_sign.push_back(RefIsPositive(literal));
        const auto [_, inserted] =
            var_in_amo.insert({PositiveRef(literal), RefIsPositive(literal)});
        CHECK(inserted);
      }
      timer.Advance(literals.size());
    }

    const int64_t x_multiplier = var_in_amo.at(x) ? 1 : -1;

    // Collect linear constraints with at least two Boolean terms in var_in_amo
    // with the same coefficient than x.
    std::vector<int> block_cts;
    std::vector<int> linear_cts;
    int max_common_part = 0;
    {
      DeterministicTimer<{.scale = 7.5e-09, .offset = 5.2e-07}> timer(
          time_limit_);
      uint64_t work_done = 0;
      for (const int c : context_->VarToConstraints(x)) {
        if (c < 0) continue;
        const ConstraintProto& ct = context_->Constraint(c);
        if (ct.constraint_case() != ConstraintProto::kLinear) continue;
        const int num_terms = ct.linear().vars().size();
        if (num_terms < 2) continue;

        work_done += num_terms;
        const int64_t x_coeff = x_multiplier * FindVarCoeff(x, ct);
        if (x_coeff == 0) continue;  // could be in enforcement.

        int num_in_amo = 0;
        for (int k = 0; k < num_terms; ++k) {
          const int var = ct.linear().vars(k);
          const auto it = var_in_amo.find(var);
          if (it == var_in_amo.end()) continue;
          int64_t coeff = ct.linear().coeffs(k);
          if (!it->second) coeff = -coeff;
          if (coeff != x_coeff) continue;
          ++num_in_amo;
        }
        if (num_in_amo < 2) continue;

        max_common_part += num_in_amo;
        if (num_in_amo == common_part.size()) {
          // This is a perfect match!
          block_cts.push_back(c);
        } else {
          linear_cts.push_back(c);
        }
      }
      timer.Advance(work_done);
    }
    if (linear_cts.empty() && block_cts.empty()) continue;
    if (max_common_part < 100) continue;

    // Remember the best block encountered in the greedy algo below.
    // Note that we always start with the current perfect match.
    best_common_part = common_part;
    best_common_part_sign = common_part_sign;
    int best_block_size = block_cts.size();
    int best_saved_nz =
        ComputeNonZeroReduction(block_cts.size() + 1, common_part.size());
    {
      DeterministicTimer<{.scale = 7.8e-09, .offset = 6.2e-07}> timer(
          time_limit_);
      uint64_t work_done = 0;
      // For determinism.
      std::sort(block_cts.begin(), block_cts.end());
      std::sort(linear_cts.begin(), linear_cts.end());

      // We will just greedily compute a big block with a random order.
      // TODO(user): We could sort by match with the full constraint instead.
      std::shuffle(linear_cts.begin(), linear_cts.end(), context_->random());
      for (const int c : linear_cts) {
        const ConstraintProto& ct = context_->Constraint(c);
        const int num_terms = ct.linear().vars().size();
        work_done += num_terms;
        const int64_t x_coeff = x_multiplier * FindVarCoeff(x, ct);
        CHECK_NE(x_coeff, 0);

        common_part.clear();
        common_part_sign.clear();
        for (int k = 0; k < num_terms; ++k) {
          const int var = ct.linear().vars(k);
          const auto it = var_in_amo.find(var);
          if (it == var_in_amo.end()) continue;
          int64_t coeff = ct.linear().coeffs(k);
          if (!it->second) coeff = -coeff;
          if (coeff != x_coeff) continue;
          common_part.push_back(var);
          common_part_sign.push_back(it->second);
        }
        if (common_part.size() < 2) continue;

        // Change var_in_amo;
        block_cts.push_back(c);
        if (common_part.size() < var_in_amo.size()) {
          var_in_amo.clear();
          for (int i = 0; i < common_part.size(); ++i) {
            var_in_amo[common_part[i]] = common_part_sign[i];
          }
        }

        // We have a block that can be replaced with a single new boolean +
        // defining exo constraint. Note that we can also replace in the base
        // constraint, hence the +1 to the block size.
        const int64_t saved_nz =
            ComputeNonZeroReduction(block_cts.size() + 1, common_part.size());
        if (saved_nz > best_saved_nz) {
          best_block_size = block_cts.size();
          best_saved_nz = saved_nz;
          best_common_part = common_part;
          best_common_part_sign = common_part_sign;
        }
      }
      timer.Advance(work_done);
    }
    if (best_saved_nz < 100) continue;

    // Use the best rectangle.
    // We start with the full match.
    // TODO(user): maybe we should always just use this if it is large enough?
    block_cts.resize(best_block_size);
    var_in_amo.clear();
    for (int i = 0; i < best_common_part.size(); ++i) {
      var_in_amo[best_common_part[i]] = best_common_part_sign[i];
    }

    ++num_blocks;
    nz_reduction += best_saved_nz;
    context_->UpdateRuleStats("linear matrix: common amo rectangle");

    // First filter the amo.
    int new_size = 0;
    for (const int lit : amo_literals) {
      if (!var_in_amo.contains(PositiveRef(lit))) continue;
      amo_literals[new_size++] = lit;
    }
    if (new_size == amo_literals.size()) {
      const ConstraintProto& ct = context_->Constraint(base_ct_index);
      if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        context_->UpdateRuleStats("TODO linear matrix: constant rectangle!");
      } else {
        context_->UpdateRuleStats(
            "TODO linear matrix: reuse defining constraint");
      }
    } else if (new_size + 1 == amo_literals.size()) {
      const ConstraintProto& ct = context_->Constraint(base_ct_index);
      if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        context_->UpdateRuleStats("TODO linear matrix: reuse exo constraint");
      }
    }
    amo_literals.resize(new_size);

    // Create a new literal that is one iff one of the literal in AMO is one.
    const int new_var = context_->NewBoolVarWithClause(amo_literals);
    context_->AddConstraint([&amo_literals, new_var](ConstraintProto* new_ct) {
      auto* new_exo = new_ct->mutable_exactly_one();
      new_exo->mutable_literals()->Reserve(amo_literals.size() + 1);
      for (const int lit : amo_literals) {
        new_exo->add_literals(lit);
      }
      new_exo->add_literals(NegatedRef(new_var));
    });

    // Filter the base amo/exo.
    context_->ModifyConstraint(base_ct_index, [&](ConstraintProto* mutable_ct) {
      auto* mutable_literals =
          mutable_ct->constraint_case() == ConstraintProto::kAtMostOne
              ? mutable_ct->mutable_at_most_one()->mutable_literals()
              : mutable_ct->mutable_exactly_one()->mutable_literals();
      int new_size = 0;
      for (const int lit : *mutable_literals) {
        if (var_in_amo.contains(PositiveRef(lit))) continue;
        (*mutable_literals)[new_size++] = lit;
      }
      (*mutable_literals)[new_size++] = new_var;
      mutable_literals->Truncate(new_size);
    });

    // Use this Boolean in all the linear constraints.
    for (const int c : block_cts) {
      context_->ModifyConstraint(c, [&](ConstraintProto* mutable_ct) {
        LinearConstraintProto* mut_lin = mutable_ct->mutable_linear();

        // The removed expression will be (offset + coeff_x *
        // new_bool).
        int64_t offset = 0;
        int64_t coeff_x = 0;

        int new_size = 0;
        const int num_terms = mut_lin->vars().size();
        for (int k = 0; k < num_terms; ++k) {
          const int var = mut_lin->vars(k);
          int64_t coeff = mut_lin->coeffs(k);
          const auto it = var_in_amo.find(var);
          if (it != var_in_amo.end()) {
            if (it->second) {
              // default is zero, amo at one means we add coeff.
            } else {
              // term is -coeff * (1 - var) + coeff.
              // default is coeff, amo at 1 means we remove coeff.
              offset += coeff;
              coeff = -coeff;
            }
            if (coeff_x == 0) coeff_x = coeff;
            CHECK_EQ(coeff, coeff_x);
            continue;
          }
          mut_lin->set_vars(new_size, var);
          mut_lin->set_coeffs(new_size, coeff);
          ++new_size;
        }

        // Add the new term.
        mut_lin->set_vars(new_size, new_var);
        mut_lin->set_coeffs(new_size, coeff_x);
        ++new_size;

        mut_lin->mutable_vars()->Truncate(new_size);
        mut_lin->mutable_coeffs()->Truncate(new_size);
        if (offset != 0) {
          FillDomainInProto(
              ReadDomainFromProto(*mut_lin).AdditionWith(Domain(-offset)),
              mut_lin);
        }
      });
    }
  }

  if (num_blocks > 0) {
    helper->ClearAtMostOnes();
    helper->AddAllAtMostOnes(context_->WorkingModel());
  }

  logger.AddCounter("blocks", num_blocks);
  logger.AddCounter("saved_nz", nz_reduction);
  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  return kOk;
}

// This helps on neos-5045105-creuse.pb.gz for instance.
FeasibilityStatus CpModelPresolver::FindBigVerticalLinearOverlap(
    ActivityBoundHelper* helper, int64_t min_saved_nz) {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // The current common part is stored in a dense vector (var -> coeff, zero if
  // not in the common part) as this is a lot faster than a hash map when we
  // scan big constraints. The non-zero positions are listed in common_vars.
  std::vector<int64_t> var_to_coeff(context_->NumVariables(), 0);
  std::vector<int> common_vars;
  const auto clear_common_part = [&]() {
    for (const int var : common_vars) var_to_coeff[var] = 0;
    common_vars.clear();
  };

  // Temporary data for the intersection of the common part with a constraint.
  // For each variable in both, we store its coefficient in the constraint and
  // in the common part.
  struct MatchedTerm {
    int var;
    int64_t coeff;         // In ct.
    int64_t common_coeff;  // In the common part.
  };
  std::vector<MatchedTerm> matched;

  // Returns the reduced ratio num / den with den > 0.
  const auto reduced_ratio = [](int64_t num,
                                int64_t den) -> std::pair<int64_t, int64_t> {
    if (num == den) return {1, 1};
    const int64_t gcd = std::gcd(std::abs(num), std::abs(den));
    num /= gcd;
    den /= gcd;
    if (den < 0) {
      num = -num;
      den = -den;
    }
    return {num, den};
  };

  // Computing the exact ratio of each matched term requires a gcd, which is
  // too slow on big constraints with many different coefficients. So we only
  // do that on a sample of the terms to find a few candidate ratios, and then
  // we count the exact size of each candidate class with a cheaper test.
  constexpr int kSampleSize = 64;
  constexpr int kMaxNumCandidates = 4;
  std::vector<std::pair<std::pair<int64_t, int64_t>, int>> ratio_count;

  std::vector<std::pair<int, int64_t>> block;
  std::vector<std::pair<int, int64_t>> best_block;
  std::vector<std::pair<int, int64_t>> best_common_part;
  absl::flat_hash_map<int, int64_t> coeff_map;

  // Do not seed candidate blocks from (x, c) pairs where x belongs to a
  // non-trivial GUB with heterogeneous weights in c. Skipping them avoids
  // repeatedly scanning dense GUB-structured constraints (e.g. on
  // blp-ar98.mps.gz) while still allowing large uniform blocks seeded by
  // unaffected variables (e.g. on bab5.mps.gz) to include all matching columns.
  const CompactVectorVector<int> var_to_hetero_gub_cts =
      ComputeVarToHeteroGubConstraints(*context_, time_limit_);

  int64_t num_blocks = 0;
  int64_t nz_reduction = 0;
  for (int x = 0; x < context_->NumVariables(); ++x) {
    if (time_limit_->LimitReached()) break;
    if (logger.WorkLimitIsReached()) break;

    bool in_enforcement = false;
    int64_t max_possible_saved_nz = 0;
    std::vector<int> linear_cts;
    const absl::Span<const int> hetero_gub_cts =
        x < var_to_hetero_gub_cts.size() ? var_to_hetero_gub_cts[x]
                                         : absl::Span<const int>();
    {
      DeterministicTimer<{.scale = 3.3e-08, .offset = 3.3e-09}> timer(
          time_limit_, context_->VarToConstraints(x).size());
      uint64_t binary_search_work = 0;
      for (const int c : context_->VarToConstraints(x)) {
        if (c < 0) continue;
        const ConstraintProto& ct = context_->Constraint(c);
        if (ct.constraint_case() != ConstraintProto::kLinear) continue;

        const int num_terms = ct.linear().vars().size();
        if (num_terms < 2) continue;

        // We don't care about enforcement literal, but we don't want x inside.
        {
          DeterministicTimer<{.scale = 2.2e-09, .offset = 2.3e-08}> timer(
              time_limit_, ct.enforcement_literal().size());
          for (const int lit : ct.enforcement_literal()) {
            if (PositiveRef(lit) == x) {
              in_enforcement = true;
              break;
            }
          }
        }

        const bool in_hetero_gub =
            !hetero_gub_cts.empty() && absl::c_binary_search(hetero_gub_cts, c);
        if (!hetero_gub_cts.empty()) ++binary_search_work;

        // NOTE(user): We will actually abort right away in this case, but we
        // want work_done to be deterministic! so we do the work anyway.
        if (in_enforcement || in_hetero_gub) continue;
        linear_cts.push_back(c);
        max_possible_saved_nz += num_terms - 1;
      }
      if (binary_search_work > 0) {
        time_limit_->AdvanceDeterministicTime(1.5e-08 * binary_search_work);
      }
    }

    // If a Boolean is used in enforcement, we prefer not to combine it with
    // others. TODO(user): more generally ignore Boolean or only replace if
    // there is a big non-zero improvement.
    if (in_enforcement) continue;
    if (linear_cts.size() < 10) continue;

    // A block of b constraints with a common part of size m saves less than
    // b * (m - 1) non-zeros, which is at most the sum of (size - 1) over the
    // constraints. This allows to skip most variables cheaply when we are
    // only looking for big blocks.
    if (max_possible_saved_nz < min_saved_nz) continue;

    // For determinism.
    std::sort(linear_cts.begin(), linear_cts.end());

    // Now it is almost the same algo as for FindBigHorizontalLinearOverlap().
    // We greedily compute a "common" rectangle using the first constraint
    // as a "base" one. We maintain the invariant that for each (c, multiple) in
    // block, the coefficient of each variable of the common part in c is
    // multiple * (its coefficient in the common part).
    //
    // When we intersect the current common part with a new constraint, the
    // common variables appearing in it are partitioned by the ratio
    // (coeff in ct) / (coeff in common part), and we keep the largest class.
    // Note that we do not require x to be in this class: x is just used to
    // collect candidate constraints. Using the class of x instead was quite bad
    // on bab5.mps.gz, where a few variables have a "rare" coefficient pattern
    // in the dense constraints (after other presolve reductions): starting from
    // one of them, the block was a mix of unrelated columns that only coincide
    // on a few constraints, and this destroyed the real large rectangles.
    //
    // Each subsequent constraint containing x can only shrink the common part,
    // so we keep the prefix of the constraint sequence that maximizes the
    // non-zero reduction rather than always using all of them.
    //
    // We try two orders:
    // - A random one. If an aX + bY appears in the majority of constraints, we
    //   have a good chance to find this block since we start by a random
    //   constraint.
    // - By decreasing constraint size. This is needed to detect large blocks
    //   (many variables) common to just a few big constraints, which would be
    //   destroyed by the intersection with the many small constraints
    //   containing x. On bab5.mps.gz for instance, this detects the 4 groups of
    //   ~2000 Booleans appearing with the same coefficient in 8 dense
    //   constraints, and replacing each group by a single integer variable
    //   makes the LP relaxation a lot stronger (the integrality of the sum is
    //   exploited by the cuts), while splitting them into hundreds of small
    //   blocks like before does not help.
    int64_t best_saved_nz = 0;
    best_block.clear();
    best_common_part.clear();
    {
      DeterministicTimer<{.scale = 5.9e-09, .offset = 6.4e-06}> timer(
          time_limit_);
      uint64_t work_done = 0;
      const auto greedy_rectangle = [&](absl::Span<const int> cts) {
        block.clear();
        clear_common_part();
        for (const int c : cts) {
          const ConstraintProto& ct = context_->Constraint(c);
          const int num_terms = ct.linear().vars().size();
          work_done += num_terms;

          if (block.empty()) {
            // This is our base constraint.
            for (int k = 0; k < num_terms; ++k) {
              const int64_t coeff = ct.linear().coeffs(k);
              if (coeff == 0) continue;
              var_to_coeff[ct.linear().vars(k)] = coeff;
              common_vars.push_back(ct.linear().vars(k));
            }
            if (common_vars.size() < 2) {
              clear_common_part();
              continue;
            }
            block.push_back({c, 1});
            continue;
          }

          // Collect the common variables appearing in this constraint.
          matched.clear();
          for (int k = 0; k < num_terms; ++k) {
            const int var = ct.linear().vars(k);
            const int64_t common_coeff = var_to_coeff[var];
            if (common_coeff == 0) continue;
            const int64_t coeff = ct.linear().coeffs(k);
            if (coeff == 0) continue;
            matched.push_back({var, coeff, common_coeff});
          }
          if (matched.size() < 2) continue;

          // Partition a sample of the matched terms by ratio.
          ratio_count.clear();
          const int stride = std::max<int>(1, matched.size() / kSampleSize);
          for (int i = 0; i < matched.size(); i += stride) {
            const std::pair<int64_t, int64_t> ratio =
                reduced_ratio(matched[i].coeff, matched[i].common_coeff);
            bool found = false;
            for (auto& [r, count] : ratio_count) {
              if (r == ratio) {
                ++count;
                found = true;
                break;
              }
            }
            if (!found) ratio_count.push_back({ratio, 1});
          }

          // Keep the most frequent ratios (ties broken deterministically).
          std::sort(ratio_count.begin(), ratio_count.end(),
                    [](const std::pair<std::pair<int64_t, int64_t>, int>& a,
                       const std::pair<std::pair<int64_t, int64_t>, int>& b) {
                      if (a.second != b.second) return a.second > b.second;
                      return a.first < b.first;
                    });
          if (ratio_count.size() > kMaxNumCandidates) {
            ratio_count.resize(kMaxNumCandidates);
          }

          // Skip bad constraint. If all the sampled ratios are different, it is
          // unlikely that a large class exists.
          if (ratio_count[0].second < 2) continue;

          // Compute the exact size of each candidate class. Note that num/den
          // is irreducible, so coeff/common_coeff == num/den iff
          // coeff * den == common_coeff * num.
          std::pair<int64_t, int64_t> best_ratio = {0, 0};
          int best_count = 0;
          for (const auto& [ratio, unused] : ratio_count) {
            const absl::int128 num = ratio.first;
            const absl::int128 den = ratio.second;
            int count = 0;
            for (const MatchedTerm& term : matched) {
              if (term.coeff * den == term.common_coeff * num) ++count;
            }
            if (count > best_count ||
                (count == best_count && ratio < best_ratio)) {
              best_ratio = ratio;
              best_count = count;
            }
          }
          if (best_count < 2) continue;

          // Update the common part. For a variable v in the class, we have
          // coeff_in_ct = num * t and common_coeff = den * t, and the new
          // common coefficient is t. So the multiple of the previous
          // constraints in the block is multiplied by den, and the multiple of
          // this constraint is num.
          //
          // Note that this cannot overflow since the new multiple of a block
          // constraint is the coefficient of v in it divided by t.
          const auto [num, den] = best_ratio;
          if (den != 1) {
            for (auto& [unused, multiple] : block) multiple *= den;
          }
          block.push_back({c, num});
          clear_common_part();
          {
            const absl::int128 num128 = num;
            const absl::int128 den128 = den;
            for (const MatchedTerm& term : matched) {
              if (term.coeff * den128 != term.common_coeff * num128) continue;
              var_to_coeff[term.var] = term.coeff / num;
              common_vars.push_back(term.var);
            }
          }

          // Keep the best prefix.
          const int64_t saved_nz =
              ComputeNonZeroReduction(block.size(), common_vars.size());
          if (saved_nz > best_saved_nz) {
            best_saved_nz = saved_nz;
            best_block = block;
            best_common_part.clear();
            for (const int var : common_vars) {
              best_common_part.push_back({var, var_to_coeff[var]});
            }
          }
        }
        clear_common_part();
      };

      // Random order.
      std::shuffle(linear_cts.begin(), linear_cts.end(), context_->random());
      greedy_rectangle(linear_cts);

      // Decreasing size order (and by index for determinism).
      std::sort(linear_cts.begin(), linear_cts.end(), [this](int a, int b) {
        const int size_a = context_->Constraint(a).linear().vars().size();
        const int size_b = context_->Constraint(b).linear().vars().size();
        if (size_a != size_b) return size_a > size_b;
        return a < b;
      });
      greedy_rectangle(linear_cts);

      timer.Advance(work_done);
    }

    // We have a candidate.
    const int64_t saved_nz = best_saved_nz;
    if (saved_nz < min_saved_nz) continue;

    // When we have a wide range of coefficient, introducing a new variable can
    // hurt the linear relaxation cuts, because we lose a lot of information
    // about the integrality while reasoning on the sum. So we do that more
    // defensively.
    //
    // This avoids degrading the perf a lot on the bppc miplib problems.
    int64_t min_magnitude = kint64max;
    int64_t max_magnitude = 0;
    for (const auto [unused, coeff] : best_common_part) {
      const int64_t magnitude = std::abs(coeff);
      min_magnitude = std::min(min_magnitude, magnitude);
      max_magnitude = std::max(max_magnitude, magnitude);
    }
    if (min_magnitude != max_magnitude && saved_nz < 1'000) continue;

    // Introduce new_var = common part and perform the substitution.
    coeff_map.clear();
    for (const auto [var, coeff] : best_common_part) coeff_map[var] = coeff;
    if (!RemoveCommonPart(coeff_map, best_block, helper)) continue;
    ++num_blocks;
    nz_reduction += saved_nz;
    context_->UpdateRuleStats("linear matrix: common vertical rectangle");

    // RemoveCommonPart() might have created a new variable.
    var_to_coeff.resize(context_->NumVariables(), 0);
  }

  logger.AddCounter("blocks", num_blocks);
  logger.AddCounter("saved_nz", nz_reduction);
  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  return kOk;
}

// Note that internally, we already split long linear into smaller chunks, so
// it should be beneficial to identify a common part between many linear
// constraints.
//
// NOTE(user): This was made to work on var-smallemery-m6j6.pb.gz, but applies
// to quite a few miplib problems. Try to improve the heuristics and algorithm
// to be faster and detect larger blocks.
FeasibilityStatus CpModelPresolver::FindBigHorizontalLinearOverlap(
    ActivityBoundHelper* helper) {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  const int num_constraints = context_->NumConstraints();
  std::vector<std::pair<int, int>> to_sort;
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const int size = ct.linear().vars().size();
    if (size < 5) continue;
    to_sort.push_back({-size, c});
  }
  std::sort(to_sort.begin(), to_sort.end());

  std::vector<int> sorted_linear;
  for (int i = 0; i < to_sort.size(); ++i) {
    sorted_linear.push_back(to_sort[i].second);
  }

  // On large problem, using and hash_map can be slow, so we use the vector
  // version and for now fill the map only when doing the change.
  std::vector<int> var_to_coeff_non_zeros;
  std::vector<int64_t> var_to_coeff(context_->NumVariables(), 0);

  int64_t num_blocks = 0;
  int64_t nz_reduction = 0;
  for (int i = 0; i < sorted_linear.size(); ++i) {
    const int c = sorted_linear[i];
    if (c < 0) continue;
    if (logger.WorkLimitIsReached()) break;

    for (const int var : var_to_coeff_non_zeros) {
      var_to_coeff[var] = 0;
    }
    var_to_coeff_non_zeros.clear();
    {
      const ConstraintProto& ct = context_->Constraint(c);
      const int num_terms = ct.linear().vars().size();
      DeterministicTimer<{.scale = 7.3e-09, .offset = 6.4e-08}> timer(
          time_limit_, num_terms);
      for (int k = 0; k < num_terms; ++k) {
        const int var = ct.linear().vars(k);
        var_to_coeff[var] = ct.linear().coeffs(k);
        var_to_coeff_non_zeros.push_back(var);
      }
    }

    // Look for an initial overlap big enough.
    //
    // Note that because we construct it incrementally, we need the first two
    // constraint to have an overlap of at least half this.
    int saved_nz = 100;
    std::vector<int> used_sorted_linear = {i};
    std::vector<std::pair<int, int64_t>> block = {{c, 1}};
    std::vector<std::pair<int, int64_t>> common_part;
    std::vector<std::pair<int, int>> old_matches;

    for (int j = 0; j < sorted_linear.size(); ++j) {
      if (i == j) continue;
      const int other_c = sorted_linear[j];
      if (other_c < 0) continue;
      const ConstraintProto& ct = context_->Constraint(other_c);

      // No need to continue if linear is not large enough.
      const int num_terms = ct.linear().vars().size();
      const int best_saved_nz =
          ComputeNonZeroReduction(block.size() + 1, num_terms);
      if (best_saved_nz <= saved_nz) break;

      // This is the hot loop here.
      {
        DeterministicTimer<{.scale = 3.7e-09}> timer(time_limit_, num_terms);
        common_part.clear();
        for (int k = 0; k < num_terms; ++k) {
          const int var = ct.linear().vars(k);
          if (var_to_coeff[var] == ct.linear().coeffs(k)) {
            common_part.push_back({var, ct.linear().coeffs(k)});
          }
        }
      }

      // We replace (new_block_size) * (common_size) by
      // 1/ and equation of size common_size + 1
      // 2/ new_block_size variable
      // So new_block_size * common_size - common_size - 1 - new_block_size
      // which is (new_block_size - 1) * (common_size - 1) - 2;
      const int64_t new_saved_nz =
          ComputeNonZeroReduction(block.size() + 1, common_part.size());
      if (new_saved_nz > saved_nz) {
        saved_nz = new_saved_nz;
        used_sorted_linear.push_back(j);
        block.push_back({other_c, 1});

        // Rebuild the map.
        // TODO(user): We could only clear the non-common part.
        for (const int var : var_to_coeff_non_zeros) {
          var_to_coeff[var] = 0;
        }
        var_to_coeff_non_zeros.clear();
        for (const auto [var, coeff] : common_part) {
          var_to_coeff[var] = coeff;
          var_to_coeff_non_zeros.push_back(var);
        }
      } else {
        if (common_part.size() > 1) {
          old_matches.push_back({j, common_part.size()});
        }
      }
    }

    // Introduce a new variable = common_part.
    // Use it in all linear constraint.
    if (block.size() > 1) {
      // Try to extend with exact matches that were skipped.
      const int match_size = var_to_coeff_non_zeros.size();
      for (const auto [index, old_match_size] : old_matches) {
        if (old_match_size < match_size) continue;

        int new_match_size = 0;
        const int other_c = sorted_linear[index];
        const ConstraintProto& ct = context_->Constraint(other_c);
        const int num_terms = ct.linear().vars().size();
        for (int k = 0; k < num_terms; ++k) {
          if (var_to_coeff[ct.linear().vars(k)] == ct.linear().coeffs(k)) {
            ++new_match_size;
          }
        }
        if (new_match_size == match_size) {
          context_->UpdateRuleStats(
              "linear matrix: common horizontal rectangle extension");
          used_sorted_linear.push_back(index);
          block.push_back({other_c, 1});
        }
      }

      // TODO(user): avoid creating the map? this is not visible in profile
      // though since we only do it when a reduction is performed.
      absl::flat_hash_map<int, int64_t> coeff_map;
      for (const int var : var_to_coeff_non_zeros) {
        coeff_map[var] = var_to_coeff[var];
      }
      if (!RemoveCommonPart(coeff_map, block, helper)) continue;

      ++num_blocks;
      nz_reduction += ComputeNonZeroReduction(block.size(), coeff_map.size());
      context_->UpdateRuleStats("linear matrix: common horizontal rectangle");
      for (const int i : used_sorted_linear) sorted_linear[i] = -1;
    }
  }

  logger.AddCounter("blocks", num_blocks);
  logger.AddCounter("saved_nz", nz_reduction);
  logger.AddCounter("linears", sorted_linear.size());
  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  return kOk;
}

// Find two linear constraints of the form:
// - term1 + identical_terms = rhs1
// - term2 + identical_terms = rhs2
// This allows to infer an affine relation, and remove one constraint and one
// variable.
FeasibilityStatus CpModelPresolver::FindAlmostIdenticalLinearConstraints() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  // Work tracking is required, since in the worst case (n identical
  // constraints), we are in O(n^3). In practice we are way faster though. And
  // identical constraints should have already be removed when we call this.
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // Only keep non-enforced linear equality of size > 2. Sort by size.
  std::vector<std::pair<int, int>> to_sort;
  const int num_constraints = context_->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (!IsLinearEqualityConstraint(ct)) continue;
    if (ct.linear().vars().size() <= 2) continue;

    // Our canonicalization should sort constraints, we skip non-canonical ones.
    if (!std::is_sorted(ct.linear().vars().begin(), ct.linear().vars().end())) {
      continue;
    }

    to_sort.push_back({ct.linear().vars().size(), c});
  }
  std::sort(to_sort.begin(), to_sort.end());

  // One watcher data structure.
  // This is similar to what is used by the inclusion detector.
  std::vector<int> var_to_clear;
  std::vector<std::vector<std::pair<int, int64_t>>> var_to_ct_coeffs_;
  const int num_variables = context_->NumVariables();
  var_to_ct_coeffs_.resize(num_variables);

  int end;
  int num_tested_pairs = 0;
  int num_affine_relations = 0;
  for (int start = 0; start < to_sort.size(); start = end) {
    // Split by identical size.
    end = start + 1;
    const int length = to_sort[start].first;
    for (; end < to_sort.size(); ++end) {
      if (to_sort[end].first != length) break;
    }
    const int span_size = end - start;
    if (span_size == 1) continue;

    // Watch one term of each constraint randomly.
    for (const int var : var_to_clear) var_to_ct_coeffs_[var].clear();
    var_to_clear.clear();
    for (int i = start; i < end; ++i) {
      const int c = to_sort[i].second;
      const LinearConstraintProto& lin = context_->Constraint(c).linear();
      const int index =
          absl::Uniform<int>(context_->random(), 0, lin.vars().size());
      const int var = lin.vars(index);
      if (var_to_ct_coeffs_[var].empty()) var_to_clear.push_back(var);
      var_to_ct_coeffs_[var].push_back({c, lin.coeffs(index)});
    }

    // For each constraint, try other constraints that have at least one term in
    // common with the same coeff. Note that for two constraint of size 3, we
    // will miss a working pair only if we both watch the variable that is
    // different. So only with a probability (1/3)^2. Since we call this more
    // than once per presolve, we should be mostly good. For larger constraint,
    // we shouldn't miss much.
    const auto canonicalize_and_get_equality =
        [this, length](int c,
                       const LinearConstraintProto** lin) -> FeasibilityStatus {
      *lin = nullptr;
      if (context_->CanonicalizeConstraint(c).unsat()) return kUnsat;
      const ConstraintProto& ct = context_->Constraint(c);
      if (IsLinearEqualityConstraint(ct) &&
          ct.linear().vars().size() == length) {
        *lin = &ct.linear();
      }
      return kOk;
    };
    for (int i1 = start; i1 < end; ++i1) {
      if (logger.WorkLimitIsReached()) break;
      const int c1 = to_sort[i1].second;
      const LinearConstraintProto* lin1 = nullptr;
      if (canonicalize_and_get_equality(c1, &lin1).unsat()) return kUnsat;
      if (lin1 == nullptr) continue;
      bool skip = false;
      for (int i = 0; !skip && i < lin1->vars().size(); ++i) {
        const int var = lin1->vars(i);
        if (var >= var_to_ct_coeffs_.size()) continue;
        for (const auto [c2, coeff2] : var_to_ct_coeffs_[var]) {
          if (c2 == c1) continue;

          // TODO(user): we could easily deal with * -1 or other multiples.
          if (coeff2 != lin1->coeffs(i)) continue;
          if (logger.WorkLimitIsReached()) break;

          // Skip if we processed this earlier and deleted or modified it.
          const LinearConstraintProto* lin2 = nullptr;
          if (canonicalize_and_get_equality(c2, &lin2).unsat()) return kUnsat;
          if (lin2 == nullptr) continue;

          ++num_tested_pairs;
          if (LinearsDifferAtOneTerm(*lin1, *lin2, time_limit_)) {
            // The two equalities only differ at one term !
            // do c1 -= c2 and presolve c1 right away.
            // We should detect new affine relation and remove it.
            ConstraintProto candidate = context_->Constraint(c1);
            if (!AddLinearConstraintMultiple(-1, context_->Constraint(c2),
                                             &candidate) ||
                context_->PossibleIntegerOverflow(
                    candidate.linear().vars(), candidate.linear().coeffs())) {
              continue;
            }
            context_->ReplaceConstraint(c1, candidate);

            // Affine will be of size 2, but we might also have the same
            // variable with different coeffs in both constraints, in which case
            // the linear will be of size 1.
            DCHECK_LE(context_->Constraint(c1).linear().vars().size(), 2);

            ++num_affine_relations;
            context_->UpdateRuleStats(
                "linear: advanced affine relation from 2 constraints");

            // We should stop processing c1 since it should be empty afterward.
            if (constraint_presolver_->PresolveSmallLinear(c1).unsat()) {
              return kUnsat;
            }
            skip = true;
            break;
          }
        }
      }
    }
  }

  logger.AddCounter("num_tested_pairs", num_tested_pairs);
  logger.AddCounter("found", num_affine_relations);
  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  return kOk;
}

FeasibilityStatus CpModelPresolver::ExtractEncodingFromLinear() {
  if (time_limit_->LimitReached()) return kOk;
  if (context_->params().presolve_inclusion_work_limit() == 0) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // TODO(user): compute on the fly instead of temporary storing variables?
  std::vector<int> relevant_constraints;
  CompactVectorVector<int> storage;
  InclusionDetector detector(storage, time_limit_);
  detector.SetWorkLimit(context_->params().presolve_inclusion_work_limit());

  // Loop over the constraints and fill the structures above.
  //
  // TODO(user): Ideally we want to process exactly_one first in case a
  // linear constraint is both included in an at_most_one and an exactly_one.
  std::vector<int> vars;
  const int num_constraints = context_->NumConstraints();
  {
    DeterministicTimer2<{
        .scale1 = 1.7e-08, .scale2 = 6.2e-09, .offset = 1.3e-07}>
        timer(time_limit_);
    uint64_t work_done = 0;
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = context_->Constraint(c);
      switch (ct.constraint_case()) {
        case ConstraintProto::kAtMostOne: {
          vars.clear();
          work_done += ct.at_most_one().literals().size();
          for (const int ref : ct.at_most_one().literals()) {
            vars.push_back(PositiveRef(ref));
          }
          relevant_constraints.push_back(c);
          detector.AddPotentialSuperset(storage.Add(vars));
          break;
        }
        case ConstraintProto::kExactlyOne: {
          vars.clear();
          work_done += ct.exactly_one().literals().size();
          for (const int ref : ct.exactly_one().literals()) {
            vars.push_back(PositiveRef(ref));
          }
          relevant_constraints.push_back(c);
          detector.AddPotentialSuperset(storage.Add(vars));
          break;
        }
        case ConstraintProto::kLinear: {
          // We only consider equality with no enforcement.
          if (!IsLinearEqualityConstraint(ct)) continue;

          // We also want a single non-Boolean.
          // Note that this assume the constraint is canonicalized.
          bool is_candidate = true;
          int num_integers = 0;
          vars.clear();
          const int num_terms = ct.linear().vars().size();
          work_done += num_terms;
          for (int i = 0; i < num_terms; ++i) {
            const int var = ct.linear().vars(i);
            if (context_->CanBeUsedAsLiteral(var)) {
              vars.push_back(var);
            } else {
              ++num_integers;
              if (std::abs(ct.linear().coeffs(i)) != 1) {
                is_candidate = false;
                break;
              }
              if (num_integers == 2) {
                is_candidate = false;
                break;
              }
            }
          }

          // We ignore cases with just one Boolean as this should be already
          // dealt with elsewhere.
          if (is_candidate && num_integers == 1 && vars.size() > 1) {
            relevant_constraints.push_back(c);
            detector.AddPotentialSubset(storage.Add(vars));
          }
          break;
        }
        default:
          break;
      }
    }
    timer.Advance(num_constraints, work_done);
  }

  // Stats.
  int64_t num_exactly_one_encodings = 0;
  int64_t num_at_most_one_encodings = 0;
  int64_t num_literals = 0;
  int64_t num_unique_terms = 0;
  int64_t num_multiple_terms = 0;
  bool unsat = false;

  detector.DetectInclusions([&](int subset, int superset) {
    const int subset_c = relevant_constraints[subset];
    const int superset_c = relevant_constraints[superset];
    const ConstraintProto& superset_ct = context_->Constraint(superset_c);
    if (superset_ct.constraint_case() == ConstraintProto::kAtMostOne) {
      ++num_at_most_one_encodings;
    } else {
      ++num_exactly_one_encodings;
    }
    num_literals += storage[subset].size();
    context_->UpdateRuleStats("encoding: extracted from linear");

    if (ProcessEncodingFromLinear(subset_c, superset_ct, &num_unique_terms,
                                  &num_multiple_terms)
            .unsat()) {
      unsat = true;
      detector.Stop();
      return;
    }

    detector.StopProcessingCurrentSubset();
  });
  if (unsat) return kUnsat;

  logger.AddCounter("potential_supersets", detector.num_potential_supersets());
  logger.AddCounter("potential_subsets", detector.num_potential_subsets());
  logger.AddCounter("amo_encodings", num_at_most_one_encodings);
  logger.AddCounter("exo_encodings", num_exactly_one_encodings);
  logger.AddCounter("unique_terms", num_unique_terms);
  logger.AddCounter("multiple_terms", num_multiple_terms);
  logger.AddCounter("literals", num_literals);
  return kOk;
}

FeasibilityStatus CpModelPresolver::MaybeRemoveLinkingVariable(int var,
                                                               int c_linear1,
                                                               int c_linear) {
  const ConstraintProto& ct_linear1 = context_->Constraint(c_linear1);
  if (ct_linear1.enforcement_literal().empty()) return kOk;

  CHECK_EQ(ct_linear1.linear().vars().size(), 1);
  CHECK_EQ(ct_linear1.linear().vars(0), var);
  const Domain linear1_restriction =
      ReadDomainFromProto(ct_linear1.linear())
          .InverseMultiplicationBy(ct_linear1.linear().coeffs(0))
          .IntersectionWith(context_->DomainOf(var));
  if (linear1_restriction.IsEmpty()) return kOk;  // Dealt with elsewhere.

  const LinearConstraintProto& linear = context_->Constraint(c_linear).linear();
  const Domain rhs = ReadDomainFromProto(linear);

  Domain relaxed_rhs;
  Domain enforced_rhs;

  // Check that the constraint is trivial if var is not restricted and not used
  // elsewhere.
  const int num_terms = linear.vars().size();
  Domain implied = Domain(0);
  for (int i = 0; i < num_terms; ++i) {
    const int64_t coeff = linear.coeffs(i);
    if (linear.vars(i) == var) {
      if (std::abs(coeff) != 1) return kOk;
      enforced_rhs =
          rhs.AdditionWith(linear1_restriction.MultiplicationBy(-coeff));
      relaxed_rhs =
          rhs.AdditionWith(context_->DomainOf(var).MultiplicationBy(-coeff));
    } else {
      implied =
          implied
              .AdditionWith(
                  context_->DomainOf(linear.vars(i)).MultiplicationBy(coeff))
              .RelaxIfTooComplex();
    }
  }

  if (num_terms == 1) {
    // Will be handled elsewhere.
    return kOk;
  }

  // If the constraint is not trivial when the linear1 is not enforced, we
  // only remove var if we don't add too many non-zeros.
  const bool is_trivial_when_not_enforced = implied.IsIncludedIn(relaxed_rhs);
  if (!is_trivial_when_not_enforced) {
    // If num_terms == 2, we will be left with two linear1 (always good).
    // If num_terms == 3, we will be left with two linear2, not clear but since
    // we have special handling for them, we currently do it as well.
    if (num_terms > 3) {
      context_->UpdateRuleStats(
          "TODO linear: remove linking var in linear1 and linear");
      return kOk;
    }
  }

  // We can remove var !
  context_->UpdateRuleStats("linear: remove linking var in linear1 and linear");

  // Copy the constraints to the mapping_model. Note that the linear1 should
  // appear after for our simple postsolve to work correctly.
  context_->NewMappingConstraint(context_->Constraint(c_linear), __FILE__,
                                 __LINE__);
  context_->NewMappingConstraint(ct_linear1, __FILE__, __LINE__);

  // Remove var from the long linear and update rhs.
  context_->ModifyConstraint(c_linear, [&](ConstraintProto* mutable_ct) {
    LinearConstraintProto* mut_lin = mutable_ct->mutable_linear();
    int new_size = 0;
    for (int i = 0; i < num_terms; ++i) {
      if (mut_lin->vars(i) == var) continue;
      mut_lin->set_vars(new_size, mut_lin->vars(i));
      mut_lin->set_coeffs(new_size, mut_lin->coeffs(i));
      ++new_size;
    }
    mut_lin->mutable_vars()->Truncate(new_size);
    mut_lin->mutable_coeffs()->Truncate(new_size);
    FillDomainInProto(enforced_rhs, mut_lin);
  });

  if (!is_trivial_when_not_enforced) {
    // We need a new constraint in this case (with `c_linear`'s original
    // enforcement literals, before adding `c_linear1`'s below).
    context_->AddConstraint([&](ConstraintProto* new_ct) {
      *new_ct = context_->Constraint(c_linear);
      FillDomainInProto(relaxed_rhs, new_ct->mutable_linear());
    });
  }

  // Add the enforcement to the long linear constraint.
  {
    const auto& extra_enf =
        context_->Constraint(c_linear1).enforcement_literal();
    tmp_kept_literals_.assign(extra_enf.begin(), extra_enf.end());
    context_->ModifyConstraint(c_linear, [this](ConstraintProto* mutable_ct) {
      mutable_ct->mutable_enforcement_literal()->Add(tmp_kept_literals_.begin(),
                                                     tmp_kept_literals_.end());
    });
  }

  // Tricky: In some corner case, during postsolve, neither the variable in
  // the linear1 nor the enforcement are set. Adding this extra mapping
  // constraint should make sure that the enforcement is set to a reasonable
  // value.
  //
  // TODO(user): make the contract on when variables are assigned during
  // postsolve clearer.
  context_->NewMappingConstraint(context_->Constraint(c_linear), __FILE__,
                                 __LINE__);

  // Clear linear1.
  context_->ClearConstraint(c_linear1);

  context_->MarkVariableAsRemoved(var);

  return constraint_presolver_->PresolveSmallLinear(c_linear);
}

FeasibilityStatus CpModelPresolver::PresolveVarOnlyInIntProdAndLinMax(
    int var, int int_prod_ct_index, int lin_max_ct_index) {
  if (context_->CanBeUsedAsLiteral(var)) return kOk;
  if (!context_->Constraint(int_prod_ct_index).enforcement_literal().empty()) {
    return kOk;
  }
  if (!context_->Constraint(lin_max_ct_index).enforcement_literal().empty()) {
    return kOk;
  }

  DCHECK_EQ(context_->Constraint(int_prod_ct_index).constraint_case(),
            ConstraintProto::kIntProd);
  CHECK_EQ(context_->Constraint(lin_max_ct_index).constraint_case(),
           ConstraintProto::kLinMax);

  const LinearArgumentProto& int_prod =
      context_->Constraint(int_prod_ct_index).int_prod();
  const LinearArgumentProto& lin_max =
      context_->Constraint(lin_max_ct_index).lin_max();

  // We only handle the case:
  // - target = +/- var ^ 2;
  // - +/- var = abs(y_expr).
  //
  // Note that we only do that if y_expr is not a complex expression
  // otherwise we might not have properly "transferred" the domain of var
  // onto the one of y_expr, and we might not be able to just remove the
  // constraint. That said if the int_prod target is simple, that should
  // still work as we should transfer the domain of var there.
  if (int_prod.exprs().size() != 2) return kOk;
  if (!ExpressionContainsSingleRef(int_prod.exprs(0))) return kOk;
  if (int_prod.exprs(0).vars(0) != var) return kOk;
  if (!LinearExpressionProtosAreExactlyEqual(int_prod.exprs(0),
                                             int_prod.exprs(1))) {
    return kOk;
  }

  if (!ExpressionContainsSingleRef(lin_max.target())) return kOk;
  if (lin_max.target().vars(0) != var) return kOk;
  if (lin_max.exprs().size() != 2) return kOk;
  if (lin_max.exprs(0).vars().size() > 1) return kOk;
  if (!LinearExpressionProtosAreEqual(lin_max.exprs(0), lin_max.exprs(1), -1)) {
    return kOk;
  }

  context_->UpdateRuleStats(
      "degree2: removed intermediate abs() variable in X = abs(Y) ^ 2");

  // Replace var by y_expr in c_square.
  const LinearExpressionProto y_expr = lin_max.exprs(0);
  context_->ModifyConstraint(
      int_prod_ct_index, [&y_expr](ConstraintProto* mutable_ct) {
        LinearArgumentProto* mutable_sq = mutable_ct->mutable_int_prod();
        *(mutable_sq->mutable_exprs(0)) = y_expr;
        *(mutable_sq->mutable_exprs(1)) = y_expr;
      });

  // Copy abs() to the mapping proto and clear it.
  context_->NewMappingConstraint(context_->Constraint(lin_max_ct_index),
                                 __FILE__, __LINE__);
  context_->ClearConstraint(lin_max_ct_index);
  context_->MarkVariableAsRemoved(var);
  return kOk;
}

FeasibilityStatus CpModelPresolver::PresolveVarOnlyInLinearAndLinear(
    int var, int linear1_ct_index, int linear2_ct_index) {
  DCHECK_EQ(context_->Constraint(linear1_ct_index).constraint_case(),
            ConstraintProto::kLinear);
  DCHECK_EQ(context_->Constraint(linear2_ct_index).constraint_case(),
            ConstraintProto::kLinear);

  const int smallest_linear_idx =
      context_->Constraint(linear1_ct_index).linear().vars().size() <
              context_->Constraint(linear2_ct_index).linear().vars().size()
          ? linear1_ct_index
          : linear2_ct_index;
  const int largest_linear_idx = smallest_linear_idx == linear1_ct_index
                                     ? linear2_ct_index
                                     : linear1_ct_index;

  // Special case for lit => var \in Domain and var in linear.
  if (!context_->CanBeUsedAsLiteral(var) &&
      context_->Constraint(smallest_linear_idx).linear().vars().size() == 1) {
    if (MaybeRemoveLinkingVariable(var, smallest_linear_idx, largest_linear_idx)
            .unsat()) {
      return kUnsat;
    }
    // Stop if we removed the variable or one of the constraints.
    if (context_->VariableWasRemoved(var)) {
      return kOk;
    }
    if (context_->Constraint(smallest_linear_idx).constraint_case() !=
        ConstraintProto::kLinear) {
      return kOk;
    }
    if (context_->Constraint(largest_linear_idx).constraint_case() !=
        ConstraintProto::kLinear) {
      return kOk;
    }
  }

  const ConstraintProto& linear1 = context_->Constraint(linear1_ct_index);
  const ConstraintProto& linear2 = context_->Constraint(linear2_ct_index);

  // Special case: if a literal l appear in exactly two constraints:
  // - l => var in domain1
  // - not(l) => var in domain2
  // then we know that domain(var) is included in domain1 U domain2,
  // and that the literal l can be removed (and determined at postsolve).
  //
  // TODO(user): This could be generalized further to linear of size > 1 if for
  // example the terms are the same.
  //
  // TODO(user): If var is in objective, we might be able to tighten domains.
  // ex: enf => x \in [0, 1]
  //     not(enf) => x \in [1, 2]
  // The x can be removed from one place. Maybe just do <=> not in [0,1] with
  // dual code?
  if (linear1.linear().vars().size() != 1) return kOk;
  if (linear2.linear().vars().size() != 1) return kOk;
  if (linear1.enforcement_literal().size() != 1) return kOk;
  if (linear2.enforcement_literal().size() != 1) return kOk;
  if (PositiveRef(linear1.enforcement_literal(0)) != var) return kOk;
  if (PositiveRef(linear2.enforcement_literal(0)) != var) return kOk;
  if (linear2.enforcement_literal(0) !=
      NegatedRef(linear1.enforcement_literal(0))) {
    return kOk;
  }
  if (linear2.linear().vars(0) != linear1.linear().vars(0)) {
    return kOk;
  }

  const int ct_var = linear1.linear().vars(0);
  if (ct_var == var) return kOk;
  const Domain linear1_domain =
      ReadDomainFromProto(linear1.linear())
          .InverseMultiplicationBy(linear1.linear().coeffs(0));
  const Domain linear2_domain =
      ReadDomainFromProto(linear2.linear())
          .InverseMultiplicationBy(linear2.linear().coeffs(0));

  const Domain union_domain = linear1_domain.UnionWith(linear2_domain);
  if (context_->IntersectDomainWith(ct_var, union_domain).unsat())
    return kUnsat;

  const Domain ct_var_domain = context_->DomainOf(ct_var);
  if (!linear1_domain.OverlapsWith(ct_var_domain) ||
      !linear2_domain.OverlapsWith(ct_var_domain) ||
      ct_var_domain.IsIncludedIn(linear1_domain) ||
      ct_var_domain.IsIncludedIn(linear2_domain)) {
    // One of the constraints is unsat or trivial. This code is complicated
    // enough and this should be rare, so let's leave it to the general case.
    return kOk;
  }
  context_->UpdateRuleStats("variables: removable enforcement literal");

  const auto& ct_var_constraints = context_->VarToConstraints(ct_var);
  if (ct_var_constraints.size() == 2) {
    // The integer variable is also not used elsewhere else. Fix it, otherwise
    // the postsolve will complain that nothing is fixing the value of this
    // variable.
    const Domain valid_domain = linear1_domain.IntersectionWith(ct_var_domain);
    DCHECK(!valid_domain.IsEmpty());
    if (context_->IntersectDomainWith(ct_var, Domain(valid_domain.Min()))
            .unsat()) {
      return kUnsat;
    }
    const int lit = linear1.enforcement_literal(0);
    if (context_
            ->IntersectDomainWith(PositiveRef(lit),
                                  RefIsPositive(lit) ? Domain(1) : Domain(0))
            .unsat()) {
      return kUnsat;
    }
    return kOk;
  }

  // NOTE(user): Only one constraint should be enough given how the postsolve
  // work. However that will not work for the case where we postsolve by solving
  // the mapping model (debug_postsolve_with_full_solver:true). Moreover, the
  // postsolve works better if the mapping constraints are non-ambiguous.
  ConstraintProto* mapping_ct1 =
      context_->NewMappingConstraint(__FILE__, __LINE__);
  mapping_ct1->mutable_linear()->add_vars(ct_var);
  mapping_ct1->mutable_linear()->add_coeffs(1);
  mapping_ct1->add_enforcement_literal(linear1.enforcement_literal(0));
  FillDomainInProto(linear1_domain, mapping_ct1->mutable_linear());
  ConstraintProto* mapping_ct2 =
      context_->NewMappingConstraint(__FILE__, __LINE__);
  mapping_ct2->mutable_linear()->add_vars(ct_var);
  mapping_ct2->mutable_linear()->add_coeffs(1);
  mapping_ct2->add_enforcement_literal(linear2.enforcement_literal(0));
  // Make sure we have
  //   enf => x \in d1
  //   not(enf) => x \in d2
  // with d1 disjoint of d1.
  FillDomainInProto(
      linear2_domain.IntersectionWith(linear1_domain.Complement()),
      mapping_ct2->mutable_linear());
  for (const int ct_index : {linear1_ct_index, linear2_ct_index}) {
    context_->ClearConstraint(ct_index);
  }
  context_->MarkVariableAsRemoved(var);
  return kOk;
}

FeasibilityStatus CpModelPresolver::PresolveVarOnlyInLinMaxAndLinear(
    int var, int lin_max_ct_index, int linear_ct_index) {
  // Special case for var only appearing in
  // - var = expr,
  // - target = lin_max(var, ...).
  //
  // we presolve as
  //   target = lin_max(expr, ...).
  //   expr \in Domain(var).
  DCHECK_EQ(context_->Constraint(linear_ct_index).constraint_case(),
            ConstraintProto::kLinear);
  DCHECK_EQ(context_->Constraint(lin_max_ct_index).constraint_case(),
            ConstraintProto::kLinMax);
  if (!context_->Constraint(linear_ct_index).enforcement_literal().empty()) {
    return kOk;
  }

  const LinearArgumentProto& lin_max =
      context_->Constraint(lin_max_ct_index).lin_max();
  const LinearConstraintProto& linear =
      context_->Constraint(linear_ct_index).linear();

  if (linear.domain().size() != 2) return kOk;
  if (linear.domain(0) != linear.domain(1)) return kOk;

  if (absl::c_linear_search(lin_max.target().vars(), var)) return kOk;
  if (absl::c_any_of(
          context_->Constraint(lin_max_ct_index).enforcement_literal(),
          [var](int lit) { return PositiveRef(lit) == var; })) {
    return kOk;
  }
  DCHECK(
      absl::c_any_of(lin_max.exprs(), [var](const LinearExpressionProto& expr) {
        return absl::c_linear_search(expr.vars(), var);
      }));
  DCHECK(absl::c_linear_search(linear.vars(), var));

  const int equality_var_index =
      absl::c_find(linear.vars(), var) - linear.vars().begin();
  const int64_t equality_coeff = linear.coeffs(equality_var_index);
  if (std::abs(equality_coeff) != 1) return kOk;
  if (context_->DomainOf(var).NumIntervals() != 1) {
    // Avoid creating linears with complex domains.
    return kOk;
  }

  tmp_replacement_terms_.clear();
  tmp_replacement_terms_.reserve(linear.vars_size());
  for (int j = 0; j < linear.vars_size(); ++j) {
    if (linear.vars(j) != var) {
      tmp_replacement_terms_.push_back({linear.vars(j), linear.coeffs(j)});
    }
  }
  const int64_t equality_rhs = linear.domain(0);
  bool exact = false;
  const Domain neg_var_domain =
      context_->DomainOf(var).MultiplicationBy(-equality_coeff, &exact);
  Domain linear_domain;
  if (!exact || AtMinOrMaxInt64(neg_var_domain.Min()) ||
      AtMinOrMaxInt64(neg_var_domain.Max()) ||
      !SafeAddDomains(neg_var_domain, Domain(equality_rhs), &linear_domain)) {
    return kOk;
  }

  std::vector<std::pair<int, LinearExpressionProto>> updated_exprs;
  for (int i = 0; i < lin_max.exprs().size(); ++i) {
    const LinearExpressionProto& orig_expr = lin_max.exprs(i);
    if (!absl::c_linear_search(orig_expr.vars(), var)) continue;

    int64_t var_coeff = 0;
    absl::btree_map<int, int64_t> merged_terms;
    for (int j = 0; j < orig_expr.vars_size(); ++j) {
      if (orig_expr.vars(j) == var) {
        if (AddIntoOverflow(orig_expr.coeffs(j), &var_coeff) ||
            AtMinOrMaxInt64(var_coeff)) {
          return kOk;
        }
      } else {
        int64_t& coeff = merged_terms[orig_expr.vars(j)];
        if (AddIntoOverflow(orig_expr.coeffs(j), &coeff) ||
            AtMinOrMaxInt64(coeff)) {
          return kOk;
        }
      }
    }
    if (var_coeff == 0) continue;
    const int64_t multiplier = -var_coeff * equality_coeff;
    for (const auto [rep_var, rep_coeff] : tmp_replacement_terms_) {
      int64_t added = 0;
      if (MulIntoOverflow(rep_coeff, multiplier, &added) ||
          AtMinOrMaxInt64(added)) {
        return kOk;
      }
      int64_t& coeff = merged_terms[rep_var];
      if (AddIntoOverflow(added, &coeff) || AtMinOrMaxInt64(coeff)) {
        return kOk;
      }
    }
    int64_t offset_shift = 0;
    int64_t new_offset = orig_expr.offset();
    if (MulIntoOverflow(equality_rhs, multiplier, &offset_shift) ||
        AddIntoOverflow(-offset_shift, &new_offset) ||
        AtMinOrMaxInt64(new_offset)) {
      return kOk;
    }

    LinearExpressionProto new_expr;
    for (const auto [merged_var, merged_coeff] : merged_terms) {
      if (merged_coeff == 0) continue;
      new_expr.add_vars(merged_var);
      new_expr.add_coeffs(merged_coeff);
    }
    new_expr.set_offset(new_offset);
    if (context_->PossibleIntegerOverflow(new_expr.vars(), new_expr.coeffs(),
                                          new_expr.offset(), kint64max / 4)) {
      return kOk;
    }
    updated_exprs.push_back({i, std::move(new_expr)});
  }

  if (!updated_exprs.empty()) {
    context_->ModifyConstraint(
        lin_max_ct_index, [&](ConstraintProto* mutable_ct) {
          LinearArgumentProto* mutable_lin_max = mutable_ct->mutable_lin_max();
          for (auto& [index, expr] : updated_exprs) {
            *mutable_lin_max->mutable_exprs(index) = std::move(expr);
          }
        });
  }
  if (context_->CanonicalizeModifiedConstraint(lin_max_ct_index).unsat()) {
    return kUnsat;
  }
  context_->NewMappingConstraint(context_->Constraint(linear_ct_index),
                                 __FILE__, __LINE__);

  context_->ModifyConstraint(linear_ct_index, [&](ConstraintProto* mutable_ct) {
    LinearConstraintProto* mut_lin = mutable_ct->mutable_linear();
    int new_size = 0;
    for (int i = 0; i < mut_lin->vars_size(); ++i) {
      if (mut_lin->vars(i) != var) {
        mut_lin->set_vars(new_size, mut_lin->vars(i));
        mut_lin->set_coeffs(new_size, mut_lin->coeffs(i));
        ++new_size;
      }
    }
    mut_lin->mutable_vars()->Truncate(new_size);
    mut_lin->mutable_coeffs()->Truncate(new_size);
    FillDomainInProto(linear_domain, mut_lin);
  });

  // There is a good chance that the linear constraint is trivial now. Let's
  // handle it here instead of waiting for the fixpoint.
  if (context_->CanonicalizeModifiedConstraint(linear_ct_index).unsat()) {
    return kUnsat;
  }

  context_->MarkVariableAsRemoved(var);
  context_->UpdateRuleStats(
      "degree2: removed intermediate variable in lin_max and equality");
  return kOk;
}

namespace {

// Extracts the two non-special constraints referencing `var` (sorted for
// determinism). Returns false if `var` does not have degree 2 (ignoring
// kObjectiveConstraint when `ignore_objective` is true) or references any
// special constraint (< 0).
bool ExtractUniqueTwoConstraints(const PresolveContext& context, int var,
                                 bool ignore_objective, int* c1, int* c2) {
  const auto& constraints = context.VarToConstraints(var);
  const int expected_size =
      ignore_objective && constraints.contains(kObjectiveConstraint) ? 3 : 2;
  if (constraints.size() != expected_size) return false;
  int first = -1;
  int second = -1;
  for (const int c : constraints) {
    if (ignore_objective && c == kObjectiveConstraint) continue;
    if (c < 0) return false;
    if (first == -1) {
      first = c;
    } else {
      second = c;
    }
  }
  if (first == -1 || second == -1) return false;
  if (first > second) std::swap(first, second);
  *c1 = first;
  *c2 = second;
  return true;
}

bool ConstraintIsAtMostOneOrExactlyOne(const ConstraintProto& ct) {
  return ct.constraint_case() == ConstraintProto::kAtMostOne ||
         ct.constraint_case() == ConstraintProto::kExactlyOne;
}

absl::Span<const int> AtMostOneOrExactlyOneLiterals(const ConstraintProto& ct) {
  if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
    return {ct.at_most_one().literals()};
  } else {
    return {ct.exactly_one().literals()};
  }
}

}  // namespace

// We wait for the model expansion to take place in order to avoid removing
// encoding that will later be re-created during expansion.
FeasibilityStatus CpModelPresolver::LookAtVariableWithDegreeTwo(int var) {
  CHECK_GE(var, 0);
  if (context_->params().keep_all_feasible_solutions_in_presolve()) {
    return kOk;
  }
  if (!context_->VariableIsUnfixedRepresentative(var)) return kOk;
  if (!context_->ModelIsExpanded()) return kOk;

  int c1, c2;
  if (!ExtractUniqueTwoConstraints(*context_, var, /*ignore_objective=*/false,
                                   &c1, &c2)) {
    return kOk;
  }
  if (context_->CanonicalizeConstraint(c1).unsat()) return kUnsat;
  if (context_->CanonicalizeConstraint(c2).unsat()) return kUnsat;

  // Recheck after canonicalization.
  if (!context_->VariableIsUnfixedRepresentative(var)) return kOk;
  if (!ExtractUniqueTwoConstraints(*context_, var, /*ignore_objective=*/false,
                                   &c1, &c2)) {
    return kOk;
  }
  if (!context_->ConstraintIsCanonical(c1) ||
      !context_->ConstraintIsCanonical(c2)) {
    return kOk;
  }

  constexpr int s = kConstraintTypeBitSize;
  const int case_index = (context_->Constraint(c1).constraint_case() << s) +
                         context_->Constraint(c2).constraint_case();

  switch (case_index) {
    case (ConstraintProto::kIntProd << s) + ConstraintProto::kLinMax:
      return PresolveVarOnlyInIntProdAndLinMax(var, c1, c2);
    case (ConstraintProto::kLinMax << s) + ConstraintProto::kIntProd:
      return PresolveVarOnlyInIntProdAndLinMax(var, c2, c1);
    case (ConstraintProto::kLinear << s) + ConstraintProto::kLinear:
      return PresolveVarOnlyInLinearAndLinear(var, c1, c2);
    case (ConstraintProto::kLinMax << s) + ConstraintProto::kLinear:
      return PresolveVarOnlyInLinMaxAndLinear(var, c1, c2);
    case (ConstraintProto::kLinear << s) + ConstraintProto::kLinMax:
      return PresolveVarOnlyInLinMaxAndLinear(var, c2, c1);
    default:
      break;
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::ProcessVariableInTwoAtMostOrExactlyOne(
    int var) {
  DCHECK_GE(var, 0);
  if (!context_->VariableIsUnfixedRepresentative(var)) return kOk;
  if (!context_->ModelIsExpanded()) return kOk;
  if (!context_->CanBeUsedAsLiteral(var)) return kOk;

  // We want a variable (with or without an objective cost) that appears in two
  // at_most_one or exactly_one constraints.
  // TODO(user): Also deal with bool_and.
  int c1, c2;
  if (!ExtractUniqueTwoConstraints(*context_, var, /*ignore_objective=*/true,
                                   &c1, &c2)) {
    return kOk;
  }
  if (!ConstraintIsAtMostOneOrExactlyOne(context_->Constraint(c1)) ||
      !ConstraintIsAtMostOneOrExactlyOne(context_->Constraint(c2))) {
    return kOk;
  }
  if (context_->CanonicalizeConstraint(c1).unsat()) return kUnsat;
  if (context_->CanonicalizeConstraint(c2).unsat()) return kUnsat;

  // Recheck after canonicalization.
  if (!context_->VariableIsUnfixedRepresentative(var) ||
      !context_->CanBeUsedAsLiteral(var)) {
    return kOk;
  }
  if (!ExtractUniqueTwoConstraints(*context_, var, /*ignore_objective=*/true,
                                   &c1, &c2)) {
    return kOk;
  }
  if (!ConstraintIsAtMostOneOrExactlyOne(context_->Constraint(c1)) ||
      !ConstraintIsAtMostOneOrExactlyOne(context_->Constraint(c2))) {
    return kOk;
  }
  if (!context_->ConstraintIsCanonical(c1) ||
      !context_->ConstraintIsCanonical(c2)) {
    return kOk;
  }
  const int64_t cost =
      context_->VarToConstraints(var).contains(kObjectiveConstraint)
          ? context_->ObjectiveMap().at(var)
          : 0;
  const ConstraintProto& ct1 = context_->Constraint(c1);
  const ConstraintProto& ct2 = context_->Constraint(c2);

  // We can always sum the two constraints.
  // If var appears in one and not(var) in the other, the two terms cancel out
  // to one, so we still have an <= 1 (or eventually a ==1 (see below).
  //
  // Note that if the constraints are of size one, they can just be preprocessed
  // individually and just be removed. So we abort here as the code below
  // is incorrect if new_ct is an empty constraint.
  tmp_literals_.clear();
  int c1_ref = kint32min;
  if (AtMostOneOrExactlyOneLiterals(ct1).size() <= 1) return kOk;
  int c2_ref = kint32min;
  if (AtMostOneOrExactlyOneLiterals(ct2).size() <= 1) return kOk;
  for (const int lit : AtMostOneOrExactlyOneLiterals(ct1)) {
    if (PositiveRef(lit) == var) {
      c1_ref = lit;
    } else {
      tmp_literals_.push_back(lit);
    }
  }
  for (const int lit : AtMostOneOrExactlyOneLiterals(ct2)) {
    if (PositiveRef(lit) == var) {
      c2_ref = lit;
    } else {
      tmp_literals_.push_back(lit);
    }
  }
  DCHECK_NE(c1_ref, kint32min);
  DCHECK_NE(c2_ref, kint32min);
  if (c1_ref != NegatedRef(c2_ref)) return kOk;

  // If the cost is non-zero, we can use an exactly one to make it zero.
  // Use that exactly one in the postsolve to recover the value of var.
  int64_t cost_shift = 0;
  absl::Span<const int> literals;
  if (ct1.constraint_case() == ConstraintProto::kExactlyOne) {
    cost_shift = RefIsPositive(c1_ref) ? cost : -cost;
    literals = ct1.exactly_one().literals();
  } else if (ct2.constraint_case() == ConstraintProto::kExactlyOne) {
    cost_shift = RefIsPositive(c2_ref) ? cost : -cost;
    literals = ct2.exactly_one().literals();
  } else {
    // Dual argument. The one with a negative cost can be transformed to
    // an exactly one.
    // Tricky: if there is a cost, we don't want the objective to be
    // constraining to be able to do that.
    if (context_->params().keep_all_feasible_solutions_in_presolve()) {
      return kOk;
    }
    if (context_->params().keep_symmetry_in_presolve()) return kOk;
    if (cost != 0 && context_->ObjectiveDomainIsConstraining()) {
      return kOk;
    }

    if (RefIsPositive(c1_ref) == (cost < 0)) {
      cost_shift = RefIsPositive(c1_ref) ? cost : -cost;
      literals = ct1.at_most_one().literals();
    } else {
      cost_shift = RefIsPositive(c2_ref) ? cost : -cost;
      literals = ct2.at_most_one().literals();
    }
  }

  if (!context_->ShiftCostInExactlyOne(literals, cost_shift)) return kOk;
  DCHECK(!context_->ObjectiveMap().contains(var));
  context_->NewMappingConstraint(__FILE__, __LINE__)
      ->mutable_exactly_one()
      ->mutable_literals()
      ->Assign(literals.begin(), literals.end());

  // We can now replace the two constraint by a single one, and delete var!
  const int new_ct_index =
      context_->AddConstraint([&](ConstraintProto* new_ct) {
        if (ct1.constraint_case() == ConstraintProto::kExactlyOne &&
            ct2.constraint_case() == ConstraintProto::kExactlyOne) {
          for (const int lit : tmp_literals_) {
            new_ct->mutable_exactly_one()->add_literals(lit);
          }
        } else {
          // At most one here is enough: if all zero, we can satisfy one of the
          // two exactly one at postsolve.
          for (const int lit : tmp_literals_) {
            new_ct->mutable_at_most_one()->add_literals(lit);
          }
        }
      });

  context_->ClearConstraint(c1);
  context_->ClearConstraint(c2);

  context_->UpdateRuleStats(
      "at_most_one: resolved two constraints with opposite literal");
  context_->MarkVariableAsRemoved(var);

  DCHECK_NE(context_->Constraint(new_ct_index).constraint_case(),
            ConstraintProto::CONSTRAINT_NOT_SET);
  return constraint_presolver_->PresolveOneConstraint(new_ct_index);
}

// TODO(user): The hint might get lost if the encoding was created during
// the presolve.
FeasibilityStatus CpModelPresolver::ProcessVariablesOnlyUsedInEncoding() {
  // TODO(user): We can still remove the variable even if we want to keep
  // all feasible solutions for the cases when we have a full encoding.
  // Similarly this shouldn't break symmetry, but we do need to do it for all
  // symmetric variable at once.
  if (context_->params().keep_all_feasible_solutions_in_presolve()) {
    return kOk;
  }
  if (context_->params().keep_symmetry_in_presolve()) return kOk;

  // TODO(user): In fixed search, we disable this rule because we don't update
  // the search strategy, but for some strategy we could.
  if (context_->params().search_branching() == SatParameters::FIXED_SEARCH) {
    return kOk;
  }

  // For the corner case where a lot of variables are fixed/deleted and this is
  // called many time, it can make a big difference to skip variables that we
  // already know are not important.
  const int num_variables = context_->NumVariables();
  {
    DeterministicTimer<{.scale = 9.6e-09}> timer(
        time_limit_, std::max(0, num_variables - encoding_tmp_num_vars_));
    for (int var = encoding_tmp_num_vars_; var < num_variables; ++var) {
      encoding_tmp_vars_.push_back(var);
    }
  }
  encoding_tmp_num_vars_ = num_variables;

  int new_size = 0;
  {
    DeterministicTimer<{.scale = 3.6e-08, .offset = 2.7e-06}> outer_timer(
        time_limit_, encoding_tmp_vars_.size());
    for (const int var : encoding_tmp_vars_) {
      if (!context_->VariableIsUnfixedRepresentative(var)) continue;
      if (context_->CanBeUsedAsLiteral(var)) continue;
      encoding_tmp_vars_[new_size++] = var;

      const bool is_only_used_in_encoding_and_maybe_objective =
          context_->VariableIsOnlyUsedInEncodingAndMaybeInObjective(var);
      if (is_only_used_in_encoding_and_maybe_objective) {
        // Process variables only used in encoding.
        const int old_num_constraints = context_->NumConstraints();
        if (TryToReplaceVariableByItsEncoding(var, context_, solution_crush_)
                .unsat()) {
          return kUnsat;
        }

        // Presolve newly created constraints.
        for (int c = old_num_constraints; c < context_->NumConstraints(); ++c) {
          if (constraint_presolver_->PresolveOneConstraint(c).unsat()) {
            return kUnsat;
          }
        }
        continue;
      }

      // Note that we don't run this if is_only_used_in_encoding is true.
      const bool is_only_used_in_linear1 =
          context_->VariableIsOnlyUsedInLinear1AndOneExtraConstraint(var);
      if (is_only_used_in_linear1) {
        std::vector<int> linear1_constraints;
        int64_t coeff_in_objective = 0;
        int single_other_constraint = -1;
        bool in_more_than_one_other_constraint = false;
        for (const int c : context_->VarToConstraints(var)) {
          if (c >= 0) {
            const ConstraintProto& ct = context_->Constraint(c);
            if (ct.constraint_case() == ConstraintProto::kLinear &&
                ct.linear().vars().size() == 1 && ct.linear().vars(0) == var) {
              linear1_constraints.push_back(c);
              continue;
            }
          }
          if (c == kObjectiveConstraint) {
            coeff_in_objective = context_->ObjectiveMap().at(var);
          } else if (single_other_constraint == -1 && c >= 0) {
            // First "other" constraint.
            single_other_constraint = c;
          } else {
            // We have a second "other" constraint.
            single_other_constraint = -1;
            in_more_than_one_other_constraint = true;
          }
        }

        VariableEncodingLocalModel local_model{
            .var = var,
            .linear1_constraints = std::move(linear1_constraints),
            .variable_coeff_in_objective = coeff_in_objective,
            .var_in_more_than_one_constraint_outside_the_local_model =
                in_more_than_one_other_constraint,
            .single_constraint_using_the_var_outside_the_local_model =
                single_other_constraint,
        };

        if (MaybeTransferLinear1ToAnotherVariable(local_model, context_)
                .unsat()) {
          return kUnsat;
        }
        continue;
      }
    }
  }

  // Filter non-relevant variables.
  encoding_tmp_vars_.resize(new_size);
  return kOk;
}

// Moves all remaining unused non-representative affine variables to
// `mapping_model_`, and emits explicit equalities only for variables still
// pinned by test-only `kDummyConstraint`.
FeasibilityStatus CpModelPresolver::FinalizeAffineRelations() {
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  if (context_->WorkingModel().has_objective()) {
    if (context_->CanonicalizeObjective().unsat()) return kUnsat;
  }
  if (context_->CanonicalizeAssumptions().unsat()) return kUnsat;

  int64_t num_added = 0;
  for (int var = 0; var < context_->NumVariables(); ++var) {
    if (context_->IsFixed(var) || context_->VariableIsNotUsedAnymore(var)) {
      continue;
    }
    const AffineRelation::Relation r = context_->GetAffineRelation(var);
    if (r.representative == var) continue;
    if (context_->PropagateAffineRelation(var).unsat()) return kUnsat;
    if (context_->IsFixed(var)) continue;
    context_->RemoveNonRepresentativeAffineVariableIfUnused(var);
    if (context_->VariableIsNotUsedAnymore(var)) continue;

    // Only test-only dummy constraints can pin a non-representative affine
    // variable after canonicalization (assumptions are already mapped to their
    // affine representatives).
    DCHECK(absl::c_all_of(context_->VarToConstraints(var),
                          [this](int c) {
                            return c == kAffineRelationConstraint ||
                                   (c >= 0 &&
                                    context_->Constraint(c).constraint_case() ==
                                        ConstraintProto::kDummyConstraint);
                          }))
        << "Unexpected constraint still referencing non-representative var "
        << var;
    DCHECK(!context_->IsFixed(r.representative));
    ++num_added;
    context_->AddAffineRelationConstraint(var, r);
  }

  // Now that all non-representative affine variables have been moved to
  // `mapping_model_` (or emitted for test-only dummy constraints), remove the
  // special marker to have a proper constraint variable graph.
  context_->RemoveAllVariablesFromAffineRelationConstraint();
  if (num_added > 0) {
    SOLVER_LOG(logger_, num_added, " affine relations still in the model.");
  }
  return kOk;
}

// Re-add to the queue the constraints that touch a variable that changed.
FeasibilityStatus CpModelPresolver::ProcessChangedVariables(
    std::vector<bool>* in_queue, std::deque<int>* queue) {
  // TODO(user): Avoid reprocessing the constraints that changed the domain?
  if (time_limit_->LimitReached()) return kOk;
  in_queue->resize(context_->NumConstraints(), false);
  const std::vector<int>& vector_that_can_grow_during_iter =
      context_->ModifiedDomains();
  for (int i = 0; i < vector_that_can_grow_during_iter.size(); ++i) {
    DeterministicTimer<{.scale = 1.0e-07, .offset = 1.0e-07}> iter_timer(
        time_limit_, 1);
    const int v = vector_that_can_grow_during_iter[i];
    context_->ClearModifiedDomain(v);
    if (context_->VariableIsNotUsedAnymore(v)) continue;
    if (constraint_presolver_->PresolveAffineRelationIfAny(v).unsat()) {
      return kUnsat;
    }
    if (context_->VariableIsNotUsedAnymore(v)) continue;

    // TODO(user): Integrate these with TryToSimplifyDomain().
    if (constraint_presolver_->TryToSimplifyDomain(v).unsat()) return kUnsat;

    if (context_->CanonicalizeOneObjectiveVariable(v).unsat()) return kUnsat;

    in_queue->resize(context_->NumConstraints(), false);
    const int size_before = queue->size();
    {
      DeterministicTimer<{.scale = 1.4e-08, .offset = 8.2e-08}> ct_timer(
          time_limit_, context_->VarToConstraints(v).size());
      for (const int c : context_->VarToConstraints(v)) {
        if (c >= 0 && !(*in_queue)[c]) {
          (*in_queue)[c] = true;
          queue->push_back(c);
        }
      }
    }

    // Make sure the order is deterministic! because var_to_constraints[]
    // order changes from one run to the next.
    {
      const uint64_t n = queue->size() - size_before;
      DeterministicTimer<{.scale = 6.3e-09}> sort_timer(time_limit_,
                                                        n * absl::bit_width(n));
      std::sort(queue->begin() + size_before, queue->end());
    }
  }
  context_->ResetModifiedDomains();
  return kOk;
}

void CpModelPresolver::InitializeFixPointQueue(FixPointState* state) {
  state->max_num_operations =
      context_->params().debug_max_num_presolve_operations() > 0
          ? context_->params().debug_max_num_presolve_operations()
          : kint64max;

  // The queue of "active" constraints, initialized to the non-empty ones.
  state->in_queue.assign(context_->NumConstraints(), false);
  state->queue.clear();
  {
    DeterministicTimer<{.scale = 1.8e-08, .offset = 4.7e-08}> timer(
        time_limit_, state->in_queue.size());
    for (int c = 0; c < state->in_queue.size(); ++c) {
      if (context_->Constraint(c).constraint_case() !=
          ConstraintProto::CONSTRAINT_NOT_SET) {
        state->in_queue[c] = true;
        state->queue.push_back(c);
      }
    }
  }

  // When thinking about how the presolve works, it seems like a good idea to
  // process the "simple" constraints first in order to be more efficient.
  // In September 2019, experiment on the flatzinc problems shows no changes in
  // the results. We should actually count the number of rules triggered.
  if (context_->params().permute_presolve_constraint_order()) {
    std::shuffle(state->queue.begin(), state->queue.end(), context_->random());
  } else {
    if (state->queue.size() > context_->NumVariables()) {
      // We do a radix-sort if there are more constraints than variables, it can
      // be way faster when there is a lot of constraints.
      DeterministicTimer<{.scale = 2.7e-08, .offset = 7.1e-08}> timer(
          time_limit_, state->queue.size());
      CompactVectorVectorBuilder<int, int> builder;
      builder.ReserveNumItems(state->queue.size());
      for (const int c : state->queue) {
        builder.Add(context_->ConstraintToVars(c).size(), c);
      }
      CompactVectorVector<int, int> by_arity;
      by_arity.ResetFromBuilder(builder);
      state->queue.assign(by_arity.AllValuesSortedByKey().begin(),
                          by_arity.AllValuesSortedByKey().end());
    } else {
      // Normal sort.
      const uint64_t n = state->queue.size();
      DeterministicTimer<{.scale = 2.8e-08, .offset = 1.9e-07}> timer(
          time_limit_, n * absl::bit_width(n));
      std::sort(state->queue.begin(), state->queue.end(), [this](int a, int b) {
        const int score_a = context_->ConstraintToVars(a).size();
        const int score_b = context_->ConstraintToVars(b).size();
        return score_a < score_b || (score_a == score_b && a < b);
      });
    }
  }
}

FeasibilityStatus CpModelPresolver::DrainConstraintQueue(FixPointState* state) {
  while (!state->queue.empty()) {
    if (time_limit_->LimitReached()) break;
    if (context_->num_presolve_operations() > state->max_num_operations) break;
    const int c = state->queue.front();
    state->in_queue[c] = false;
    state->queue.pop_front();

    const int old_num_constraint = context_->NumConstraints();
    if (constraint_presolver_->PresolveOneConstraint(c).unsat()) {
      SOLVER_LOG(logger_, "Unsat after presolving constraint #", c,
                 " (warning, dump might be inconsistent): ",
                 ProtobufShortDebugString(context_->Constraint(c)));
      return kUnsat;
    }

    // Add to the queue any newly created constraints.
    const int new_num_constraints = context_->NumConstraints();
    if (new_num_constraints > old_num_constraint) {
      state->in_queue.resize(new_num_constraints, true);
      for (int new_c = old_num_constraint; new_c < new_num_constraints;
           ++new_c) {
        state->queue.push_back(new_c);
      }
    }
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::ProcessSmallDegreeVariables(
    FixPointState* state) {
  state->in_queue.resize(context_->NumConstraints(), false);
  const std::vector<int>& vector_that_can_grow_during_iter =
      context_->VarsWithReducedSmallDegree();
  for (int i = 0; i < vector_that_can_grow_during_iter.size(); ++i) {
    DeterministicTimer<{.scale = 7.2e-08, .offset = 7.2e-08}> iter_timer(
        time_limit_, 1);
    const int v = vector_that_can_grow_during_iter[i];
    if (context_->VariableIsNotUsedAnymore(v)) continue;

    // Remove the variable from the set to allow it to be pushed again.
    // This is necessary since a few affine logic needs to add the same
    // variable back to a second pass of processing.
    context_->ClearVarWithReducedSmallDegree(v);

    // Make sure all affine relations are propagated.
    // This also remove the relation if the degree is now one.
    if (constraint_presolver_->PresolveAffineRelationIfAny(v).unsat()) {
      return kUnsat;
    }

    const int degree = context_->VarToConstraints(v).size();
    if (degree == 0) continue;
    if (degree == 2 && LookAtVariableWithDegreeTwo(v).unsat()) return kUnsat;
    if (degree == 2 || degree == 3) {
      // Tricky: this function can add new constraint.
      if (ProcessVariableInTwoAtMostOrExactlyOne(v).unsat()) return kUnsat;
      state->in_queue.resize(context_->NumConstraints(), false);
      continue;
    }

    // Re-add to the queue constraints that have unique variables. Note that
    // to not enter an infinite loop, we call each (var, constraint) pair at
    // most once.
    if (degree != 1) continue;
    const int c = *context_->VarToConstraints(v).begin();
    if (c < 0) continue;

    // Note that to avoid bad complexity in problem like a TSP with just one
    // big constraint. we mark all the singleton variables of a constraint
    // even if this constraint is already in the queue.
    if (state->var_constraint_pair_already_called.contains(
            std::pair<int, int>(v, c))) {
      continue;
    }
    state->var_constraint_pair_already_called.insert({v, c});

    if (!state->in_queue[c]) {
      state->in_queue[c] = true;
      state->queue.push_back(c);
    }
  }
  context_->ResetVarsWithReducedSmallDegree();

  if (ProcessChangedVariables(&state->in_queue, &state->queue).unsat()) {
    return kUnsat;
  }
  if (state->queue.empty()) {
    DCHECK(!context_->HasUnusedAffineVariable());
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::ProcessEncodingOnlyVariables(
    FixPointState* state) {
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  if (context_->CanonicalizeObjective().unsat()) return kUnsat;
  if (context_->CanonicalizeAssumptions().unsat()) return kUnsat;
  if (ProcessVariablesOnlyUsedInEncoding().unsat()) return kUnsat;
  return ProcessChangedVariables(&state->in_queue, &state->queue);
}

FeasibilityStatus CpModelPresolver::RunDualBoundStrengthening(
    FixPointState* state) {
  // TODO(user): We can support assumptions but we need to not cut them out
  // of the feasible region.
  if (context_->params().keep_all_feasible_solutions_in_presolve()) return kOk;
  if (!context_->WorkingModel().assumptions().empty()) return kOk;

  // Exploits variables that can move freely in one direction, or that are
  // blocked by a single constraint in one direction.
  for (int i = 0; i < 10; ++i) {
    if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
    ++state->num_dual_strengthening;
    DualBoundStrengthening dual_bound_strengthening;
    dual_bound_strengthening.SetTimeLimit(time_limit_);
    ScanModelForDualBoundStrengthening(*context_, &dual_bound_strengthening);

    // TODO(user): Make sure that if we fix one variable, we fix its full
    // symmetric orbit. There should be no reason that we don't do that
    // though.
    if (dual_bound_strengthening.Strengthen(context_).unsat()) return kUnsat;
    if (ProcessChangedVariables(&state->in_queue, &state->queue).unsat()) {
      return kUnsat;
    }
    if (!state->queue.empty()) break;

    // It is possible we deleted some constraint, but the queue is empty.
    // In this case we redo a pass of dual bound strengthening as we might
    // perform more reductions.
    //
    // TODO(user): maybe we could reach fix point directly?
    if (dual_bound_strengthening.NumDeletedConstraints() == 0) break;
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::RunVarDomination(FixPointState* state) {
  // Dominance reasoning will likely break symmetry.
  // TODO(user): We can apply the ones that do not break any though, or the
  // operations that are safe.
  if (context_->params().keep_all_feasible_solutions_in_presolve()) return kOk;
  if (!context_->WorkingModel().assumptions().empty()) return kOk;
  if (context_->params().keep_symmetry_in_presolve()) return kOk;

  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger("DetectDominanceRelations", logger_, time_limit_);
  VarDomination var_dom;
  var_dom.SetTimeLimit(time_limit_);
  ScanModelForDominanceDetection(*context_, &var_dom);
  if (ExploitDominanceRelations(var_dom, context_).unsat()) return kUnsat;
  return ProcessChangedVariables(&state->in_queue, &state->queue);
}

FeasibilityStatus CpModelPresolver::PostFixPointConstraintSweep() {
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  // TODO(user): Also add deductions achieved during probing!
  //
  // TODO(user): ideally we should "wake-up" any constraint that contains an
  // absent interval in the main propagation loop above. But we currently don't
  // maintain such list.
  if (!time_limit_->LimitReached()) {
    const int num_constraints = context_->NumConstraints();
    TimeLimitCheckEveryNCalls bool_or_check_time_limit(100, time_limit_);
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = context_->Constraint(c);
      // We don't want to check the time limit at each "small" constraint as
      // there could be many.
      bool check_time_limit = false;

      switch (ct.constraint_case()) {
        case ConstraintProto::kInterval:
        case ConstraintProto::kNoOverlap:
        case ConstraintProto::kNoOverlap2D:
        case ConstraintProto::kCumulative:
        case ConstraintProto::kBoolOr:
          if (context_->CanonicalizeConstraint(c).unsat()) {
            return kUnsat;
          }
          break;
        default:
          break;
      }

      switch (ct.constraint_case()) {
        case ConstraintProto::kNoOverlap:
          // Filter out absent intervals.
          if (constraint_presolver_->PresolveNoOverlap(c).unsat()) {
            return kUnsat;
          }
          check_time_limit = true;
          break;
        case ConstraintProto::kNoOverlap2D:
          // Filter out absent intervals.
          if (constraint_presolver_->PresolveNoOverlap2D(c).unsat()) {
            return kUnsat;
          }
          check_time_limit = true;
          break;
        case ConstraintProto::kCumulative:
          // Filter out absent intervals.
          if (constraint_presolver_->PresolveCumulative(c).unsat()) {
            return kUnsat;
          }
          check_time_limit = true;
          break;
        case ConstraintProto::kBoolOr:
          if (ct.enforcement_literal().empty()) {
            // Try to infer domain reductions from clauses and the saved
            // "implies in domain" relations.
            for (const auto& pair :
                 context_->ProcessClauseDeductions(ct.bool_or().literals())) {
              bool modified = false;
              if (context_
                      ->IntersectDomainWith(pair.first, pair.second, &modified)
                      .unsat()) {
                return kUnsat;
              }
              if (modified) {
                context_->UpdateRuleStats(
                    "deductions: reduced variable domain");
              }
            }
            if (bool_or_check_time_limit.LimitReached())
              check_time_limit = true;
          }
          break;
        default:
          break;
      }
      if (check_time_limit && time_limit_->LimitReached()) break;
    }
  }

  context_->MarkDeductionProcessingAsDoneForNow();
  return kOk;
}

FeasibilityStatus CpModelPresolver::PresolveToFixPoint() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  FixPointState state;
  InitializeFixPointQueue(&state);

  // We put a hard limit on the number of loop to prevent some corner case with
  // propagation loops. Note that the limit is quite high so it shouldn't really
  // be reached in most situation.
  constexpr int kMaxNumLoops = 1000;
  for (; state.num_loops < kMaxNumLoops && !state.queue.empty();
       ++state.num_loops) {
    if (time_limit_->LimitReached()) break;
    if (context_->num_presolve_operations() > state.max_num_operations) break;

    // Empty the queue of single constraint presolve.
    if (DrainConstraintQueue(&state).unsat()) return kUnsat;
    if (ProcessSmallDegreeVariables(&state).unsat()) return kUnsat;
    if (!state.queue.empty()) continue;

    // Deal with integer variable only appearing in an encoding.
    if (ProcessEncodingOnlyVariables(&state).unsat()) return kUnsat;
    if (!state.queue.empty()) continue;

    // Perform dual reasoning. Start with the "faster" algo before dominance.
    if (RunDualBoundStrengthening(&state).unsat()) return kUnsat;
    if (!state.queue.empty()) continue;

    // Detect & exploit dominance between variables.
    // We do at most 2 dominance tests per PresolveToFixPoint() call since this
    // can be slow.
    // TODO(user): This can be slow, remove from fix-point loop?
    if (state.num_dominance_tests++ < 2) {
      if (RunVarDomination(&state).unsat()) return kUnsat;
      if (!state.queue.empty()) continue;
    }
  }

  // Second "pass" for transformations better done after all of the above and
  // that do not need a fix-point loop.
  if (PostFixPointConstraintSweep().unsat()) return kUnsat;

  logger.AddCounter("num_loops", state.num_loops);
  logger.AddCounter("num_dual_strengthening", state.num_dual_strengthening);
  return kOk;
}

// TODO(user): Use better heuristic?
//
// TODO(user): This is similar to what Bounded variable addition (BVA) does.
// By adding a new variable, enforcement => literals becomes
// enforcement => x => literals, and we have one clause + #literals implication
// instead of #literals clauses. What BVA does in addition is to use the same
// x for other enforcement list if the rhs literals are shared.
FeasibilityStatus CpModelPresolver::MergeClauses() {
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  // Constraint index that changed.
  std::vector<int> to_clean;

  // Keep a map from negation of enforcement_literal => bool_and ct index.
  absl::flat_hash_map<uint64_t, int> bool_and_map;

  // First loop over the constraint:
  // - Register already existing bool_and.
  // - score at_most_ones literals.
  // - Record bool_or.
  const int num_variables = context_->NumVariables();
  std::vector<int> bool_or_indices;
  std::vector<int64_t> literal_score(2 * num_variables, 0);
  const auto get_index = [](int ref) {
    return 2 * PositiveRef(ref) + (RefIsPositive(ref) ? 0 : 1);
  };

  int64_t num_collisions = 0;
  int64_t num_merges = 0;
  int64_t num_saved_literals = 0;
  ClauseWithOneMissingHasher hasher(context_->random());
  const int num_constraints = context_->NumConstraints();
  {
    DeterministicTimer2<{
        .scale1 = 2.2e-08, .scale2 = 8.5e-09, .offset = 1.6e-08}>
        timer(time_limit_);
    uint64_t work_done = 0;
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = context_->Constraint(c);
      if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
        if (ct.enforcement_literal().size() > 1) {
          // We need to sort the negated literals.
          const int enf_size = ct.enforcement_literal().size();
          work_done += enf_size;
          context_->ModifyConstraint(c, [](ConstraintProto* mutable_ct) {
            auto* mutable_enf = mutable_ct->mutable_enforcement_literal();
            std::sort(mutable_enf->begin(), mutable_enf->end(),
                      std::greater<int>());
          });
          const auto [it, inserted] = bool_and_map.insert(
              {hasher.HashOfNegatedLiterals(ct.enforcement_literal()), c});
          if (inserted) {
            to_clean.push_back(c);
          } else {
            // See if this is a true duplicate. If yes, merge rhs.
            const absl::Span<const int> s1(ct.enforcement_literal());
            const absl::Span<const int> s2(
                context_->Constraint(it->second).enforcement_literal());
            if (s1 == s2) {
              context_->UpdateRuleStats(
                  "bool_and: merged constraints with same enforcement");
              tmp_kept_literals_.assign(ct.bool_and().literals().begin(),
                                        ct.bool_and().literals().end());
              context_->ModifyConstraint(
                  it->second, [this](ConstraintProto* mutable_ct) {
                    mutable_ct->mutable_bool_and()->mutable_literals()->Add(
                        tmp_kept_literals_.begin(), tmp_kept_literals_.end());
                  });
              context_->ClearConstraint(c);
            }
          }
        }
        continue;
      }
      if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
        const int size = ct.at_most_one().literals().size();
        work_done += size;
        for (const int ref : ct.at_most_one().literals()) {
          literal_score[get_index(ref)] += size;
        }
        continue;
      }
      if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        const int size = ct.exactly_one().literals().size();
        work_done += size;
        for (const int ref : ct.exactly_one().literals()) {
          literal_score[get_index(ref)] += size;
        }
        continue;
      }

      if (ct.constraint_case() != ConstraintProto::kBoolOr) continue;

      // Both of these tests shouldn't happen, but we have them to be safe.
      if (!ct.enforcement_literal().empty()) continue;
      const int size = ct.bool_or().literals().size();
      if (size <= 2) continue;

      work_done += size;
      hasher.RegisterClause(c, ct.bool_or().literals());
      bool_or_indices.push_back(c);
    }
    timer.Advance(num_constraints, work_done);
  }

  for (const int c : bool_or_indices) {
    const ConstraintProto& ct = context_->Constraint(c);

    bool merged = false;
    if (logger.WorkLimitIsReached()) break;
    {
      DeterministicTimer<{.scale = 1.9e-08, .offset = 4.9e-08}> timer(
          time_limit_, ct.bool_or().literals().size());
      for (const int ref : ct.bool_or().literals()) {
        const uint64_t hash = hasher.HashWithout(c, ref);
        const auto it = bool_and_map.find(hash);
        if (it != bool_and_map.end()) {
          ++num_collisions;
          const int base_c = it->second;
          if (ClauseIsEnforcementImpliesLiteral(
                  ct.bool_or().literals(),
                  context_->Constraint(base_c).enforcement_literal(), ref)) {
            ++num_merges;
            num_saved_literals += ct.bool_or().literals().size() - 1;
            merged = true;
            context_->ModifyConstraint(
                base_c, [ref](ConstraintProto* mutable_ct) {
                  mutable_ct->mutable_bool_and()->add_literals(ref);
                });
            context_->ClearConstraint(c);
            break;
          }
        }
      }
    }

    if (!merged) {
      // heuristic: take first literal whose negation has highest score.
      DeterministicTimer<{.scale = 1.3e-08, .offset = 1.6e-07}> timer(
          time_limit_, ct.bool_or().literals().size());
      int best_ref = ct.bool_or().literals(0);
      int64_t best_score = literal_score[get_index(NegatedRef(best_ref))];
      for (const int ref : ct.bool_or().literals()) {
        const int64_t score = literal_score[get_index(NegatedRef(ref))];
        if (score > best_score) {
          best_ref = ref;
          best_score = score;
        }
      }

      const uint64_t hash = hasher.HashWithout(c, best_ref);
      const auto [_, inserted] = bool_and_map.insert({hash, c});
      if (inserted) {
        to_clean.push_back(c);
        tmp_kept_literals_.clear();
        for (const int lit : ct.bool_or().literals()) {
          if (lit == best_ref) continue;
          tmp_kept_literals_.push_back(NegatedRef(lit));
        }
        context_->ModifyConstraint(c, [&](ConstraintProto* mutable_ct) {
          mutable_ct->Clear();
          mutable_ct->mutable_enforcement_literal()->Assign(
              tmp_kept_literals_.begin(), tmp_kept_literals_.end());
          mutable_ct->mutable_bool_and()->add_literals(best_ref);
        });
      }
    }
  }

  // Retransform to bool_or bool_and with a single rhs.
  for (const int c : to_clean) {
    const ConstraintProto& ct = context_->Constraint(c);
    if (ct.bool_and().literals().size() > 1) {
      continue;
    }
    // We have a single bool_and, let's transform it back to a single bool_or.
    tmp_kept_literals_.clear();
    tmp_kept_literals_.push_back(ct.bool_and().literals(0));
    for (const int ref : ct.enforcement_literal()) {
      tmp_kept_literals_.push_back(NegatedRef(ref));
    }
    context_->ModifyConstraint(c, [this](ConstraintProto* mutable_ct) {
      mutable_ct->Clear();
      mutable_ct->mutable_bool_or()->mutable_literals()->Assign(
          tmp_kept_literals_.begin(), tmp_kept_literals_.end());
    });
  }

  logger.AddCounter("num_collisions", num_collisions);
  logger.AddCounter("num_merges", num_merges);
  logger.AddCounter("num_saved_literals", num_saved_literals);
  return kOk;
}

// =============================================================================
// Public API.
// =============================================================================

CpSolverStatus PresolveCpModel(PresolveContext* context,
                               std::vector<int>* postsolve_mapping) {
  CpModelPresolver presolver(context, postsolve_mapping);
  return presolver.Presolve();
}

CpModelPresolver::CpModelPresolver(PresolveContext* context,
                                   std::vector<int>* postsolve_mapping)
    : postsolve_mapping_(postsolve_mapping),
      context_(context),
      solution_crush_(context->solution_crush()),
      constraint_presolver_(std::make_unique<CpConstraintPresolver>(context)),
      logger_(context->logger()),
      time_limit_(context->time_limit()) {
  CHECK_NE(postsolve_mapping_, nullptr);
  CHECK_NE(time_limit_, nullptr);
}

CpSolverStatus CpModelPresolver::InfeasibleStatus() {
  if (logger_->LoggingIsEnabled()) context_->LogInfo();
  return CpSolverStatus::INFEASIBLE;
}

FeasibilityStatus CpModelPresolver::ExpandCpModelAndCanonicalizeConstraints() {
  if (ExpandCpModel(context_).unsat()) return kUnsat;
  return CanonicalizeConstraintsLazily();
}

FeasibilityStatus CpModelPresolver::CanonicalizeConstraintsLazily() {
  if (context_->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  DCHECK(context_->ModelProtoIsCanonical());
  return kOk;
}

FeasibilityStatus CpModelPresolver::PresolveInitialVariableDomains() {
  {
    DeterministicTimer<{.scale = 1.1e-07, .offset = 1.2e-07}> timer(
        time_limit_, context_->NumVariables());
    for (int var = 0; var < context_->NumVariables(); ++var) {
      if (context_->VariableIsNotUsedAnymore(var)) continue;
      if (constraint_presolver_->PresolveAffineRelationIfAny(var).unsat()) {
        return kUnsat;
      }

      // Try to canonicalize the domain, note that we should have detected all
      // affine relations before, so we don't recreate "canonical" variables
      // if they already exist in the model.
      if (constraint_presolver_->TryToSimplifyDomain(var).unsat()) {
        return kUnsat;
      }
    }
  }
  if (context_->CanonicalizeObjective().unsat()) return kUnsat;
  return context_->CanonicalizeAssumptions();
}

FeasibilityStatus CpModelPresolver::ExtractEncodingAndExpandModel() {
  if (context_->ModelIsExpanded()) return kOk;
  if (ExtractEncodingFromLinear().unsat()) return kUnsat;
  if (ExpandCpModelAndCanonicalizeConstraints().unsat()) return kUnsat;
  if (ConvertToBoolAnd().unsat()) return kUnsat;
  if (ProcessSetIntersections(context_, constraint_presolver_.get()).unsat()) {
    return kUnsat;
  }
  if (!context_->ModifiedDomains().empty() && PresolveToFixPoint().unsat()) {
    return kUnsat;
  }

  // Propagate and clean up affine relations created during expansion (such
  // as singleton value-element equivalences whose encoding constraints were
  // canonicalized to their representative), and re-evaluate variable
  // degrees because some presolve rules only run after expansion.
  const int num_vars = context_->NumVariables();
  DeterministicTimer<{.scale = 3.6e-08, .offset = 1.4e-07}> timer(time_limit_,
                                                                  num_vars);
  for (int var = 0; var < num_vars; ++var) {
    if (context_->VariableIsNotUsedAnymore(var)) continue;
    if (constraint_presolver_->PresolveAffineRelationIfAny(var).unsat()) {
      return kUnsat;
    }
    if (context_->VariableIsNotUsedAnymore(var)) continue;
    if (context_->VarToConstraints(var).size() <= 3) {
      context_->MarkVarWithReducedSmallDegree(var);
    }
  }
  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  return kOk;
}

FeasibilityStatus CpModelPresolver::SymmetryPresolve() {
  if (context_->params().symmetry_level() <= 0 || time_limit_->LimitReached()) {
    return kOk;
  }
  // Both kinds of duplications might introduce a lot of symmetries and we
  // want to do that before we even compute them.
  if (DetectDuplicateColumns().unsat()) return kUnsat;
  if (DetectDuplicateConstraints().unsat()) return kUnsat;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  if (context_->params().keep_symmetry_in_presolve()) {
    // If the presolve always keep symmetry, we compute it once and for all.
    //
    // Note that this will always create a "symmetry" message even if it is
    // empty. We use that to know that symmetry was computed, and there is
    // none.
    if (!context_->WorkingModel().has_symmetry()) {
      DetectAndAddSymmetryToProto(context_->params(), context_->WorkingModel(),
                                  context_->MutableWorkingModelSymmetry(),
                                  logger_, context_->time_limit());
    }
  } else if (!context_->params().keep_all_feasible_solutions_in_presolve()) {
    if (DetectAndExploitSymmetriesInPresolve(context_).unsat()) {
      return kUnsat;
    }
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::ExtractAtMostOneFromAllLinears() {
  // Extract redundant at most one constraint from the linear ones.
  //
  // TODO(user): more generally if we do some probing, the same relation will
  // be detected (and more). Also add an option to turn this off?
  //
  // TODO(user): instead of extracting at most one, extract pairwise conflicts
  // and add them to bool_and clauses? this is some sort of small scale
  // probing, but good for sat presolve and clique later?
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  const int old_size = context_->NumConstraints();
  DeterministicTimer<{.scale = 1.7e-08, .offset = 6.4e-08}> timer(time_limit_,
                                                                  old_size);
  for (int c = 0; c < old_size; ++c) {
    if (context_->Constraint(c).constraint_case() != ConstraintProto::kLinear) {
      continue;
    }
    ExtractAtMostOneFromLinear(c);
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::FindBigLinearOverlapInitial() {
  if (!context_->params().find_big_linear_overlap() ||
      context_->params().keep_symmetry_in_presolve()) {
    return kOk;
  }
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ActivityBoundHelper activity_amo_helper;
  activity_amo_helper.AddAllAtMostOnes(context_->WorkingModel());
  if (FindBigAtMostOneAndLinearOverlap(&activity_amo_helper).unsat()) {
    return kUnsat;
  }
  return FindBigVerticalLinearOverlap(&activity_amo_helper,
                                      /*min_saved_nz=*/1'000);
}

FeasibilityStatus CpModelPresolver::FindBigLinearOverlapFull() {
  // These operations might break symmetry. Or at the very least, the newly
  // created variable must be incorporated in the generators.
  if (!context_->params().find_big_linear_overlap() ||
      context_->params().keep_symmetry_in_presolve()) {
    return kOk;
  }
  if (FindAlmostIdenticalLinearConstraints().unsat()) return kUnsat;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;

  ActivityBoundHelper activity_amo_helper;
  activity_amo_helper.AddAllAtMostOnes(context_->WorkingModel());
  if (FindBigAtMostOneAndLinearOverlap(&activity_amo_helper).unsat()) {
    return kUnsat;
  }

  // Heuristic: vertical introduce smaller defining constraint and appear in
  // many constraints, so might be more constrained. We might also still
  // make horizontal rectangle with the variable introduced.
  if (FindBigVerticalLinearOverlap(&activity_amo_helper).unsat()) {
    return kUnsat;
  }
  return FindBigHorizontalLinearOverlap(&activity_amo_helper);
}

FeasibilityStatus CpModelPresolver::FilterSymmetryOrbits() {
  if (context_->WorkingModel().has_symmetry()) {
    FilterOrbitOnUnusedOrFixedVariables(context_->MutableWorkingModelSymmetry(),
                                        context_);
  }
  return kOk;
}

FeasibilityStatus CpModelPresolver::RemoveUnusedVariablesAndCompact() {
  // Sync the domains and initialize the mapping model variables.
  context_->WriteVariableDomainsToProto();

  // Starts the postsolve mapping model.
  fixed_postsolve_mapping_.clear();
  context_->InitializeMappingModelVariables(&fixed_postsolve_mapping_);

  // Remove all the unused variables from the presolved model.
  postsolve_mapping_->clear();
  std::vector<int> mapping(context_->NumVariables(), -1);
  int num_unused_variables = 0;
  for (int i = 0; i < context_->NumVariables(); ++i) {
    if (mapping[i] != -1) continue;  // Already mapped.
    if (context_->VariableWasRemoved(i)) continue;

    // Deal with unused variables.
    //
    // If the variable is not fixed, we have multiple feasible solutions for
    // this variable, so we can't remove it if we want all of them.
    if (context_->VariableIsNotUsedAnymore(i) &&
        (!context_->params().keep_all_feasible_solutions_in_presolve() ||
         context_->IsFixed(i))) {
      // Tricky. Variables that were not removed by a presolve rule should be
      // fixed first during postsolve, so that more complex postsolve rules
      // can use their values. One way to do that is to fix them here.
      //
      // We prefer to fix them to zero if possible.
      ++num_unused_variables;
      context_->FixMappingModelVariable(fixed_postsolve_mapping_[i],
                                        context_->DomainOf(i).SmallestValue());
      continue;
    }
    mapping[i] = postsolve_mapping_->size();
    postsolve_mapping_->push_back(fixed_postsolve_mapping_[i]);
  }
  context_->UpdateRuleStats(absl::StrCat("presolve: ", num_unused_variables,
                                         " unused variables removed."));

  MaybePermuteVariablesRandomly(mapping);

  RegisterExpandedLinMaxPostprocessor(mapping);

  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  const int old_size = postsolve_mapping_->size();
  context_->RemapVariablesAndReset(absl::MakeSpan(mapping), postsolve_mapping_);
  CHECK_EQ(old_size, postsolve_mapping_->size());
  context_->FinalizeMappingModelAssumptions();
  if (context_->lrat_proof_handler() != nullptr) {
    context_->lrat_proof_handler()->RemapBooleanVariables(
        absl::MakeSpan(*postsolve_mapping_));
  }

  // Compact all non-empty constraint at the beginning.
  context_->RemoveEmptyConstraints();
  return kOk;
}

FeasibilityStatus CpModelPresolver::FinalizeNoPresolveModel() {
  if (ExpandCpModelAndCanonicalizeConstraints().unsat()) return kUnsat;

  // We don't want to run postsolve when the presolve is disabled, but the
  // expansion might have added some constraints to the mapping model. To
  // restore correctness, we merge them with the working model before final
  // canonicalization.
  context_->MoveMappingConstraintsToWorkingModel();
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  DCHECK(context_->MappingModel().constraints().empty());

  context_->WriteHintToProto();

  // We still write back the canonical objective as we don't deal well
  // with uninitialized domain or duplicate variables.
  if (context_->WorkingModel().has_objective()) {
    if (context_->CanonicalizeObjective().unsat()) return kUnsat;
    context_->WriteObjectiveToProto();
  }

  // Make sure we also have an initialized mapping model as we use this for
  // filling the tightened variables. Even without presolve, we do some
  // trivial presolving during the initial copy of the model, and expansion
  // might do more.
  context_->WriteVariableDomainsToProto();
  context_->InitializeMappingModelVariables(&fixed_postsolve_mapping_);
  context_->FinalizeMappingModelAssumptions();

  context_->RemoveEmptyConstraints();
  return kOk;
}

FeasibilityStatus CpModelPresolver::FinalizeAndCompactVariables() {
  // The strategy variable indices will be remapped in
  // RemapVariablesAndReset(), but first we use the representative of the
  // affine relations for the variables that are not present anymore.
  context_->CanonicalizeSearchStrategy();

  // Sync the domains and initialize the mapping model variables.
  context_->WriteVariableDomainsToProto();

  // Starts the postsolve mapping model.
  context_->InitializeMappingModelVariables(&fixed_postsolve_mapping_);

  // Remove all the unused variables from the presolved model.
  postsolve_mapping_->clear();
  std::vector<int> mapping(context_->NumVariables(), -1);
  absl::flat_hash_map<int64_t, int> constant_to_index;
  int num_unused_variables = 0;
  {
    DeterministicTimer<{.scale = 3.9e-08, .offset = 7.9e-07}> timer(
        time_limit_, context_->NumVariables());
    for (int i = 0; i < context_->NumVariables(); ++i) {
      if (mapping[i] != -1) continue;  // Already mapped.

      if (context_->VariableWasRemoved(i)) {
        // Heuristic: If a variable is removed and has a representative that is
        // not, we "move" the representative to the spot of that variable in the
        // original order. This is to preserve any info encoded in the variable
        // order by the modeler.
        const int r = context_->GetAffineRelation(i).representative;
        if (mapping[r] == -1 && !context_->VariableIsNotUsedAnymore(r)) {
          mapping[r] = postsolve_mapping_->size();
          postsolve_mapping_->push_back(fixed_postsolve_mapping_[r]);
        }
        continue;
      }

      // Deal with unused variables.
      //
      // If the variable is not fixed, we have multiple feasible solutions for
      // this variable, so we can't remove it if we want all of them.
      if (context_->VariableIsNotUsedAnymore(i) &&
          (!context_->params().keep_all_feasible_solutions_in_presolve() ||
           context_->IsFixed(i))) {
        // Tricky. Variables that were not removed by a presolve rule should be
        // fixed first during postsolve, so that more complex postsolve rules
        // can use their values. One way to do that is to fix them here.
        //
        // We prefer to fix them to zero if possible.
        ++num_unused_variables;
        context_->FixMappingModelVariable(
            fixed_postsolve_mapping_[i], context_->DomainOf(i).SmallestValue());
        continue;
      }

      // Merge identical constant. Note that the only place were constant are
      // still left are in the circuit and route constraint for fixed arcs.
      if (context_->IsFixed(i)) {
        auto [it, inserted] = constant_to_index.insert(
            {context_->FixedValue(i), postsolve_mapping_->size()});
        if (!inserted) {
          mapping[i] = it->second;
          continue;
        }
      }

      mapping[i] = postsolve_mapping_->size();
      postsolve_mapping_->push_back(fixed_postsolve_mapping_[i]);
    }
  }
  context_->UpdateRuleStats(absl::StrCat("presolve: ", num_unused_variables,
                                         " unused variables removed."));

  MaybePermuteVariablesRandomly(mapping);

  RegisterExpandedLinMaxPostprocessor(mapping);

  DCHECK(context_->ConstraintVariableUsageIsConsistent());
  context_->WriteHintToProto();

  // Context shouldn't really be used after this since everything was remapped.
  const int old_size = postsolve_mapping_->size();
  context_->RemapVariablesAndReset(absl::MakeSpan(mapping), postsolve_mapping_);
  CHECK_EQ(old_size, postsolve_mapping_->size());
  context_->FinalizeMappingModelAssumptions();

  // Compact all non-empty constraint at the beginning.
  context_->RemoveEmptyConstraints();

  // Hack to display the number of deductions stored.
  if (context_->NumDeductions() > 0) {
    context_->UpdateRuleStats(
        absl::StrCat("deductions: ", context_->NumDeductions(), " stored"));
  }
  return kOk;
}

void CpModelPresolver::RegisterExpandedLinMaxPostprocessor(
    absl::Span<const int> mapping) {
  if (expanded_objective_lin_max_.empty()) return;
  SharedResponseManager* const shared_response =
      context_->shared_response_manager();
  if (shared_response == nullptr) {
    expanded_objective_lin_max_.clear();
    return;
  }

  struct RemappedLinMax {
    int target_var;
    int64_t target_coeff;  // +1 or -1.
    int64_t target_offset;
    struct Expr {
      std::vector<std::pair<int, int64_t>> terms;
      int64_t offset = 0;
    };
    std::vector<Expr> exprs;
  };

  std::vector<RemappedLinMax> remapped;
  remapped.reserve(expanded_objective_lin_max_.size());
  for (const LinearArgumentProto& lin_max : expanded_objective_lin_max_) {
    const LinearExpressionProto& target = lin_max.target();
    DCHECK(ExpressionContainsSingleRef(target));
    const int old_target_var = target.vars(0);
    const int new_target_var = mapping[old_target_var];
    if (new_target_var == -1 || context_->IsFixed(old_target_var)) continue;

    RemappedLinMax entry;
    entry.target_var = new_target_var;
    entry.target_coeff = target.coeffs(0);
    entry.target_offset = target.offset();
    DCHECK_EQ(std::abs(entry.target_coeff), 1);

    bool valid = true;
    for (const LinearExpressionProto& expr : lin_max.exprs()) {
      RemappedLinMax::Expr remapped_expr;
      if (LinearExpressionProtosAreEqual(expr, target)) {
        // `target = max(target, ...)` allows tightening `target` down to its
        // minimum feasible value `MinOf(target)`, but no lower.
        remapped_expr.offset = context_->MinOf(target);
        entry.exprs.push_back(std::move(remapped_expr));
        continue;
      }
      remapped_expr.offset = expr.offset();
      absl::flat_hash_map<int, int64_t> term_coeffs;
      for (int i = 0; i < expr.vars_size(); ++i) {
        int var = expr.vars(i);
        int64_t coeff = expr.coeffs(i);
        if (context_->VariableWasRemoved(var)) {
          const AffineRelation::Relation r = context_->GetAffineRelation(var);
          int64_t delta = 0;
          if (MulIntoOverflow(coeff, r.offset, &delta) ||
              AddIntoOverflow(delta, &remapped_expr.offset) ||
              MulIntoOverflow(coeff, r.coeff, &coeff)) {
            valid = false;
            break;
          }
          var = r.representative;
          if (context_->VariableWasRemoved(var)) {
            valid = false;
            break;
          }
        }
        if (coeff == 0) continue;
        if (context_->IsFixed(var)) {
          int64_t delta = 0;
          if (MulIntoOverflow(coeff, context_->FixedValue(var), &delta) ||
              AddIntoOverflow(delta, &remapped_expr.offset)) {
            valid = false;
            break;
          }
          continue;
        }
        if (var == old_target_var) {
          valid = false;
          break;
        }
        const int mapped_var = mapping[var];
        if (mapped_var == -1) {
          if (!context_->VariableIsNotUsedAnymore(var)) {
            valid = false;
            break;
          }
          // FinalizeAndCompactVariables() fixed this unused variable in
          // mapping_model_ to DomainOf(var).SmallestValue().
          int64_t delta = 0;
          if (MulIntoOverflow(coeff, context_->DomainOf(var).SmallestValue(),
                              &delta) ||
              AddIntoOverflow(delta, &remapped_expr.offset)) {
            valid = false;
            break;
          }
          continue;
        }
        auto [it, inserted] = term_coeffs.emplace(mapped_var, coeff);
        if (!inserted && AddIntoOverflow(coeff, &it->second)) {
          valid = false;
          break;
        }
      }
      if (!valid) break;
      // Verify that evaluating `remapped_expr` cannot overflow int64_t for any
      // assignment in variable domains, and collect terms in deterministic
      // order.
      remapped_expr.terms.reserve(term_coeffs.size());
      for (const auto& [mapped_var, coeff] : term_coeffs) {
        if (coeff != 0) remapped_expr.terms.emplace_back(mapped_var, coeff);
      }
      absl::c_sort(remapped_expr.terms);
      int64_t min_activity = remapped_expr.offset;
      int64_t max_activity = remapped_expr.offset;
      for (const auto& [mapped_var, coeff] : remapped_expr.terms) {
        const int orig_var = (*postsolve_mapping_)[mapped_var];
        const Domain& domain =
            context_->MappingModel().variables(orig_var).domain().empty()
                ? Domain::AllValues()
                : ReadDomainFromProto(
                      context_->MappingModel().variables(orig_var));
        int64_t prod_lb = 0;
        int64_t prod_ub = 0;
        if (MulIntoOverflow(coeff, domain.Min(), &prod_lb) ||
            MulIntoOverflow(coeff, domain.Max(), &prod_ub)) {
          valid = false;
          break;
        }
        if (prod_lb > prod_ub) std::swap(prod_lb, prod_ub);
        if (AddIntoOverflow(prod_lb, &min_activity) ||
            AddIntoOverflow(prod_ub, &max_activity)) {
          valid = false;
          break;
        }
      }
      if (!valid) break;
      entry.exprs.push_back(std::move(remapped_expr));
    }
    if (!valid || entry.exprs.empty()) continue;
    remapped.push_back(std::move(entry));
  }
  expanded_objective_lin_max_.clear();

  if (remapped.empty()) return;

  shared_response->AddPresolvedSolutionPostprocessor(
      [remapped = std::move(remapped)](std::vector<int64_t>* solution) {
        for (const RemappedLinMax& entry : remapped) {
          DCHECK_LT(entry.target_var, solution->size());
          int64_t max_val = std::numeric_limits<int64_t>::min();
          for (const RemappedLinMax::Expr& expr : entry.exprs) {
            int64_t val = expr.offset;
            for (const auto& [var, coeff] : expr.terms) {
              DCHECK_LT(var, solution->size());
              val += coeff * (*solution)[var];
            }
            max_val = std::max(max_val, val);
          }
          (*solution)[entry.target_var] =
              entry.target_coeff * (max_val - entry.target_offset);
        }
      });
}

namespace {

// Removes unenforced `bool_or` clauses that force at least one depot exit or
// entry arc when an active unenforced `routes` constraint already has at least
// one mandatory non-depot customer (a customer without an active self-loop).
FeasibilityStatus RemoveRedundantRoutesDepotClauses(PresolveContext* context,
                                                    TimeLimit* time_limit) {
  if (context->ConstraintsOfType(ConstraintProto::kRoutes).empty()) return kOk;
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  DCHECK(context->ModelProtoIsCanonical());
  const absl::Span<const int> routes_span =
      context->ConstraintsOfType(ConstraintProto::kRoutes);
  if (routes_span.empty()) return kOk;
  const std::vector<int> routes_cts(routes_span.begin(), routes_span.end());

  DeterministicTimer<{.scale = 1.5e-08}> timer(time_limit, routes_cts.size());
  absl::flat_hash_set<int> active_customers;
  absl::flat_hash_set<int> customers_with_self_loop;
  std::vector<int> depot_out_lits;
  std::vector<int> depot_in_lits;
  std::vector<int> candidates;

  for (const int c : routes_cts) {
    const ConstraintProto& ct = context->Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    const RoutesConstraintProto& routes = ct.routes();
    const int num_arcs = routes.literals_size();
    timer.Advance(num_arcs);

    active_customers.clear();
    customers_with_self_loop.clear();
    depot_out_lits.clear();
    depot_in_lits.clear();
    for (int i = 0; i < num_arcs; ++i) {
      const int lit = routes.literals(i);
      if (context->LiteralIsFalse(lit)) continue;
      const int tail = routes.tails(i);
      const int head = routes.heads(i);
      if (tail != 0) active_customers.insert(tail);
      if (head != 0) active_customers.insert(head);
      if (tail == head) {
        if (tail != 0) customers_with_self_loop.insert(tail);
      } else if (tail == 0) {
        depot_out_lits.push_back(lit);
      } else if (head == 0) {
        depot_in_lits.push_back(lit);
      }
    }

    bool has_mandatory_customer = false;
    for (const int node : active_customers) {
      if (!customers_with_self_loop.contains(node)) {
        has_mandatory_customer = true;
        break;
      }
    }
    if (!has_mandatory_customer) continue;

    for (std::vector<int>* lits : {&depot_out_lits, &depot_in_lits}) {
      if (lits->empty()) continue;
      gtl::STLSortAndRemoveDuplicates(lits);
      const absl::flat_hash_set<int>& rep_cts =
          context->VarToConstraints(PositiveRef((*lits)[0]));
      candidates.assign(rep_cts.begin(), rep_cts.end());
      for (const int cand : candidates) {
        if (cand < 0 || cand == c) continue;
        const ConstraintProto& or_ct = context->Constraint(cand);
        if (or_ct.constraint_case() != ConstraintProto::kBoolOr ||
            !or_ct.enforcement_literal().empty()) {
          continue;
        }
        const auto& or_lits = or_ct.bool_or().literals();
        DCHECK(absl::c_is_sorted(or_lits));
        if (std::includes(or_lits.begin(), or_lits.end(), lits->begin(),
                          lits->end())) {
          context->ClearConstraint(cand);
          context->UpdateRuleStats("routes: removed redundant depot bool_or");
        }
      }
    }
  }
  return kOk;
}

}  // namespace
// The presolve works as follow:
//
// First stage:
// We will process all active constraints until a fix point is reached. During
// this stage:
// - Variables will never be deleted, but their domain will be reduced.
// - Constraint will never be deleted (they will be marked as empty if needed).
// - New variables and new constraints can be added after the existing ones.
// - Constraints are added only when needed to the mapping_problem if they are
//   needed during the postsolve.
//
// Second stage:
// - All the variables domain will be copied to the mapping_model.
// - Everything will be remapped so that only the variables appearing in some
//   constraints will be kept and their index will be in [0, num_new_variables).
CpSolverStatus CpModelPresolver::Presolve() {
  // Initialize the initial context.working_model domains.
  //
  // Note that we did some basic presolving during the first copy of the model.
  // This is important since initializing the constraint <-> variable graph can
  // be costly, so better to remove trivially feasible constraint for instance.
  if (context_->InitializeNewDomains().unsat()) return InfeasibleStatus();
  context_->InitializeOriginalAssumptions();
  fixed_postsolve_mapping_.clear();

  if (context_->params().cp_model_presolve() &&
      context_->params().cp_model_pure_sat_presolve()) {
    context_->RegisterVariablesUsedInAssumptions();
    if (PresolvePureSatProblem().unsat()) return InfeasibleStatus();
    if (context_->lrat_proof_handler() == nullptr &&
        CanonicalizeConstraintsLazily().unsat()) {
      return InfeasibleStatus();
    }
    if (RemoveUnusedVariablesAndCompact().unsat()) return InfeasibleStatus();
    return LogAndValidatePresolvedModel();
  }

  // If the objective is a floating point one, we scale it.
  //
  // TODO(user): We should probably try to delay this even more. For that we
  // just need to isolate more the "dual" reduction that usually need to look at
  // the objective.
  if (context_->WorkingModel().has_floating_point_objective()) {
    if (!context_->ScaleFloatingPointObjective()) {
      SOLVER_LOG(logger_,
                 "The floating point objective cannot be scaled with enough "
                 "precision");
      return CpSolverStatus::MODEL_INVALID;
    }
  }

  if (time_limit_->LimitReached()) {
    return CpSolverStatus::UNKNOWN;
  }

  if (context_->InitializeNewDomains().unsat()) return InfeasibleStatus();
  if (!context_->solution_crush().SolutionIsLoaded()) {
    context_->LoadAndClampSolutionHint();
  }

  // If there is a large proportion of fixed variables, let's remap the model
  // before we start the actual presolve. This is useful for LNS in particular.
  if (MaybeRemoveFixedVariables().unsat()) {
    return InfeasibleStatus();
  }

  if (context_->InitializeNewDomains().unsat()) return InfeasibleStatus();
  context_->ReadObjectiveFromProto();
  if (context_->CanonicalizeObjective().unsat()) return InfeasibleStatus();

  context_->RegisterVariablesUsedInAssumptions();
  DCHECK(context_->ConstraintVariableUsageIsConsistent());

  // If presolve is false, just run expansion.
  if (!context_->params().cp_model_presolve()) {
    if (FinalizeNoPresolveModel().unsat()) return InfeasibleStatus();
    return LogAndValidatePresolvedModel();
  }

  // Presolve all variable domains once. The PresolveToFixPoint() function will
  // only reprocess domains that changed.
  if (PresolveInitialVariableDomains().unsat()) return InfeasibleStatus();

  // Convert standard encoded formulations into native CP-SAT constraints
  // early, before presolve rewrites variable relations or clauses.
  if (ConvertEncodedConstraints(context_, logger_, time_limit_).unsat()) {
    return InfeasibleStatus();
  }

  // Main propagation loop.
  for (int iter = 0; iter < context_->params().max_presolve_iterations();
       ++iter) {
    if (time_limit_->LimitReached()) break;
    context_->UpdateRuleStats("presolve: iteration");
    const int64_t old_num_presolve_op = context_->num_presolve_operations();

    // Propagate the objective.
    if (PropagateObjective().unsat()) return InfeasibleStatus();

    // TODO(user): The presolve transformations we do after this is called might
    // result in even more presolve if we were to call this again! improve the
    // code. See for instance plusexample_6_sat.fzn where represolving the
    // presolved problem reduces it even more.
    if (PresolveToFixPoint().unsat()) return InfeasibleStatus();
    DCHECK(context_->ConstraintVariableUsageIsConsistent());

    // Call expansion.
    if (ExtractEncodingAndExpandModel().unsat()) return InfeasibleStatus();

    // We run the symmetry before more complex presolve rules as many of them
    // are heuristic based and might break the symmetry present in the original
    // problems. This happens for example on the flatzinc wordpress problem.
    //
    // TODO(user): Decide where is the best place for this.
    //
    // TODO(user): try not to break symmetry in our clique extension or other
    // more advanced presolve rule? Ideally we could even exploit them. But in
    // this case, it is still good to compute them early.
    if (SymmetryPresolve().unsat()) return InfeasibleStatus();

    // Runs SAT specific presolve on the pure-SAT part of the problem.
    // Note that because this can only remove/fix variable not used in the other
    // part of the problem, there is no need to redo more presolve afterwards.
    if (context_->params().cp_model_use_sat_presolve() &&
        !time_limit_->LimitReached()) {
      if (PresolvePureSatPart().unsat()) return InfeasibleStatus();
    }

    if (iter == 0) {
      if (ExtractAtMostOneFromAllLinears().unsat()) return InfeasibleStatus();
      if (RemoveRedundantRoutesDepotClauses(context_, time_limit_).unsat()) {
        return InfeasibleStatus();
      }
    }

    if (context_->params().cp_model_probing_level() > 0) {
      if (!time_limit_->LimitReached()) {
        if (Probe().unsat()) return InfeasibleStatus();
        if (PresolveToFixPoint().unsat()) return InfeasibleStatus();
      }
    } else {
      if (TransformIntoMaxCliques().unsat()) return InfeasibleStatus();
    }

    // Deal with pairs of constraints.
    //
    // TODO(user): revisit when different transformation appear.
    // TODO(user): merge this code instead of doing many passes?
    //
    // Some of the rules below (the coefficient reduction using an included
    // exactly_one in ProcessSetPPC(), or the sparsification of a superset
    // constraint in DetectDominatedLinearConstraints()) alter a few columns of
    // big linear constraints, which prevents the detection of large common
    // vertical rectangles afterwards. So we first look for the big ones only.
    // See FindBigVerticalLinearOverlap() for the kind of structure this is
    // important for.
    if (FindBigLinearOverlapInitial().unsat()) return InfeasibleStatus();
    if (ProcessAtMostOneAndLinear().unsat()) return InfeasibleStatus();
    if (DetectDuplicateConstraints().unsat()) return InfeasibleStatus();
    if (DetectComplementaryLinMaxConstraints().unsat()) {
      return InfeasibleStatus();
    }
    if (DetectDuplicateConstraintsWithDifferentEnforcements().unsat()) {
      return InfeasibleStatus();
    }
    if (DetectUnenforcedEnforcedLinearPair().unsat()) {
      return InfeasibleStatus();
    }
    if (DetectDominatedLinearConstraints().unsat()) return InfeasibleStatus();
    if (DetectLinearRedundantUnderKnapsack().unsat()) {
      return InfeasibleStatus();
    }
    if (DetectDifferentVariables().unsat()) return InfeasibleStatus();
    if (ProcessSetPPC().unsat()) return InfeasibleStatus();
    if (TransformClausesToExactlyOne().unsat()) return InfeasibleStatus();
    if (iter == 0 && !context_->params().keep_symmetry_in_presolve() &&
        ConvertEncodedConstraints(context_, logger_, time_limit_).unsat()) {
      return InfeasibleStatus();
    }
    if (RemoveRedundantRoutesDepotClauses(context_, time_limit_).unsat()) {
      return InfeasibleStatus();
    }
    if (SplitNoOverlapAndCumulativeConstraints().unsat()) {
      return InfeasibleStatus();
    }

    if (!time_limit_->LimitReached() &&
        context_->params().detect_encoded_complex_domain()) {
      if (DetectEncodedComplexDomains().unsat()) {
        return InfeasibleStatus();
      }
    }

    if (FindBigLinearOverlapFull().unsat()) return InfeasibleStatus();

    // We do that after the duplicate, SAT and SetPPC constraints.
    if (!time_limit_->LimitReached()) {
      // Merge clauses that differ in just one literal.
      // Heuristic use at_most_one to try to tighten the initial LP Relaxation.
      if (MergeClauses().unsat()) return InfeasibleStatus();
      if (/*DISABLES CODE*/ (false) && DetectIncludedEnforcement().unsat()) {
        return InfeasibleStatus();
      }
    }

    // The TransformIntoMaxCliques() call above transforms all bool_and into
    // at-most-one of size 2. This does the reverse and merges them.
    if (ConvertToBoolAnd().unsat()) return InfeasibleStatus();

    // Call the main presolve to remove the fixed variables and do more
    // deductions.
    if (PresolveToFixPoint().unsat()) return InfeasibleStatus();

    // Exit the loop if no operations were performed.
    //
    // TODO(user): try to be smarter and avoid looping again if little changed.
    const int64_t num_ops =
        context_->num_presolve_operations() - old_num_presolve_op;
    if (num_ops == 0) break;
    if (iter + 1 < context_->params().max_presolve_iterations()) {
      context_->MaybeCompactEmptyConstraints(/*num_to_add=*/0);
    }
  }

  if (time_limit_->LimitReached()) {
    return CpSolverStatus::UNKNOWN;
  }

  if (MergeNoOverlapConstraints().unsat()) return InfeasibleStatus();
  if (MergeNoOverlap2DConstraints().unsat()) return InfeasibleStatus();

  // Tries to spread the objective amongst many variables.
  if (context_->WorkingModel().has_objective() &&
      !context_->params().keep_symmetry_in_presolve()) {
    if (ExpandObjective().unsat()) return InfeasibleStatus();

    // If we have fixed variables or created new affine relations, there
    // might be more things to presolve.
    if (!context_->ModifiedDomains().empty()) {
      if (PresolveToFixPoint().unsat()) return InfeasibleStatus();
    }
    if (ExpandLinMaxInObjective().unsat()) return InfeasibleStatus();
    if (ShiftObjectiveWithExactlyOnes().unsat()) return InfeasibleStatus();
  }

  // Now that everything that could possibly be fixed was fixed, make sure all
  // constraints are canonicalized before final expansion and affine encoding.
  if (CanonicalizeConstraintsLazily().unsat()) return InfeasibleStatus();

  // Take care of linear constraints with a complex rhs.
  FinalExpansionForLinearConstraint(context_);

  // Finalize any remaining unused non-representative affine variables.
  if (FinalizeAffineRelations().unsat()) return InfeasibleStatus();

  // Some vars may have been fixed by FinalizeAffineRelations() (or by
  // CanonicalizeObjective() itself). Re-canonicalize both the objective and any
  // newly dirty constraints before filtering symmetries, canonicalizing the
  // search strategy, and writing variable domains to the proto.
  while (true) {
    if (context_->WorkingModel().has_objective()) {
      if (context_->CanonicalizeObjective().unsat()) return InfeasibleStatus();
    }
    if (!context_->NeedsCanonicalization()) break;
    if (context_->CanonicalizeConstraintsLazily().unsat()) {
      return InfeasibleStatus();
    }
  }
  if (context_->WorkingModel().has_objective()) {
    context_->WriteObjectiveToProto();
    DCHECK(absl::c_all_of(
        context_->WorkingModel().objective().vars(),
        [ctx = context_](int var) { return !ctx->IsFixed(var); }));
  }

  // If we have symmetry information, let's filter it.
  if (FilterSymmetryOrbits().unsat()) return InfeasibleStatus();
  if (FinalizeAndCompactVariables().unsat()) return InfeasibleStatus();

  return LogAndValidatePresolvedModel();
}

void CpModelPresolver::MaybePermuteVariablesRandomly(
    std::vector<int>& mapping) {
  if (!context_->params().permute_variable_randomly()) return;
  // The mapping might merge variable, so we have to be careful here.
  const int n = postsolve_mapping_->size();
  std::vector<int> perm(n);
  std::iota(perm.begin(), perm.end(), 0);
  std::shuffle(perm.begin(), perm.end(), context_->random());
  for (int i = 0; i < context_->NumVariables(); ++i) {
    if (mapping[i] != -1) mapping[i] = perm[mapping[i]];
  }
  std::vector<int> new_postsolve_mapping(n);
  for (int i = 0; i < n; ++i) {
    new_postsolve_mapping[perm[i]] = (*postsolve_mapping_)[i];
  }
  *postsolve_mapping_ = std::move(new_postsolve_mapping);
}

CpSolverStatus CpModelPresolver::LogAndValidatePresolvedModel() {
  // Stats and checks.
  if (logger_->LoggingIsEnabled()) {
    context_->LogInfo();
    LogConstraintEncodingSummary(*context_, logger_);
  }

  // This is not supposed to happen, and is more indicative of an error than an
  // INVALID model. But for our no-overflow preconditions, we might run into bad
  // situation that causes the final model to be invalid.
  {
    const std::string error = ValidateCpModel(
        context_->WorkingModel(), CpModelValidationMode::kPresolvedModel);
    if (!error.empty()) {
      SOLVER_LOG(logger_, "Error while validating postsolved model: ", error);
      return CpSolverStatus::MODEL_INVALID;
    }
  }
  {
    const std::string error = ValidateCpModel(
        context_->MappingModel(), CpModelValidationMode::kMappingModel);
    if (!error.empty()) {
      SOLVER_LOG(logger_,
                 "Error while validating mapping_model model: ", error);
      return CpSolverStatus::MODEL_INVALID;
    }
  }
  const bool lrat_mode = context_->lrat_proof_handler() != nullptr &&
                         (!context_->params().cp_model_presolve() ||
                          context_->params().cp_model_pure_sat_presolve());
  DCHECK(ModelProtoIsCanonical(context_->WorkingModel(), lrat_mode));
  DCHECK_EQ(context_->WorkingModel().assumptions_size(),
            context_->MappingModel().assumptions_size());

  return CpSolverStatus::UNKNOWN;
}

FeasibilityStatus CpModelPresolver::MaybeRemoveFixedVariables() {
  fixed_postsolve_mapping_.clear();
  if (!context_->params().remove_fixed_variables_early()) return kOk;
  if (!context_->params().cp_model_presolve()) return kOk;

  // This is supposed to be already called, but it is a no-opt if this was the
  // case, and it comment nicely that we do require domains to be up to date
  // in the context.
  if (context_->InitializeNewDomains().unsat()) return kUnsat;

  // Initialize the mapping to remove all fixed variables.
  const int num_vars = context_->NumVariables();
  std::vector<int> mapping(num_vars, -1);
  {
    DeterministicTimer<{.scale = 1.4e-08}> timer(time_limit_, num_vars);
    for (int i = 0; i < num_vars; ++i) {
      if (context_->IsFixed(i)) continue;
      mapping[i] = fixed_postsolve_mapping_.size();
      fixed_postsolve_mapping_.push_back(i);
    }
  }

  // Let's only do this if the proportion of fixed variables is large enough.
  const int num_fixed = num_vars - fixed_postsolve_mapping_.size();
  if (num_fixed < 1000 || num_fixed * 2 <= num_vars) {
    fixed_postsolve_mapping_.clear();
    return kOk;
  }

  // TODO(user): Right now the copy does not remove fixed variables from the
  // objective, but ReadObjectiveFromProto() does it. Maybe we should just not
  // copy them in the first place.
  if (context_->WorkingModel().has_objective()) {
    context_->ReadObjectiveFromProto();
    if (context_->CanonicalizeObjective().unsat()) return kUnsat;
    if (PropagateObjective().unsat()) return kUnsat;
    context_->WriteObjectiveToProto();
  }

  // Copy the current domains into the mapping model.
  // Note that we are not sure the domain where properly written.
  context_->SnapshotVariablesToMappingModel();

  SOLVER_LOG(logger_, "Large number of fixed variables ",
             FormatCounter(num_fixed), " / ", FormatCounter(num_vars),
             ", doing a first remapping phase to go down to ",
             FormatCounter(fixed_postsolve_mapping_.size()), " variables.");

  // Perform the actual mapping and reset the context; the caller re-reads the
  // new domains. Note that this might re-add fixed variables that are still
  // used.
  const int old_size = fixed_postsolve_mapping_.size();
  context_->RemapVariablesAndReset(absl::MakeSpan(mapping),
                                   &fixed_postsolve_mapping_);
  if (fixed_postsolve_mapping_.size() > old_size) {
    const int new_extra = fixed_postsolve_mapping_.size() - old_size;
    SOLVER_LOG(logger_, "TODO: ", new_extra,
               " fixed variables still required in the model!");
  }
  return kOk;
}

namespace {

// We ignore all the fields but the linear expression.
ConstraintProto CopyObjectiveForDuplicateDetection(
    const CpObjectiveProto& objective) {
  ConstraintProto copy;
  *copy.mutable_linear()->mutable_vars() = objective.vars();
  *copy.mutable_linear()->mutable_coeffs() = objective.coeffs();
  return copy;
}

struct ConstraintHashForDuplicateDetection {
  const CpModelProto& cp_model;
  bool ignore_enforcement;
  bool ignore_linear_domain;
  bool ignore_target_of_expression;
  ConstraintProto objective_constraint;

  ConstraintHashForDuplicateDetection(const CpModelProto* working_model,
                                      bool ignore_enforcement,
                                      bool ignore_linear_domain,
                                      bool ignore_target_of_expression)
      : cp_model(*working_model),
        ignore_enforcement(ignore_enforcement),
        ignore_linear_domain(ignore_linear_domain),
        ignore_target_of_expression(ignore_target_of_expression),
        objective_constraint(
            CopyObjectiveForDuplicateDetection(cp_model.objective())) {}

  // We hash our mostly frequently used constraint directly without extra memory
  // allocation. We revert to a generic code using proto serialization for the
  // others.
  std::size_t operator()(int ct_idx) const {
    const ConstraintProto& ct = ct_idx == kObjectiveConstraint
                                    ? objective_constraint
                                    : cp_model.constraints(ct_idx);
    const std::pair<ConstraintProto::ConstraintCase, absl::Span<const int>>
        type_and_enforcement = {ct.constraint_case(),
                                ignore_enforcement
                                    ? absl::Span<const int>()
                                    : absl::MakeSpan(ct.enforcement_literal())};
    const auto hash_expr = [](size_t h, const LinearExpressionProto& expr) {
      return absl::HashOf(h, absl::MakeSpan(expr.vars()),
                          absl::MakeSpan(expr.coeffs()), expr.offset());
    };
    const auto hash_linear_argument = [&](const LinearArgumentProto& arg) {
      size_t h = absl::HashOf(type_and_enforcement);
      if (!ignore_target_of_expression) {
        h = hash_expr(h, arg.target());
      }
      h = absl::HashOf(h, arg.exprs_size());
      for (const LinearExpressionProto& expr : arg.exprs()) {
        h = hash_expr(h, expr);
      }
      return h;
    };
    switch (ct.constraint_case()) {
      case ConstraintProto::kLinear:
        if (ignore_linear_domain) {
          // We ignore domain for linear constraint, because if the rest of the
          // constraint is the same we can just intersect them.
          return absl::HashOf(type_and_enforcement,
                              absl::MakeSpan(ct.linear().vars()),
                              absl::MakeSpan(ct.linear().coeffs()));
        } else {
          return absl::HashOf(type_and_enforcement,
                              absl::MakeSpan(ct.linear().vars()),
                              absl::MakeSpan(ct.linear().coeffs()),
                              absl::MakeSpan(ct.linear().domain()));
        }
      case ConstraintProto::kBoolAnd:
        return absl::HashOf(type_and_enforcement,
                            absl::MakeSpan(ct.bool_and().literals()));
      case ConstraintProto::kBoolOr:
        return absl::HashOf(type_and_enforcement,
                            absl::MakeSpan(ct.bool_or().literals()));
      case ConstraintProto::kAtMostOne:
        return absl::HashOf(type_and_enforcement,
                            absl::MakeSpan(ct.at_most_one().literals()));
      case ConstraintProto::kExactlyOne:
        return absl::HashOf(type_and_enforcement,
                            absl::MakeSpan(ct.exactly_one().literals()));
      case ConstraintProto::kBoolXor:
        return absl::HashOf(type_and_enforcement,
                            absl::MakeSpan(ct.bool_xor().literals()));
      case ConstraintProto::kInterval:
        return absl::HashOf(type_and_enforcement,
                            absl::MakeSpan(ct.interval().start().vars()),
                            absl::MakeSpan(ct.interval().start().coeffs()),
                            ct.interval().start().offset(),
                            absl::MakeSpan(ct.interval().size().vars()),
                            absl::MakeSpan(ct.interval().size().coeffs()),
                            ct.interval().size().offset(),
                            absl::MakeSpan(ct.interval().end().vars()),
                            absl::MakeSpan(ct.interval().end().coeffs()),
                            ct.interval().end().offset());
      case ConstraintProto::kIntProd:
        return hash_linear_argument(ct.int_prod());
      case ConstraintProto::kLinMax:
        return hash_linear_argument(ct.lin_max());
      case ConstraintProto::kIntDiv:
        return hash_linear_argument(ct.int_div());
      case ConstraintProto::kIntMod:
        return hash_linear_argument(ct.int_mod());
      case ConstraintProto::kAllDiff: {
        size_t h =
            absl::HashOf(type_and_enforcement, ct.all_diff().exprs_size());
        for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
          h = hash_expr(h, expr);
        }
        return h;
      }
      default:
        ConstraintProto copy = ct;
        copy.clear_name();
        if (ignore_enforcement) {
          copy.mutable_enforcement_literal()->Clear();
        }
        // TODO(user): Hash directly.
        return absl::HashOf(copy.SerializeAsString());
    }
  }
};

struct ConstraintEqForDuplicateDetection {
  const CpModelProto& cp_model;
  bool ignore_enforcement;
  bool ignore_linear_domain;
  bool ignore_target_of_expression;
  ConstraintProto objective_constraint;

  ConstraintEqForDuplicateDetection(const CpModelProto* working_model,
                                    bool ignore_enforcement,
                                    bool ignore_linear_domain,
                                    bool ignore_target_of_expression)
      : cp_model(*working_model),
        ignore_enforcement(ignore_enforcement),
        ignore_linear_domain(ignore_linear_domain),
        ignore_target_of_expression(ignore_target_of_expression),
        objective_constraint(
            CopyObjectiveForDuplicateDetection(cp_model.objective())) {}

  bool operator()(int a, int b) const {
    if (a == b) {
      return true;
    }
    const ConstraintProto& ct_a = a == kObjectiveConstraint
                                      ? objective_constraint
                                      : cp_model.constraints(a);
    const ConstraintProto& ct_b = b == kObjectiveConstraint
                                      ? objective_constraint
                                      : cp_model.constraints(b);
    return AreConstraintsEqualForDuplicateDetection(
        ct_a, ct_b, ignore_enforcement, ignore_linear_domain,
        ignore_target_of_expression);
  }
};

}  // namespace

std::vector<std::pair<int, int>> FindDuplicateConstraints(
    const CpModelProto& model_proto, bool ignore_enforcement,
    bool ignore_linear_domain, bool ignore_target_of_expression,
    TimeLimit* time_limit) {
  std::vector<std::pair<int, int>> result;

  // We use a map hash that uses the underlying constraint to compute the hash
  // and the equality for the indices.
  absl::flat_hash_map<int, int, ConstraintHashForDuplicateDetection,
                      ConstraintEqForDuplicateDetection>
      equiv_constraints(model_proto.constraints_size(),
                        ConstraintHashForDuplicateDetection{
                            &model_proto, ignore_enforcement,
                            ignore_linear_domain, ignore_target_of_expression},
                        ConstraintEqForDuplicateDetection{
                            &model_proto, ignore_enforcement,
                            ignore_linear_domain, ignore_target_of_expression});

  // Create a special representative for the linear objective.
  if (model_proto.has_objective() && !ignore_enforcement) {
    equiv_constraints[kObjectiveConstraint] = kObjectiveConstraint;
  }

  const int num_constraints = model_proto.constraints().size();
  DeterministicTimer2<{.scale1 = 1.5e-08, .scale2 = 2.0e-07}> timer(time_limit);
  const size_t initial_size = equiv_constraints.size();
  for (int c = 0; c < num_constraints; ++c) {
    const auto type = model_proto.constraints(c).constraint_case();
    if (type == ConstraintProto::CONSTRAINT_NOT_SET) continue;

    // Nothing we will presolve in this case.
    if (ignore_enforcement && type == ConstraintProto::kBoolAnd) continue;

    const auto [it, inserted] = equiv_constraints.insert({c, c});
    if (it->second != c) {
      // Already present!
      result.push_back({c, it->second});
    }
  }
  timer.Advance(num_constraints,
                (equiv_constraints.size() - initial_size) + result.size());

  return result;
}

FeasibilityStatus CpModelPresolver::DetectUnenforcedEnforcedLinearPair() {
  if (time_limit_->LimitReached()) return kOk;
  if (CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger logger(__FUNCTION__, logger_, time_limit_);

  const CpModelProto& model_proto = context_->WorkingModel();
  const int num_constraints = model_proto.constraints().size();

  // Quick check.
  int num_enforced_linear = 0;
  int num_unenforced_linear = 0;
  {
    DeterministicTimer<{.scale = 1.4e-08, .offset = 1.6e-08}> timer(
        time_limit_);
    for (int c = 0; c < num_constraints; ++c) {
      const auto type = model_proto.constraints(c).constraint_case();
      if (type != ConstraintProto::kLinear) continue;
      if (model_proto.constraints(c).enforcement_literal().empty()) {
        ++num_unenforced_linear;
      } else {
        ++num_enforced_linear;
      }
    }
    timer.Advance(num_constraints);
  }
  if (num_enforced_linear == 0 || num_unenforced_linear == 0) return kOk;
  logger.AddCounter("num_enforced", num_enforced_linear);
  logger.AddCounter("num_unenforced", num_unenforced_linear);

  // We use a map hash that uses the underlying constraint to compute the hash
  // and the equality for the indices.
  const bool ignore_enforcement = true;
  const bool ignore_linear_domain = true;
  const bool ignore_target_of_expression = false;
  absl::flat_hash_map<int, int, ConstraintHashForDuplicateDetection,
                      ConstraintEqForDuplicateDetection>
      equiv_constraints(model_proto.constraints_size(),
                        ConstraintHashForDuplicateDetection{
                            &model_proto, ignore_enforcement,
                            ignore_linear_domain, ignore_target_of_expression},
                        ConstraintEqForDuplicateDetection{
                            &model_proto, ignore_enforcement,
                            ignore_linear_domain, ignore_target_of_expression});

  // First pass, add all non-enforced linear.
  {
    DeterministicTimer<{.scale = 2.4e-08}> timer(time_limit_, num_constraints);
    for (int c = 0; c < num_constraints; ++c) {
      const auto type = model_proto.constraints(c).constraint_case();
      if (type != ConstraintProto::kLinear) continue;
      if (!model_proto.constraints(c).enforcement_literal().empty()) continue;
      equiv_constraints.insert({c, c});
    }
  }

  // Second pass. Find identical enforced constraint.
  int num_changes = 0;
  {
    DeterministicTimer<{.scale = 2.5e-08}> timer(time_limit_);
    for (int c = 0; c < num_constraints; ++c) {
      const auto type = model_proto.constraints(c).constraint_case();
      if (type != ConstraintProto::kLinear) continue;
      if (model_proto.constraints(c).enforcement_literal().empty()) continue;
      const auto it = equiv_constraints.find(c);
      if (it == equiv_constraints.end()) continue;

      const Domain always_true =
          ReadDomainFromProto(context_->Constraint(it->second).linear());
      const Domain rhs = ReadDomainFromProto(context_->Constraint(c).linear());
      const Domain new_rhs = rhs.IntersectionWith(always_true);
      if (new_rhs.IsEmpty()) {
        ++num_changes;
        if (constraint_presolver_
                ->MarkConstraintAsFalse(
                    c, "duplicate: infeasible enforced constraint")
                .unsat()) {
          return kUnsat;
        }
        continue;
      }

      if (new_rhs != rhs) {
        ++num_changes;
        context_->UpdateRuleStats(
            "duplicate: tightened enforced constraint domain");
        context_->SetLinearDomain(c, new_rhs);
      }
    }
    timer.Advance(num_constraints);
  }

  logger.AddCounter("num_changes", num_changes);
  return kOk;
}

}  // namespace sat
}  // namespace operations_research
