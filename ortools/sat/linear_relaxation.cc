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

#include "ortools/sat/linear_relaxation.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numeric>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/types/span.h"
#include "google/protobuf/message.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/mathutil.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/sat/automaton.h"
#include "ortools/sat/circuit.h"  // for ReindexArcs.
#include "ortools/sat/clause.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/cuts.h"
#include "ortools/sat/diffn_cuts.h"
#include "ortools/sat/diffn_util.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/linear_constraint_manager.h"
#include "ortools/sat/model.h"
#include "ortools/sat/no_overlap_2d_helper.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/presolve/presolve_util.h"
#include "ortools/sat/routing_cuts.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/scheduling_cuts.h"
#include "ortools/sat/scheduling_helpers.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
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

std::pair<IntegerValue, IntegerValue> GetMinAndMaxNotEncoded(
    IntegerVariable var,
    const absl::flat_hash_set<IntegerValue>& encoded_values,
    const Model& model) {
  CHECK(VariableIsPositive(var));
  const PositiveOnlyIndex index = GetPositiveOnlyIndex(var);

  const auto* domains = model.Get<IntegerDomains>();
  if (domains == nullptr || index >= domains->size()) {
    return {kMaxIntegerValue, kMinIntegerValue};
  }

  // The domain can be large, but the list of values shouldn't, so this
  // runs in O(encoded_values.size());
  IntegerValue min = kMaxIntegerValue;
  for (const int64_t v : (*domains)[index].Values()) {
    if (!encoded_values.contains(IntegerValue(v))) {
      min = IntegerValue(v);
      break;
    }
  }

  IntegerValue max = kMinIntegerValue;
  const Domain negated_domain = (*domains)[index].Negation();
  for (const int64_t v : negated_domain.Values()) {
    if (!encoded_values.contains(IntegerValue(-v))) {
      max = IntegerValue(-v);
      break;
    }
  }

  return {min, max};
}

// Collect all the affine expressions in a LinMax constraint.
// It checks that these are indeed affine expressions, and that they all share
// the same variable.
// It returns the shared variable, as well as a vector of pairs
// (coefficient, offset) when each affine is coefficient * shared_var + offset.
void CollectAffineExpressionWithSingleVariable(
    const ConstraintProto& ct, CpModelMapping* mapping, IntegerVariable* var,
    std::vector<std::pair<IntegerValue, IntegerValue>>* affines) {
  DCHECK(ExpressionsContainsOnlyOneVar(ct.lin_max().exprs()));
  CHECK_EQ(ct.constraint_case(), ConstraintProto::ConstraintCase::kLinMax);
  *var = kNoIntegerVariable;
  affines->clear();
  for (const LinearExpressionProto& expr : ct.lin_max().exprs()) {
    if (expr.vars().empty()) {
      affines->push_back({IntegerValue(0), IntegerValue(expr.offset())});
    } else {
      CHECK_EQ(expr.vars().size(), 1);
      const IntegerVariable affine_var = mapping->Integer(expr.vars(0));
      if (*var == kNoIntegerVariable) {
        *var = PositiveVariable(affine_var);
      }
      if (VariableIsPositive(affine_var)) {
        CHECK_EQ(affine_var, *var);
        affines->push_back(
            {IntegerValue(expr.coeffs(0)), IntegerValue(expr.offset())});
      } else {
        CHECK_EQ(NegationOf(affine_var), *var);
        affines->push_back(
            {IntegerValue(-expr.coeffs(0)), IntegerValue(expr.offset())});
      }
    }
  }
}

}  // namespace

void AppendRelaxationForEqualityEncoding(IntegerVariable var,
                                         const Model& model,
                                         LinearRelaxation* relaxation,
                                         int* num_tight, int* num_loose) {
  const auto* encoder = model.Get<IntegerEncoder>();
  const auto* integer_trail = model.Get<IntegerTrail>();
  if (encoder == nullptr || integer_trail == nullptr) return;

  std::vector<Literal> at_most_one_ct;
  absl::flat_hash_set<IntegerValue> encoded_values;
  std::vector<ValueLiteralPair> encoding;
  {
    const std::vector<ValueLiteralPair>& initial_encoding =
        encoder->PartialDomainEncoding(var);
    if (initial_encoding.empty()) return;
    for (const auto value_literal : initial_encoding) {
      const Literal literal = value_literal.literal;

      // Note that we skip pairs that do not have an Integer view.
      if (encoder->GetLiteralView(literal) == kNoIntegerVariable &&
          encoder->GetLiteralView(literal.Negated()) == kNoIntegerVariable) {
        continue;
      }

      encoding.push_back(value_literal);
      at_most_one_ct.push_back(literal);
      encoded_values.insert(value_literal.value);
    }
  }
  if (encoded_values.empty()) return;

  // TODO(user): PartialDomainEncoding() filters pairs corresponding to literals
  // set to false, however the initial variable Domain is not always updated. As
  // a result, these min/max can be larger than in reality. Try to fix this even
  // if in practice this is a rare occurrence, as the presolve should have
  // propagated most of what we can.
  const auto [min_not_encoded, max_not_encoded] =
      GetMinAndMaxNotEncoded(var, encoded_values, model);

  // This means that there are no non-encoded values and we have a full
  // encoding. We subtract the minimum value to reduce its size.
  if (min_not_encoded == kMaxIntegerValue) {
    const IntegerValue rhs = encoding[0].value;
    LinearConstraintBuilder at_least_one(&model, IntegerValue(1),
                                         kMaxIntegerValue);
    LinearConstraintBuilder encoding_ct(&model, rhs, rhs);
    encoding_ct.AddTerm(var, IntegerValue(1));
    for (const auto value_literal : encoding) {
      const Literal lit = value_literal.literal;
      CHECK(at_least_one.AddLiteralTerm(lit, IntegerValue(1)));

      const IntegerValue delta = value_literal.value - rhs;
      if (delta != IntegerValue(0)) {
        CHECK_GE(delta, IntegerValue(0));
        CHECK(encoding_ct.AddLiteralTerm(lit, -delta));
      }
    }

    // It is possible that the linear1 encoding respects our overflow
    // precondition but not the Var = sum bool * value one. In this case, we
    // just don't encode it this way. Hopefully, most normal models will not run
    // into this.
    LinearConstraint lc = encoding_ct.Build();
    if (!PossibleOverflow(*integer_trail, lc)) {
      relaxation->linear_constraints.push_back(at_least_one.Build());
      relaxation->linear_constraints.push_back(std::move(lc));
      relaxation->at_most_ones.push_back(at_most_one_ct);
      ++*num_tight;
    }
    return;
  }

  // In this special case, there is a single non-encoded value and the two
  // constraints below can be merged into an equality: var = rhs + sum l_i *
  // (value_i - rhs).
  if (min_not_encoded == max_not_encoded) {
    const IntegerValue rhs = min_not_encoded;
    LinearConstraintBuilder encoding_ct(&model, rhs, rhs);
    encoding_ct.AddTerm(var, IntegerValue(1));
    for (const auto value_literal : encoding) {
      CHECK(encoding_ct.AddLiteralTerm(value_literal.literal,
                                       rhs - value_literal.value));
    }

    LinearConstraint lc = encoding_ct.Build();
    if (!PossibleOverflow(*integer_trail, lc)) {
      relaxation->at_most_ones.push_back(at_most_one_ct);
      relaxation->linear_constraints.push_back(std::move(lc));
      ++*num_tight;
    }
    return;
  }

  // min + sum l_i * (value_i - min) <= var.
  // Note that this might overflow in corner cases, so we need to prevent that.
  const IntegerValue d_min = min_not_encoded;
  LinearConstraintBuilder lower_bound_ct(&model, d_min, kMaxIntegerValue);
  lower_bound_ct.AddTerm(var, IntegerValue(1));
  for (const auto value_literal : encoding) {
    CHECK(lower_bound_ct.AddLiteralTerm(value_literal.literal,
                                        d_min - value_literal.value));
  }
  LinearConstraint built_lb_ct = lower_bound_ct.Build();
  if (!PossibleOverflow(*integer_trail, built_lb_ct)) {
    relaxation->linear_constraints.push_back(std::move(built_lb_ct));
    ++*num_loose;
  }

  // var <= max + sum l_i * (value_i - max).
  // Note that this might overflow in corner cases, so we need to prevent that.
  const IntegerValue d_max = max_not_encoded;
  LinearConstraintBuilder upper_bound_ct(&model, kMinIntegerValue, d_max);
  upper_bound_ct.AddTerm(var, IntegerValue(1));
  for (const auto value_literal : encoding) {
    CHECK(upper_bound_ct.AddLiteralTerm(value_literal.literal,
                                        d_max - value_literal.value));
  }
  LinearConstraint built_ub_ct = upper_bound_ct.Build();
  if (!PossibleOverflow(*integer_trail, built_ub_ct)) {
    relaxation->linear_constraints.push_back(std::move(built_ub_ct));
    ++*num_loose;
  }

  // Note that empty/trivial constraints will be filtered later.
  relaxation->at_most_ones.push_back(at_most_one_ct);
}

void AppendPartialGreaterThanEncodingRelaxation(IntegerVariable var,
                                                const Model& model,
                                                LinearRelaxation* relaxation) {
  const auto* integer_trail = model.Get<IntegerTrail>();
  const auto* encoder = model.Get<IntegerEncoder>();
  if (integer_trail == nullptr || encoder == nullptr) return;

  const auto& greater_than_encoding = encoder->PartialGreaterThanEncoding(var);
  if (greater_than_encoding.empty()) return;

  // Start by the var >= side.
  // And also add the implications between used literals.
  {
    IntegerValue prev_used_bound = integer_trail->LowerBound(var);
    LinearConstraintBuilder builder(&model, prev_used_bound, kMaxIntegerValue);
    builder.AddTerm(var, IntegerValue(1));
    LiteralIndex prev_literal_index = kNoLiteralIndex;
    for (const auto entry : greater_than_encoding) {
      if (entry.value <= prev_used_bound) continue;

      const LiteralIndex literal_index = entry.literal.Index();
      const IntegerValue diff = prev_used_bound - entry.value;

      // Skip the entry if the literal doesn't have a view.
      if (!builder.AddLiteralTerm(entry.literal, diff)) continue;
      if (prev_literal_index != kNoLiteralIndex) {
        // Add var <= prev_var, which is the same as var + not(prev_var) <= 1
        relaxation->at_most_ones.push_back(
            {Literal(literal_index), Literal(prev_literal_index).Negated()});
      }
      prev_used_bound = entry.value;
      prev_literal_index = literal_index;
    }

    // Note that by construction, this shouldn't be able to overflow.
    relaxation->linear_constraints.push_back(builder.Build());
  }

  // Do the same for the var <= side by using NegationOfVar().
  // Note that we do not need to add the implications between literals again.
  {
    IntegerValue prev_used_bound = integer_trail->LowerBound(NegationOf(var));
    LinearConstraintBuilder builder(&model, prev_used_bound, kMaxIntegerValue);
    builder.AddTerm(var, IntegerValue(-1));
    for (const auto entry :
         encoder->PartialGreaterThanEncoding(NegationOf(var))) {
      if (entry.value <= prev_used_bound) continue;
      const IntegerValue diff = prev_used_bound - entry.value;

      // Skip the entry if the literal doesn't have a view.
      if (!builder.AddLiteralTerm(entry.literal, diff)) continue;
      prev_used_bound = entry.value;
    }

    // Note that by construction, this shouldn't be able to overflow.
    relaxation->linear_constraints.push_back(builder.Build());
  }
}

// For now, we only look at lit => X \in [A, B]. With X in [lb, ub].
//
// Rather than linearizing each constraint as two linears:
//   1/  (X - lb) >= lit * (A - lb) and
//   2/  (ub - X) >= lit * (ub - B)
//
// If we have a bunch of DISJOINT interval [Ai, Bi] we can do
//  1/   (X - lb) >= Sum li * (Ai - lb)
//  2/   (ub - X) >= Sum li * (ub - Bi)
//
// This works because at most one li can be true since the intervals are
// disjoint. The linearization should be way tighter. We mark all constraints
// used this way as "already linearized".
//
// TODO(user): For now we use a really basic heuristic to find one or more sets
// of disjoint intervals.
//
// TODO(user): Deal with more "complex" linear1, for now we just relax all
// linear1 to simple intervals [min, max]. For instance if we have [0][3-4]
// we will relax this to [0-4].
//
// TODO(user): Maybe we should just merge this with
// AppendRelaxationForEqualityEncoding().
void LinearizeComplexLinear1(Model* m, const CpModelProto& model_proto,
                             std::vector<bool>* already_linearized,
                             LinearRelaxation* relaxation) {
  auto* mapping = m->Get<CpModelMapping>();
  auto* integer_trail = m->Get<IntegerTrail>();
  if (mapping == nullptr || integer_trail == nullptr) return;

  // Let's regroup all interval linear ones by variable.
  CompactVectorVectorBuilder<IntegerVariable, int> var_to_lin1_builder;
  const int num_constraints = model_proto.constraints().size();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = model_proto.constraints(c);
    if (ct.enforcement_literal().size() != 1) continue;
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    if (ct.linear().vars().size() != 1) continue;
    if (ct.linear().coeffs(0) != 1) continue;

    const int proto_var = ct.linear().vars(0);
    CHECK(RefIsPositive(proto_var));
    if (!mapping->IsInteger(proto_var)) continue;

    var_to_lin1_builder.Add(mapping->Integer(proto_var), c);
  }

  int num_added_constraints = 0;
  const CompactVectorVector<IntegerVariable, int> var_to_lin1(
      var_to_lin1_builder);
  TimeLimit* time_limit = m->GetOrCreate<TimeLimit>();
  for (IntegerVariable var(0); var < var_to_lin1.size(); ++var) {
    const Domain var_domain = integer_trail->LevelZeroDomain(var);
    if (var_to_lin1[var].size() < 2) continue;
    const IntegerValue lb = integer_trail->LevelZeroLowerBound(var);
    const IntegerValue ub = integer_trail->LevelZeroUpperBound(var);

    VLOG(2) << "=== var " << var << " domain " << var_domain << "===";

    if (time_limit->LimitReached()) return;

    // We will sort by "smallest domain" first.
    struct Lin1Info {
      int c;        // constraint index.
      Literal lit;  // enforcement literal
      Domain domain;
      // If true, then not(lit) implies var is in the complement of domain.
      bool is_fully_reified = false;
    };
    std::vector<Lin1Info> infos;
    absl::flat_hash_map<Literal, int> lit_to_info_index;
    for (const int c : var_to_lin1[var]) {
      const ConstraintProto& ct = model_proto.constraints(c);
      const Domain d = ReadDomainFromProto(ct.linear());
      VLOG(2) << mapping->Literal(ct.enforcement_literal(0)) << " " << d;
      const Literal lit = mapping->Literal(ct.enforcement_literal(0));
      bool is_fully_reified = false;
      lit_to_info_index[lit] = infos.size();
      auto it = lit_to_info_index.find(lit.Negated());
      if (it != lit_to_info_index.end()) {
        Lin1Info& info_negation = infos[it->second];

        // To be fully reified, we need the two domains to be disjoint.
        // Note that if their union do not cover the full domain, it is just
        // because we didn't presolve it properly at this point. The generated
        // cuts should still be correct.
        if (d.IntersectionWith(info_negation.domain).IsEmpty()) {
          info_negation.is_fully_reified = true;
          is_fully_reified = true;
        }
      }
      infos.push_back({c, lit, d, is_fully_reified});
    }
    absl::c_stable_sort(infos, [](const Lin1Info& a, const Lin1Info& b) {
      const IntegerValue size_a = a.domain.Max() - a.domain.Min();
      const IntegerValue size_b = b.domain.Max() - b.domain.Min();
      return size_a < size_b;
    });

    // We greedily collect disjoint intervals... At most 3 times.
    for (int loop = 0; loop < 3; ++loop) {
      if (infos.size() < 2) break;

      int new_size = 0;
      Domain current_d;

      bool some_non_encoding_constraint = false;
      bool some_non_full_encoding_constraint = false;
      std::vector<Lin1Info> disjoints;
      for (Lin1Info& info : infos) {
        if (info.domain.Min() == lb && info.domain.Max() == ub) continue;
        const Domain domain = Domain(info.domain.Min(), info.domain.Max());
        if (domain.OverlapsWith(current_d)) {
          infos[new_size++] = std::move(info);
        } else {
          const ConstraintProto& ct = model_proto.constraints(info.c);
          current_d = current_d.UnionWith(domain);
          some_non_full_encoding_constraint |= !info.is_fully_reified;
          const bool ct_is_used_in_an_element_encoding =
              info.domain.IsFixed() &&
              relaxation->already_relaxed_implied_values.contains(
                  {info.lit, var, info.domain.Min()});
          disjoints.push_back(std::move(info));
          if (!mapping->IsLinear1EncodingConstraint(&ct) &&
              !ct_is_used_in_an_element_encoding) {
            some_non_encoding_constraint = true;
          }
        }
      }
      infos.resize(new_size);
      const bool is_full_domain_encoded = var_domain.IsIncludedIn(current_d);

      // If we only have encoding constraints, these are already linearized
      // by the other functions, so we don't add a constraint that is probably
      // redundant. Otherwise, we combine it with some other constraints which
      // should help the linear relaxation.
      if (disjoints.size() > 2 && some_non_encoding_constraint) {
        // Let's create the two constraints:
        //  - literal_terms - (X-lb) <= 0
        //  - literal_terms - (ub-X) <= 0
        LinearConstraintBuilder lb_ct(m, kMinIntegerValue, -lb);
        LinearConstraintBuilder ub_ct(m, kMinIntegerValue, ub);

        lb_ct.AddTerm(var, IntegerValue(-1));
        ub_ct.AddTerm(var, IntegerValue(1));

        VLOG(2) << "Disjoint linear1 implications: " << disjoints.size();
        for (const Lin1Info& info : disjoints) {
          if (info.domain.Min() > lb) {
            CHECK(lb_ct.AddLiteralTerm(info.lit, info.domain.Min() - lb));
          }
          if (info.domain.Max() < ub) {
            CHECK(ub_ct.AddLiteralTerm(info.lit, ub - info.domain.Max()));
          }
          VLOG(2) << info.lit << " "
                  << Domain(info.domain.Min(), info.domain.Max());
        }

        // These constraints might not pass our PossibleOverflow() since the
        // max/min activity can be way larger than the domain of the encoded
        // variable. We disable this in this case.
        //
        // TODO(user): the relaxation will be less powerful though. Provide a
        // way to use them in the LP but not in cuts? This might not be worth
        // the effort though.
        LinearConstraint lb_lin = lb_ct.Build();
        if (PossibleOverflow(*integer_trail, lb_lin)) continue;

        LinearConstraint ub_lin = ub_ct.Build();
        if (PossibleOverflow(*integer_trail, ub_lin)) continue;

        for (const Lin1Info& info : disjoints) {
          (*already_linearized)[info.c] = true;
        }

        num_added_constraints += 3;
        relaxation->linear_constraints.push_back(std::move(lb_lin));
        relaxation->linear_constraints.push_back(std::move(ub_lin));

        if (is_full_domain_encoded && !some_non_full_encoding_constraint) {
          VLOG(2) << "Domain fully encoded, adding exactly_one constraint";
          LinearConstraintBuilder exactly_one_ct(m, 1, 1);
          for (const Lin1Info& info : disjoints) {
            CHECK(exactly_one_ct.AddLiteralTerm(info.lit, IntegerValue(1)));
          }
          relaxation->linear_constraints.push_back(exactly_one_ct.Build());
        } else {
          VLOG(2) << "Not fully encoded, adding at_most_one constraint";
          std::vector<Literal>& amo_lits =
              relaxation->at_most_ones.emplace_back();
          amo_lits.reserve(disjoints.size());
          for (const Lin1Info& info : disjoints) {
            amo_lits.push_back(info.lit);
          }
        }
      }
    }
    VLOG(2) << "==== end ====";
  }

  if (num_added_constraints > 0 && VLOG_IS_ON(1)) {
    auto* stats = m->Mutable<SharedStatistics>();
    if (stats != nullptr) {
      stats->AddStats(
          {{"LpRelaxation/linear1_extra_encoding", num_added_constraints}});
    }
  }
}

namespace {

bool AllLiteralsHaveViews(const IntegerEncoder& encoder,
                          absl::Span<const Literal> literals) {
  for (const Literal lit : literals) {
    if (!encoder.LiteralOrNegationHasView(lit)) return false;
  }
  return true;
}

}  // namespace

void AppendBoolOrRelaxation(const ConstraintProto& ct, Model* model,
                            LinearRelaxation* relaxation) {
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  LinearConstraintBuilder lc(model, IntegerValue(1), kMaxIntegerValue);
  for (const int enforcement_ref : ct.enforcement_literal()) {
    CHECK(lc.AddLiteralTerm(mapping->Literal(NegatedRef(enforcement_ref)),
                            IntegerValue(1)));
  }
  for (const int ref : ct.bool_or().literals()) {
    CHECK(lc.AddLiteralTerm(mapping->Literal(ref), IntegerValue(1)));
  }
  relaxation->linear_constraints.push_back(lc.Build());
}

void AppendBoolAndRelaxation(const ConstraintProto& ct, Model* model,
                             LinearRelaxation* relaxation,
                             ActivityBoundHelper* activity_helper) {
  if (!HasEnforcementLiteral(ct)) return;

  // Note that for the case with only one enforcement, what we do below is
  // already done by the clique merging code.
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  if (ct.enforcement_literal().size() == 1) {
    const Literal enforcement = mapping->Literal(ct.enforcement_literal(0));
    for (const int ref : ct.bool_and().literals()) {
      relaxation->at_most_ones.push_back(
          {enforcement, mapping->Literal(ref).Negated()});
    }
    return;
  }

  // Linearize multi-enforced bool_and into a single linear constraint:
  //   sum_{l in literals} Not(l) <= max_activity * sum_{e in enforcements}
  //   Not(e)
  // where max_activity is an upper bound on sum_{l in literals} Not(l),
  // tightened by partitioning Not(literals) into disjoint AMOs when available
  // (for instance on neos-957323.pb.gz and neos-941313.pb.gz where
  // max_activity == 1).
  std::vector<int> negated_lits;
  negated_lits.reserve(ct.bool_and().literals().size());
  for (const int ref : ct.bool_and().literals()) {
    negated_lits.push_back(NegatedRef(ref));
  }
  gtl::STLSortAndRemoveDuplicates(&negated_lits);
  if (negated_lits.empty()) return;

  std::vector<int> enforcements(ct.enforcement_literal().begin(),
                                ct.enforcement_literal().end());
  gtl::STLSortAndRemoveDuplicates(&enforcements);
  if (enforcements.size() == 1) {
    const Literal enforcement = mapping->Literal(enforcements[0]);
    for (const int negated_ref : negated_lits) {
      relaxation->at_most_ones.push_back(
          {enforcement, mapping->Literal(negated_ref)});
    }
    return;
  }

  const IntegerValue max_activity(
      activity_helper != nullptr
          ? activity_helper->PartitionLiteralsIntoAmo(negated_lits).size()
          : negated_lits.size());
  LinearConstraintBuilder builder(model, kMinIntegerValue, IntegerValue(0));
  for (const int negated_ref : negated_lits) {
    if (!builder.AddLiteralTerm(mapping->Literal(negated_ref))) return;
  }
  for (const int enforcement_ref : enforcements) {
    if (!builder.AddLiteralTerm(mapping->Literal(NegatedRef(enforcement_ref)),
                                -max_activity)) {
      return;
    }
  }
  LinearConstraint built_ct;
  if (!builder.BuildIntoConstraintAndCheckOverflow(&built_ct)) return;
  if (PossibleOverflow(*model->GetOrCreate<IntegerTrail>(), built_ct)) return;
  relaxation->linear_constraints.push_back(std::move(built_ct));
}

void AppendAtMostOneRelaxation(const ConstraintProto& ct, Model* model,
                               LinearRelaxation* relaxation) {
  if (HasEnforcementLiteral(ct)) return;

  auto* mapping = model->GetOrCreate<CpModelMapping>();
  relaxation->at_most_ones.push_back(
      mapping->Literals(ct.at_most_one().literals()));
}

void AppendExactlyOneRelaxation(const ConstraintProto& ct, Model* model,
                                LinearRelaxation* relaxation) {
  if (HasEnforcementLiteral(ct)) return;
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();

  const std::vector<Literal> literals =
      mapping->Literals(ct.exactly_one().literals());
  if (AllLiteralsHaveViews(*encoder, literals)) {
    LinearConstraintBuilder lc(model, IntegerValue(1), IntegerValue(1));
    for (const Literal lit : literals) {
      CHECK(lc.AddLiteralTerm(lit, IntegerValue(1)));
    }
    relaxation->linear_constraints.push_back(lc.Build());
  } else {
    // We just encode the at most one part that might be partially linearized
    // later.
    relaxation->at_most_ones.push_back(literals);
  }
}

std::vector<Literal> CreateAlternativeLiteralsWithView(
    int num_literals, Model* model, LinearRelaxation* relaxation) {
  auto* encoder = model->GetOrCreate<IntegerEncoder>();

  if (num_literals == 1) {
    // This is not supposed to happen, but it is easy enough to cover, just
    // in case. We might however want to use encoder->GetTrueLiteral().
    const IntegerVariable var = model->Add(NewIntegerVariable(1, 1));
    const Literal lit =
        encoder->GetOrCreateLiteralAssociatedToEquality(var, IntegerValue(1));
    return {lit};
  }

  if (num_literals == 2) {
    const IntegerVariable var = model->Add(NewIntegerVariable(0, 1));
    const Literal lit =
        encoder->GetOrCreateLiteralAssociatedToEquality(var, IntegerValue(1));

    // TODO(user): We shouldn't need to create this view ideally. Even better,
    // we should be able to handle Literal natively in the linear relaxation,
    // but that is a lot of work.
    const IntegerVariable var2 = model->Add(NewIntegerVariable(0, 1));
    encoder->AssociateToIntegerEqualValue(lit.Negated(), var2, IntegerValue(1));

    LinearConstraintBuilder lc_builder(model, IntegerValue(1), IntegerValue(1));
    lc_builder.AddTerm(var, IntegerValue(1));
    lc_builder.AddTerm(var2, IntegerValue(1));
    relaxation->linear_constraints.push_back(lc_builder.Build());

    return {lit, lit.Negated()};
  }

  std::vector<Literal> literals;
  LinearConstraintBuilder lc_builder(model, IntegerValue(1), IntegerValue(1));
  for (int i = 0; i < num_literals; ++i) {
    const IntegerVariable var = model->Add(NewIntegerVariable(0, 1));
    const Literal lit =
        encoder->GetOrCreateLiteralAssociatedToEquality(var, IntegerValue(1));
    literals.push_back(lit);
    CHECK(lc_builder.AddLiteralTerm(lit, IntegerValue(1)));
  }
  AddExactlyOneConstraint(literals, model);
  relaxation->linear_constraints.push_back(lc_builder.Build());
  return literals;
}

void AppendCircuitRelaxation(const ConstraintProto& ct, Model* model,
                             LinearRelaxation* relaxation) {
  if (HasEnforcementLiteral(ct)) return;
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  const int num_arcs = ct.circuit().literals_size();
  CHECK_EQ(num_arcs, ct.circuit().tails_size());
  CHECK_EQ(num_arcs, ct.circuit().heads_size());

  // Each node must have exactly one incoming and one outgoing arc (note
  // that it can be the unique self-arc of this node too).
  absl::btree_map<int, std::vector<Literal>> incoming_arc_constraints;
  absl::btree_map<int, std::vector<Literal>> outgoing_arc_constraints;
  for (int i = 0; i < num_arcs; i++) {
    const Literal arc = mapping->Literal(ct.circuit().literals(i));
    const int tail = ct.circuit().tails(i);
    const int head = ct.circuit().heads(i);
    outgoing_arc_constraints[tail].push_back(arc);
    incoming_arc_constraints[head].push_back(arc);
  }
  for (const auto* node_map :
       {&outgoing_arc_constraints, &incoming_arc_constraints}) {
    for (const auto& entry : *node_map) {
      const std::vector<Literal>& exactly_one = entry.second;
      if (exactly_one.size() > 1) {
        LinearConstraintBuilder at_least_one_lc(model, IntegerValue(1),
                                                kMaxIntegerValue);
        for (const Literal l : exactly_one) {
          CHECK(at_least_one_lc.AddLiteralTerm(l, IntegerValue(1)));
        }

        // We separate the two constraints.
        relaxation->at_most_ones.push_back(exactly_one);
        relaxation->linear_constraints.push_back(at_least_one_lc.Build());
      }
    }
  }
}

void AppendRoutesRelaxation(const ConstraintProto& ct, Model* model,
                            LinearRelaxation* relaxation) {
  if (HasEnforcementLiteral(ct)) return;
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  const int num_arcs = ct.routes().literals_size();
  CHECK_EQ(num_arcs, ct.routes().tails_size());
  CHECK_EQ(num_arcs, ct.routes().heads_size());

  // Each node except node zero must have exactly one incoming and one outgoing
  // arc (note that it can be the unique self-arc of this node too). For node
  // zero, the number of incoming arcs should be the same as the number of
  // outgoing arcs.
  absl::btree_map<int, std::vector<Literal>> incoming_arc_constraints;
  absl::btree_map<int, std::vector<Literal>> outgoing_arc_constraints;
  for (int i = 0; i < num_arcs; i++) {
    const Literal arc = mapping->Literal(ct.routes().literals(i));
    const int tail = ct.routes().tails(i);
    const int head = ct.routes().heads(i);
    outgoing_arc_constraints[tail].push_back(arc);
    incoming_arc_constraints[head].push_back(arc);
  }
  for (const auto* node_map :
       {&outgoing_arc_constraints, &incoming_arc_constraints}) {
    for (const auto& entry : *node_map) {
      if (entry.first == 0) continue;
      const std::vector<Literal>& exactly_one = entry.second;
      if (exactly_one.size() > 1) {
        LinearConstraintBuilder at_least_one_lc(model, IntegerValue(1),
                                                kMaxIntegerValue);
        for (const Literal l : exactly_one) {
          CHECK(at_least_one_lc.AddLiteralTerm(l, IntegerValue(1)));
        }

        // We separate the two constraints.
        relaxation->at_most_ones.push_back(exactly_one);
        relaxation->linear_constraints.push_back(at_least_one_lc.Build());
      }
    }
  }
  LinearConstraintBuilder zero_node_balance_lc(model, IntegerValue(0),
                                               IntegerValue(0));
  for (const Literal& incoming_arc : incoming_arc_constraints[0]) {
    CHECK(zero_node_balance_lc.AddLiteralTerm(incoming_arc, IntegerValue(1)));
  }
  for (const Literal& outgoing_arc : outgoing_arc_constraints[0]) {
    CHECK(zero_node_balance_lc.AddLiteralTerm(outgoing_arc, IntegerValue(-1)));
  }
  relaxation->linear_constraints.push_back(zero_node_balance_lc.Build());
}

void AddCircuitCutGenerator(const ConstraintProto& ct, Model* m,
                            LinearRelaxation* relaxation) {
  std::vector<int> tails(ct.circuit().tails().begin(),
                         ct.circuit().tails().end());
  std::vector<int> heads(ct.circuit().heads().begin(),
                         ct.circuit().heads().end());
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  std::vector<Literal> literals = mapping->Literals(ct.circuit().literals());
  const int num_nodes = ReindexArcs(&tails, &heads);

  relaxation->cut_generators.push_back(CreateStronglyConnectedGraphCutGenerator(
      num_nodes, tails, heads, literals, m));
}

void AddRoutesCutGenerator(const ConstraintProto& ct, Model* m,
                           LinearRelaxation* relaxation) {
  std::vector<int> tails(ct.routes().tails().begin(),
                         ct.routes().tails().end());
  std::vector<int> heads(ct.routes().heads().begin(),
                         ct.routes().heads().end());
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  std::vector<Literal> literals = mapping->Literals(ct.routes().literals());

  int num_nodes = 0;
  for (int i = 0; i < ct.routes().tails_size(); ++i) {
    num_nodes = std::max(num_nodes, 1 + ct.routes().tails(i));
    num_nodes = std::max(num_nodes, 1 + ct.routes().heads(i));
  }
  const int num_dimensions = ct.routes().dimensions_size();
  if (num_dimensions == 0) {
    relaxation->cut_generators.push_back(
        CreateCVRPCutGenerator(num_nodes, tails, heads, literals,
                               /*flat_node_dim_expressions=*/{}, m));
  } else {
    std::vector<AffineExpression> flat_node_dim_expressions(
        num_dimensions * num_nodes, AffineExpression());
    for (int d = 0; d < num_dimensions; ++d) {
      const auto& node_exprs = ct.routes().dimensions(d).exprs();
      for (int n = 0; n < node_exprs.size(); ++n) {
        const LinearExpressionProto& expr = node_exprs[n];
        AffineExpression& node_expr =
            flat_node_dim_expressions[n * num_dimensions + d];
        if (expr.vars().empty()) {
          node_expr = AffineExpression(IntegerValue(expr.offset()));
          continue;
        }
        DCHECK_EQ(expr.vars_size(), 1);
        node_expr = AffineExpression(mapping->Integer(expr.vars(0)),
                                     expr.coeffs(0), expr.offset());
      }
    }
    relaxation->cut_generators.push_back(CreateCVRPCutGenerator(
        num_nodes, tails, heads, literals, flat_node_dim_expressions, m));
  }
}

// Scan the intervals of a cumulative/no_overlap constraint, and its capacity (1
// for the no_overlap). It returns the index of the makespan interval if found,
// or std::nullopt otherwise.
//
// Currently, this requires the capacity to be fixed in order to scan for a
// makespan interval.
//
// The makespan interval has the following property:
//   - its end is fixed at the horizon
//   - it is always present
//   - its demand is the capacity of the cumulative/no_overlap.
//   - its size is > 0.
//
// These properties ensure that all other intervals end before the start of
// the makespan interval.
namespace {
std::optional<int> DetectMakespan(absl::Span<const IntervalVariable> intervals,
                                  absl::Span<const AffineExpression> demands,
                                  const AffineExpression& capacity,
                                  Model* model) {
  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  IntervalsRepository* repository = model->GetOrCreate<IntervalsRepository>();

  // TODO(user): Supports variable capacity.
  if (!integer_trail->IsFixed(capacity)) {
    return std::nullopt;
  }

  // Detect the horizon (max of all end max of all intervals).
  IntegerValue horizon = kMinIntegerValue;
  for (int i = 0; i < intervals.size(); ++i) {
    if (repository->IsAbsent(intervals[i])) continue;
    horizon = std::max(
        horizon, integer_trail->UpperBound(repository->End(intervals[i])));
  }

  const IntegerValue capacity_value = integer_trail->FixedValue(capacity);
  for (int i = 0; i < intervals.size(); ++i) {
    if (!repository->IsPresent(intervals[i])) continue;
    const AffineExpression& end = repository->End(intervals[i]);
    if (integer_trail->IsFixed(demands[i]) &&
        integer_trail->FixedValue(demands[i]) == capacity_value &&
        integer_trail->IsFixed(end) &&
        integer_trail->FixedValue(end) == horizon &&
        integer_trail->LowerBound(repository->Size(intervals[i])) > 0) {
      return i;
    }
  }
  return std::nullopt;
}

std::optional<AffineExpression> DetectMakespanFromPrecedences(
    const SchedulingConstraintHelper& helper, Model* model) {
  if (helper.NumTasks() == 0) return {};

  const absl::Span<const AffineExpression> ends = helper.Ends();
  std::vector<IntegerVariable> end_vars;
  for (const AffineExpression& end : ends) {
    // TODO(user): Deal with constant end.
    if (end.var == kNoIntegerVariable) return {};
    if (end.coeff != 1) return {};
    end_vars.push_back(end.var);
  }

  std::vector<FullIntegerPrecedence> output;
  auto* evaluator = model->GetOrCreate<TransitivePrecedencesEvaluator>();
  evaluator->ComputeFullPrecedences(end_vars, &output);
  for (const auto& p : output) {
    // TODO(user): What if we have more than one candidate makespan?
    if (p.indices.size() != ends.size()) continue;

    // We have a Makespan!
    // We want p.var - min_delta >= max(end).
    IntegerValue min_delta = kMaxIntegerValue;
    for (int i = 0; i < p.indices.size(); ++i) {
      // end_vars[indices[i]] + p.offset[i] <= p.var
      // [interval_end - end_offset][indices[i]] + p.offset[i] <= p.var
      //
      // TODO(user): It is possible this min_delta becomes positive but for a
      // real makespan, we could make sure it is <= 0. This can happen if we
      // have an optional interval because we didn't compute the offset assuming
      // this interval was present. We could potentially fix it if we know that
      // presence_literal => p.var >= end.
      min_delta =
          std::min(min_delta, p.offsets[i] - ends[p.indices[i]].constant);
    }
    VLOG(2) << "Makespan detected >= ends + " << min_delta;
    return AffineExpression(p.var, IntegerValue(1), -min_delta);
  }

  return {};
}

}  // namespace

void AppendNoOverlapRelaxationAndCutGenerator(
    std::vector<IntervalVariable> intervals, Model* model,
    LinearRelaxation* relaxation) {
  const IntegerValue one(1);
  std::vector<AffineExpression> demands(intervals.size(), one);
  IntervalsRepository* repository = model->GetOrCreate<IntervalsRepository>();

  std::optional<AffineExpression> makespan;
  const std::optional<int> makespan_index =
      DetectMakespan(intervals, demands, /*capacity=*/one, model);
  if (makespan_index.has_value()) {
    makespan = repository->Start(intervals[makespan_index.value()]);
    demands.pop_back();  // the vector is filled with ones.
    intervals.erase(intervals.begin() + makespan_index.value());
  }

  SchedulingConstraintHelper* helper =
      repository->GetOrCreateHelper(/*enforcement_literals=*/{}, intervals);
  if (!helper->SynchronizeAndSetTimeDirection(true)) return;
  SchedulingDemandHelper* demands_helper =
      repository->GetOrCreateDemandHelper(helper, demands);

  if (!makespan.has_value()) {
    makespan = DetectMakespanFromPrecedences(*helper, model);
  }

  AddCumulativeRelaxation(/*capacity=*/one, helper, demands_helper, makespan,
                          model, relaxation);
  if (model->GetOrCreate<SatParameters>()->linearization_level() > 1) {
    AddNoOverlapCutGenerator(helper, makespan, model, relaxation);
  }
}

void AppendNoOverlapRelaxationAndCutGenerator(const ConstraintProto& ct,
                                              Model* model,
                                              LinearRelaxation* relaxation) {
  // TODO(user): add support for enforcement literals?
  if (HasEnforcementLiteral(ct)) return;

  auto* mapping = model->GetOrCreate<CpModelMapping>();
  AppendNoOverlapRelaxationAndCutGenerator(
      mapping->Intervals(ct.no_overlap().intervals()), model, relaxation);
}

void AddAllDiffRelaxationAndCutGenerator(
    absl::Span<const AffineExpression> exprs, int linearization_level, Model* m,
    LinearRelaxation* relaxation) {
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  const int num_exprs = exprs.size();

  // Build union of affine expressions domains to check if this is a
  // permutation.
  Domain union_of_domains;
  for (const AffineExpression& expr : exprs) {
    if (integer_trail->IsFixed(expr)) {
      union_of_domains = union_of_domains.UnionWith(
          Domain(integer_trail->FixedValue(expr).value()));
    } else {
      union_of_domains = union_of_domains.UnionWith(
          integer_trail->LevelZeroDomain(expr.var)
              .MultiplicationBy(expr.coeff.value())
              .AdditionWith(Domain(expr.constant.value())));
    }
  }

  if (union_of_domains.Size() == num_exprs) {
    // In case of a permutation, the linear constraint is tight.
    int64_t sum_of_values = 0;
    for (const int64_t v : union_of_domains.Values()) {
      sum_of_values += v;
    }
    LinearConstraintBuilder relax(m, sum_of_values, sum_of_values);
    for (const AffineExpression& expr : exprs) {
      relax.AddTerm(expr, 1);
    }
    relaxation->linear_constraints.push_back(relax.Build());
  } else if (num_exprs <=
                 m->GetOrCreate<SatParameters>()->max_all_diff_cut_size() &&
             linearization_level > 1) {
    relaxation->cut_generators.push_back(
        CreateAllDifferentCutGenerator(exprs, m));
  }
}

void AddAllDiffRelaxationAndCutGenerator(const ConstraintProto& ct,
                                         int linearization_level, Model* m,
                                         LinearRelaxation* relaxation) {
  if (HasEnforcementLiteral(ct)) return;
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  AddAllDiffRelaxationAndCutGenerator(mapping->Affines(ct.all_diff().exprs()),
                                      linearization_level, m, relaxation);
}

void AppendInferredAllDiffAndNoOverlapRelaxationAndCutGenerators(
    const CpModelProto& model_proto, Model* m, LinearRelaxation* relaxation) {
  std::vector<std::pair<int, int>> candidate_pairs;
  absl::flat_hash_map<std::pair<int, int>, Domain> diff_domains;

  const auto process_difference = [&candidate_pairs, &diff_domains](
                                      int v1, int v2, Domain d) {
    if (v1 == v2 || !RefIsPositive(v1) || !RefIsPositive(v2)) return;
    if (d.NumIntervals() <= 1 && d.Contains(0)) return;
    std::pair<int, int> key = {v1, v2};
    if (v1 > v2) {
      std::swap(key.first, key.second);
      d = d.Negation();
    }
    auto [it, inserted] = diff_domains.try_emplace(key, std::move(d));
    if (inserted) {
      candidate_pairs.push_back(key);
    } else {
      it->second = it->second.IntersectionWith(d);
    }
  };

  struct EnforcedDiffConstraint {
    int v1;
    int v2;
    int c;
    bool operator<(const EnforcedDiffConstraint& other) const {
      return std::tie(v1, v2, c) < std::tie(other.v1, other.v2, other.c);
    }
  };
  bool has_all_diff = false;
  bool has_no_overlap = false;
  std::vector<EnforcedDiffConstraint> enforced_diffs;
  const int num_constraints = model_proto.constraints_size();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = model_proto.constraints(c);
    if (ct.constraint_case() == ConstraintProto::kAllDiff) {
      has_all_diff = true;
      if (has_no_overlap) return;
      continue;
    }
    if (ct.constraint_case() == ConstraintProto::kNoOverlap) {
      has_no_overlap = true;
      if (has_all_diff) return;
      continue;
    }
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    if (ct.linear().vars_size() != 2) continue;
    if (ct.linear().coeffs(0) != -ct.linear().coeffs(1)) continue;
    if (ct.linear().coeffs(0) != 1 && ct.linear().coeffs(0) != -1) continue;

    const int v1 = ct.linear().vars(0);
    const int v2 = ct.linear().vars(1);
    if (!RefIsPositive(v1) || !RefIsPositive(v2) || v1 == v2) continue;

    if (ct.enforcement_literal().empty()) {
      process_difference(v1, v2,
                         ct.linear().coeffs(0) == 1
                             ? ReadDomainFromProto(ct.linear())
                             : ReadDomainFromProto(ct.linear()).Negation());
    } else if (ct.enforcement_literal_size() == 1) {
      enforced_diffs.push_back({std::min(v1, v2), std::max(v1, v2), c});
    }
  }

  std::sort(enforced_diffs.begin(), enforced_diffs.end());
  const auto normalized_diff_domain = [](const ConstraintProto& ct) {
    Domain d = ct.linear().coeffs(0) == 1
                   ? ReadDomainFromProto(ct.linear())
                   : ReadDomainFromProto(ct.linear()).Negation();
    if (ct.linear().vars(0) > ct.linear().vars(1)) {
      d = d.Negation();
    }
    return d;
  };
  for (int next, start = 0; start < enforced_diffs.size(); start = next) {
    next = start + 1;
    while (next < enforced_diffs.size() &&
           enforced_diffs[next].v1 == enforced_diffs[start].v1 &&
           enforced_diffs[next].v2 == enforced_diffs[start].v2) {
      ++next;
    }
    const int count = next - start;
    if (count <= 1 || count > 10) continue;
    const int v1 = enforced_diffs[start].v1;
    const int v2 = enforced_diffs[start].v2;
    for (int i = start; i < next; ++i) {
      const ConstraintProto& ct1 = model_proto.constraints(enforced_diffs[i].c);
      const Domain d1 = normalized_diff_domain(ct1);
      const int lit1 = ct1.enforcement_literal(0);
      for (int j = i + 1; j < next; ++j) {
        const ConstraintProto& ct2 =
            model_proto.constraints(enforced_diffs[j].c);
        if (lit1 != NegatedRef(ct2.enforcement_literal(0))) continue;
        const Domain d2 = normalized_diff_domain(ct2);
        if (!d1.IntersectionWith(d2).IsEmpty()) continue;
        process_difference(v1, v2, d1.UnionWith(d2));
      }
    }
  }

  if (candidate_pairs.size() <= 2) return;

  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  const auto cap_add = [](int64_t a, int64_t b) {
    return CapAddI(IntegerValue(a), IntegerValue(b)).value();
  };
  const auto cap_sub = [](int64_t a, int64_t b) {
    return CapSubI(IntegerValue(a), IntegerValue(b)).value();
  };

  std::vector<std::pair<int, int>> different_vars;
  absl::flat_hash_map<std::pair<int, int>, std::pair<int64_t, int64_t>> offsets;
  different_vars.reserve(candidate_pairs.size());
  offsets.reserve(candidate_pairs.size());
  for (const std::pair<int, int> key : candidate_pairs) {
    const auto [v1, v2] = key;
    if (!mapping->IsInteger(v1) || !mapping->IsInteger(v2)) continue;
    const IntegerVariable iv1 = mapping->Integer(v1);
    const IntegerVariable iv2 = mapping->Integer(v2);
    const int64_t lb1 = integer_trail->LevelZeroLowerBound(iv1).value();
    const int64_t ub1 = integer_trail->LevelZeroUpperBound(iv1).value();
    const int64_t lb2 = integer_trail->LevelZeroLowerBound(iv2).value();
    const int64_t ub2 = integer_trail->LevelZeroUpperBound(iv2).value();
    if (lb1 > ub1 || lb2 > ub2) return;

    const Domain& d = diff_domains.at(key);
    const int64_t min_diff = cap_sub(lb1, ub2);
    const int64_t max_diff = cap_sub(ub1, lb2);
    if (min_diff > max_diff) continue;
    const Domain valid_d = d.IntersectionWith(Domain(min_diff, max_diff));
    if (valid_d.IsEmpty()) return;

    Domain exclusion;
    if (!d.Contains(0)) {
      exclusion = d.Complement().PartAroundZero();
    } else if (valid_d.NumIntervals() >= 2) {
      int64_t best_width = -1;
      for (int i = 0; i + 1 < valid_d.NumIntervals(); ++i) {
        const int64_t hole_start = valid_d[i].end + 1;
        const int64_t hole_end = valid_d[i + 1].start - 1;
        const int64_t width = cap_sub(hole_end, hole_start);
        if (hole_start <= hole_end && width > best_width) {
          best_width = width;
          exclusion = Domain(hole_start, hole_end);
        }
      }
    }
    if (exclusion.IsEmpty()) continue;

    const int64_t o1 =
        exclusion.Min() == kint64min ? kint64max : cap_add(-exclusion.Min(), 1);
    const int64_t o2 =
        exclusion.Max() == kint64max ? kint64max : cap_add(exclusion.Max(), 1);
    if (o1 == kint64max && o2 == kint64max) continue;

    different_vars.push_back(key);
    offsets[key] = {o1, o2};
  }
  if (different_vars.size() <= 2) return;

  std::vector<std::vector<Literal>> cliques;
  absl::flat_hash_set<int> used_var;

  Model local_model;
  const int num_variables = model_proto.variables_size();
  local_model.GetOrCreate<Trail>()->Resize(num_variables);
  auto* graph = local_model.GetOrCreate<BinaryImplicationGraph>();
  graph->Resize(num_variables);
  for (const auto [var1, var2] : different_vars) {
    CHECK(graph->AddAtMostOne({Literal(BooleanVariable(var1), true),
                               Literal(BooleanVariable(var2), true)}));
    if (used_var.insert(var1).second) {
      cliques.push_back({Literal(BooleanVariable(var1), true),
                         Literal(BooleanVariable(var2), true)});
    }
    if (used_var.insert(var2).second) {
      cliques.push_back({Literal(BooleanVariable(var1), true),
                         Literal(BooleanVariable(var2), true)});
    }
  }
  CHECK(graph->DetectEquivalences());
  CHECK(graph->TransformIntoMaxCliques(&cliques, 1e8));

  IntervalsRepository* repository = m->GetOrCreate<IntervalsRepository>();
  const int linearization_level =
      m->GetOrCreate<SatParameters>()->linearization_level();
  int num_inferred_all_diff = 0;
  int num_inferred_no_overlap = 0;
  std::vector<int64_t> offset_matrix;
  std::vector<int64_t> shifts;
  std::vector<int64_t> sizes;
  for (std::vector<Literal>& clique : cliques) {
    if (clique.size() <= 2) continue;
    std::sort(clique.begin(), clique.end());

    const int num_terms = clique.size();
    offset_matrix.assign(num_terms * num_terms, kint64max);
    for (int i = 0; i < num_terms; ++i) {
      const int v1 = clique[i].Variable().value();
      for (int j = i + 1; j < num_terms; ++j) {
        const int v2 = clique[j].Variable().value();
        const auto [o1, o2] = offsets.at({v1, v2});
        offset_matrix[i * num_terms + j] = o1;
        offset_matrix[j * num_terms + i] = o2;
      }
    }
    if (!ComputeCliqueShiftsAndSizes(num_terms, offset_matrix, &shifts,
                                     &sizes)) {
      continue;
    }

    int num_greater_than_one = 0;
    int64_t issue = 0;
    for (int i = 0; i < num_terms; ++i) {
      CHECK_GE(sizes[i], 1);
      if (sizes[i] > 1) ++num_greater_than_one;
      issue = cap_add(issue, sizes[i]);
      if (issue == kint64max) {
        num_greater_than_one = 0;
        break;
      }
    }

    if (num_greater_than_one > 0) {
      if (has_no_overlap || linearization_level <= 1) continue;
      bool overflow = false;
      for (int i = 0; i < num_terms; ++i) {
        const IntegerVariable iv =
            mapping->Integer(clique[i].Variable().value());
        const int64_t lb = integer_trail->LevelZeroLowerBound(iv).value();
        const int64_t ub = integer_trail->LevelZeroUpperBound(iv).value();
        const int64_t max_abs = (lb == kint64min || ub == kint64max)
                                    ? kint64max
                                    : std::max(std::abs(lb), std::abs(ub));
        const int64_t span = cap_sub(ub, lb);
        if (cap_add(max_abs, cap_add(shifts[i], sizes[i])) > kint64max / 2 ||
            span > kint64max / 2) {
          overflow = true;
          break;
        }
      }
      if (overflow) continue;

      std::vector<IntervalVariable> intervals;
      intervals.reserve(num_terms);
      for (int i = 0; i < num_terms; ++i) {
        const IntegerVariable var =
            mapping->Integer(clique[i].Variable().value());
        const AffineExpression start(var, IntegerValue(1),
                                     IntegerValue(shifts[i]));
        const AffineExpression size = IntegerValue(sizes[i]);
        const AffineExpression end(var, IntegerValue(1),
                                   IntegerValue(shifts[i] + sizes[i]));
        intervals.push_back(repository->CreateInterval(
            start, end, size, kNoLiteralIndex, /*add_linear_relation=*/false));
      }
      AppendNoOverlapRelaxationAndCutGenerator(std::move(intervals), m,
                                               relaxation);
      ++num_inferred_no_overlap;
    } else {
      if (has_all_diff) continue;
      bool overflow = false;
      for (int i = 0; i < num_terms; ++i) {
        const IntegerVariable iv =
            mapping->Integer(clique[i].Variable().value());
        const int64_t lb = integer_trail->LevelZeroLowerBound(iv).value();
        const int64_t ub = integer_trail->LevelZeroUpperBound(iv).value();
        const int64_t max_abs = (lb == kint64min || ub == kint64max)
                                    ? kint64max
                                    : std::max(std::abs(lb), std::abs(ub));
        if (cap_add(max_abs, shifts[i]) > kint64max / 2) {
          overflow = true;
          break;
        }
      }
      if (overflow) continue;

      std::vector<AffineExpression> exprs;
      exprs.reserve(num_terms);
      for (int i = 0; i < num_terms; ++i) {
        const IntegerVariable var =
            mapping->Integer(clique[i].Variable().value());
        exprs.emplace_back(var, IntegerValue(1), IntegerValue(shifts[i]));
      }
      AddAllDiffRelaxationAndCutGenerator(exprs, linearization_level, m,
                                          relaxation);
      ++num_inferred_all_diff;
    }
  }

  if (num_inferred_all_diff > 0 || num_inferred_no_overlap > 0) {
    SOLVER_LOG(m->GetOrCreate<SolverLogger>(),
               "[LinearRelaxation] #inferred_all_diff:", num_inferred_all_diff,
               " #inferred_no_overlap:", num_inferred_no_overlap);
  }
}

void AppendCumulativeRelaxationAndCutGenerator(const ConstraintProto& ct,
                                               Model* model,
                                               LinearRelaxation* relaxation) {
  // TODO(user): add support for enforcement literals?
  if (HasEnforcementLiteral(ct)) return;
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  std::vector<IntervalVariable> intervals =
      mapping->Intervals(ct.cumulative().intervals());
  std::vector<AffineExpression> demands =
      mapping->Affines(ct.cumulative().demands());
  const AffineExpression capacity = mapping->Affine(ct.cumulative().capacity());
  const std::optional<int> makespan_index =
      DetectMakespan(intervals, demands, capacity, model);
  std::optional<AffineExpression> makespan;
  IntervalsRepository* repository = model->GetOrCreate<IntervalsRepository>();
  if (makespan_index.has_value()) {
    // We remove the makespan data from the intervals and the demands vector.
    makespan = repository->Start(intervals[makespan_index.value()]);
    demands.erase(demands.begin() + makespan_index.value());
    intervals.erase(intervals.begin() + makespan_index.value());
  }

  // We try to linearize the energy of each task (size * demand).
  SchedulingConstraintHelper* helper =
      repository->GetOrCreateHelper(/*enforcement_literals=*/{}, intervals);
  if (!helper->SynchronizeAndSetTimeDirection(true)) return;
  SchedulingDemandHelper* demands_helper =
      repository->GetOrCreateDemandHelper(helper, demands);

  if (!makespan.has_value()) {
    makespan = DetectMakespanFromPrecedences(*helper, model);
  }

  // We can now add the relaxation and the cut generators.
  AddCumulativeRelaxation(capacity, helper, demands_helper, makespan, model,
                          relaxation);
  if (model->GetOrCreate<SatParameters>()->linearization_level() > 1) {
    AddCumulativeCutGenerator(capacity, helper, demands_helper, makespan, model,
                              relaxation);
  }
}

namespace {

void MaybePushReservoirLinearConstraint(LinearConstraintBuilder* lc,
                                        bool has_finite_lb, bool has_finite_ub,
                                        const IntegerTrail& integer_trail,
                                        LinearRelaxation* relaxation) {
  LinearConstraint built_lc;
  if (!lc->BuildIntoConstraintAndCheckOverflow(&built_lc)) return;
  if (has_finite_lb &&
      (built_lc.lb <= kMinIntegerValue || built_lc.lb >= kMaxIntegerValue)) {
    return;
  }
  if (has_finite_ub &&
      (built_lc.ub <= kMinIntegerValue || built_lc.ub >= kMaxIntegerValue)) {
    return;
  }
  if (PossibleOverflow(integer_trail, built_lc)) return;
  relaxation->linear_constraints.push_back(std::move(built_lc));
}

// Adds one-sided static global integral relaxation for
//   sum_e z_e * (sign * d_e) * (t_end_plus_1 - t_e) <= capacity * width.
void AddOneSidedReservoirGlobalIntegralRelaxation(
    absl::Span<const AffineExpression> times,
    absl::Span<const AffineExpression> deltas,
    absl::Span<const Literal> presences, absl::Span<const int> active_indices,
    int64_t t_end_plus_1, int64_t width, int64_t capacity, bool negate_deltas,
    Model* model, LinearRelaxation* relaxation) {
  int64_t rhs = 0;
  if (MulIntoOverflow(capacity, width, &rhs) ||
      rhs >= kMaxIntegerValue.value() || rhs <= kMinIntegerValue.value()) {
    return;
  }

  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  const VariablesAssignment& assignment =
      model->GetOrCreate<Trail>()->Assignment();

  LinearConstraintBuilder lc(model, kMinIntegerValue, IntegerValue(rhs));
  for (const int i : active_indices) {
    const AffineExpression delta =
        negate_deltas ? deltas[i].Negated() : deltas[i];
    const int64_t d_min = integer_trail->LevelZeroLowerBound(delta).value();
    const int64_t d_max = integer_trail->LevelZeroUpperBound(delta).value();
    const int64_t t_min = integer_trail->LevelZeroLowerBound(times[i]).value();
    const int64_t t_max = integer_trail->LevelZeroUpperBound(times[i]).value();
    const int64_t w_min = t_end_plus_1 - t_max;
    const int64_t w_max = t_end_plus_1 - t_min;
    DCHECK_GE(w_min, 1);
    DCHECK_GE(w_max, w_min);

    const bool is_mandatory = assignment.LiteralIsTrue(presences[i]);
    if (is_mandatory && d_min == d_max) {
      int64_t c = 0;
      if (MulIntoOverflow(d_min, t_end_plus_1, &c)) return;
      lc.AddConstant(IntegerValue(c));
      lc.AddTerm(times[i], IntegerValue(-d_min));
    } else if (is_mandatory) {
      // Exact McCormick lower bound: d_min * w + w_min * d - d_min * w_min.
      int64_t dt_end = 0;
      int64_t dw = 0;
      if (MulIntoOverflow(d_min, t_end_plus_1, &dt_end) ||
          MulIntoOverflow(d_min, -w_min, &dw)) {
        return;
      }
      lc.AddConstant(IntegerValue(dt_end));
      lc.AddConstant(IntegerValue(dw));
      if (d_min != 0) lc.AddTerm(times[i], IntegerValue(-d_min));
      lc.AddTerm(delta, IntegerValue(w_min));
    } else {
      int64_t p_min = 0;
      if (MulIntoOverflow(d_min, d_min >= 0 ? w_min : w_max, &p_min)) return;
      IntegerVariable unused_var;
      bool unused_direct;
      if (encoder->LiteralOrNegationHasView(presences[i], &unused_var,
                                            &unused_direct)) {
        if (p_min != 0) {
          CHECK(lc.AddLiteralTerm(presences[i], IntegerValue(p_min)));
        }
      } else if (p_min < 0) {
        lc.AddConstant(IntegerValue(p_min));
      }
    }
  }
  MaybePushReservoirLinearConstraint(&lc, /*has_finite_lb=*/false,
                                     /*has_finite_ub=*/true, *integer_trail,
                                     relaxation);
}

}  // namespace

void AppendReservoirRelaxationAndCutGenerator(const ConstraintProto& ct,
                                              Model* model,
                                              LinearRelaxation* relaxation) {
  if (HasEnforcementLiteral(ct)) return;
  const ReservoirConstraintProto& reservoir = ct.reservoir();
  const int size = reservoir.time_exprs_size();
  if (size == 0) return;

  const int64_t min_level = reservoir.min_level();
  const int64_t max_level = reservoir.max_level();
  const bool has_lb = min_level > kMinIntegerValue.value();
  const bool has_ub = max_level < kMaxIntegerValue.value();
  if (!has_lb && !has_ub) return;

  auto* mapping = model->GetOrCreate<CpModelMapping>();
  auto* trivial_literals = model->GetOrCreate<TrivialLiterals>();
  const std::vector<AffineExpression> times =
      mapping->Affines(reservoir.time_exprs());
  const std::vector<AffineExpression> level_changes =
      mapping->Affines(reservoir.level_changes());
  std::vector<Literal> presences;
  presences.reserve(size);
  for (int i = 0; i < size; ++i) {
    if (!reservoir.active_literals().empty()) {
      presences.push_back(mapping->Literal(reservoir.active_literals(i)));
    } else {
      presences.push_back(trivial_literals->TrueLiteral());
    }
  }

  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  const VariablesAssignment& assignment =
      model->GetOrCreate<Trail>()->Assignment();

  std::vector<int> active_indices;
  active_indices.reserve(size);
  bool all_mandatory = true;
  bool all_fixed_demand = true;
  bool all_fixed_time = true;
  int64_t global_t_min = std::numeric_limits<int64_t>::max();
  int64_t global_t_max = std::numeric_limits<int64_t>::min();
  for (int i = 0; i < size; ++i) {
    if (assignment.LiteralIsFalse(presences[i])) continue;
    const int64_t d_min =
        integer_trail->LevelZeroLowerBound(level_changes[i]).value();
    const int64_t d_max =
        integer_trail->LevelZeroUpperBound(level_changes[i]).value();
    if (d_min == 0 && d_max == 0) continue;

    active_indices.push_back(i);
    if (!assignment.LiteralIsTrue(presences[i])) all_mandatory = false;
    if (d_min != d_max) all_fixed_demand = false;
    const int64_t t_min = integer_trail->LevelZeroLowerBound(times[i]).value();
    const int64_t t_max = integer_trail->LevelZeroUpperBound(times[i]).value();
    if (t_min != t_max) all_fixed_time = false;
    global_t_min = std::min(global_t_min, t_min);
    global_t_max = std::max(global_t_max, t_max);
  }
  if (active_indices.empty()) return;

  // 1. Static terminal-level relaxation:
  //    min_level <= sum_e z_e * d_e <= max_level.
  if (all_mandatory) {
    if (!all_fixed_demand) {
      LinearConstraintBuilder lc(
          model, has_lb ? IntegerValue(min_level) : kMinIntegerValue,
          has_ub ? IntegerValue(max_level) : kMaxIntegerValue);
      for (const int i : active_indices) {
        lc.AddTerm(level_changes[i], IntegerValue(1));
      }
      MaybePushReservoirLinearConstraint(&lc, has_lb, has_ub, *integer_trail,
                                         relaxation);
    }
  } else {
    if (has_ub) {
      LinearConstraintBuilder ub_lc(model, kMinIntegerValue,
                                    IntegerValue(max_level));
      for (const int i : active_indices) {
        if (assignment.LiteralIsTrue(presences[i])) {
          ub_lc.AddTerm(level_changes[i], IntegerValue(1));
        } else {
          const int64_t d_min =
              integer_trail->LevelZeroLowerBound(level_changes[i]).value();
          IntegerVariable unused_var;
          bool unused_direct;
          if (encoder->LiteralOrNegationHasView(presences[i], &unused_var,
                                                &unused_direct)) {
            if (d_min != 0) {
              CHECK(ub_lc.AddLiteralTerm(presences[i], IntegerValue(d_min)));
            }
          } else if (d_min < 0) {
            ub_lc.AddConstant(IntegerValue(d_min));
          }
        }
      }
      MaybePushReservoirLinearConstraint(&ub_lc, /*has_finite_lb=*/false,
                                         /*has_finite_ub=*/true, *integer_trail,
                                         relaxation);
    }
    if (has_lb) {
      LinearConstraintBuilder lb_lc(model, IntegerValue(min_level),
                                    kMaxIntegerValue);
      for (const int i : active_indices) {
        if (assignment.LiteralIsTrue(presences[i])) {
          lb_lc.AddTerm(level_changes[i], IntegerValue(1));
        } else {
          const int64_t d_max =
              integer_trail->LevelZeroUpperBound(level_changes[i]).value();
          IntegerVariable unused_var;
          bool unused_direct;
          if (encoder->LiteralOrNegationHasView(presences[i], &unused_var,
                                                &unused_direct)) {
            if (d_max != 0) {
              CHECK(lb_lc.AddLiteralTerm(presences[i], IntegerValue(d_max)));
            }
          } else if (d_max > 0) {
            lb_lc.AddConstant(IntegerValue(d_max));
          }
        }
      }
      MaybePushReservoirLinearConstraint(&lb_lc, /*has_finite_lb=*/true,
                                         /*has_finite_ub=*/false,
                                         *integer_trail, relaxation);
    }
  }

  // 2. Static global time-integral relaxation over [global_t_min,
  // global_t_max]:
  //    min_level * W <= sum_e z_e * d_e * (global_t_max + 1 - t_e)
  //                  <= max_level * W, where W = global_t_max - global_t_min
  //                  + 1.
  int64_t width = 0;
  if (!all_fixed_time && global_t_max < kMaxIntegerValue.value() &&
      !SubIntoOverflow(global_t_max, global_t_min, &width) &&
      !AddIntoOverflow(1, &width) && width > 0) {
    const int64_t t_end_plus_1 = global_t_max + 1;
    if (all_mandatory && all_fixed_demand) {
      IntegerValue lb = kMinIntegerValue;
      IntegerValue ub = kMaxIntegerValue;
      int64_t bound_val = 0;
      if (has_lb && !MulIntoOverflow(min_level, width, &bound_val) &&
          bound_val > kMinIntegerValue.value() &&
          bound_val < kMaxIntegerValue.value()) {
        lb = IntegerValue(bound_val);
      }
      if (has_ub && !MulIntoOverflow(max_level, width, &bound_val) &&
          bound_val > kMinIntegerValue.value() &&
          bound_val < kMaxIntegerValue.value()) {
        ub = IntegerValue(bound_val);
      }
      if (lb > kMinIntegerValue || ub < kMaxIntegerValue) {
        LinearConstraintBuilder lc(model, lb, ub);
        bool overflow = false;
        for (const int i : active_indices) {
          const int64_t d =
              integer_trail->LevelZeroLowerBound(level_changes[i]).value();
          int64_t c = 0;
          if (MulIntoOverflow(d, t_end_plus_1, &c)) {
            overflow = true;
            break;
          }
          lc.AddConstant(IntegerValue(c));
          lc.AddTerm(times[i], IntegerValue(-d));
        }
        if (!overflow) {
          MaybePushReservoirLinearConstraint(
              &lc, /*has_finite_lb=*/lb > kMinIntegerValue,
              /*has_finite_ub=*/ub < kMaxIntegerValue, *integer_trail,
              relaxation);
        }
      }
    } else {
      if (has_ub) {
        AddOneSidedReservoirGlobalIntegralRelaxation(
            times, level_changes, presences, active_indices, t_end_plus_1,
            width, max_level, /*negate_deltas=*/false, model, relaxation);
      }
      if (has_lb) {
        AddOneSidedReservoirGlobalIntegralRelaxation(
            times, level_changes, presences, active_indices, t_end_plus_1,
            width, -min_level, /*negate_deltas=*/true, model, relaxation);
      }
    }
  }

  // 3. Dynamic time-table and sub-window integral cut generators.
  if (model->GetOrCreate<SatParameters>()->linearization_level() > 1) {
    relaxation->cut_generators.push_back(CreateReservoirTimeTableCutGenerator(
        times, level_changes, presences, min_level, max_level, model));
    relaxation->cut_generators.push_back(CreateReservoirIntegralCutGenerator(
        times, level_changes, presences, min_level, max_level, model));
  }
}

// This relaxation will compute the bounding box of all tasks in the cumulative,
// and add the constraint that the sum of energies of each task must fit in the
// capacity * span area.
void AddCumulativeRelaxation(const AffineExpression& capacity,
                             SchedulingConstraintHelper* helper,
                             SchedulingDemandHelper* demands_helper,
                             const std::optional<AffineExpression>& makespan,
                             Model* model, LinearRelaxation* relaxation) {
  const int num_intervals = helper->NumTasks();
  if (!demands_helper->CacheAllEnergyValues()) return;

  IntegerValue min_of_starts = kMaxIntegerValue;
  IntegerValue max_of_ends = kMinIntegerValue;
  int num_variable_energies = 0;
  int num_optionals = 0;
  int64_t sizes_gcd = 0;
  int64_t demands_gcd = 0;
  int64_t num_active_intervals = 0;
  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  for (int index = 0; index < num_intervals; ++index) {
    if (helper->IsAbsent(index)) continue;
    if (helper->SizeMax(index) == 0 || demands_helper->DemandMax(index) == 0) {
      continue;
    }

    if (helper->IsOptional(index)) {
      if (demands_helper->EnergyMin(index) > 0) {
        num_optionals++;
      } else {
        continue;
      }
    }

    if (!helper->SizeIsFixed(index) || !demands_helper->DemandIsFixed(index)) {
      num_variable_energies++;
    }
    if (sizes_gcd != 1) {
      if (helper->SizeIsFixed(index)) {
        sizes_gcd = std::gcd(helper->SizeMin(index).value(), sizes_gcd);
      } else {
        sizes_gcd = 1;
      }
    }
    if (demands_gcd != 1) {
      if (demands_helper->DemandIsFixed(index)) {
        demands_gcd =
            std::gcd(demands_helper->DemandMin(index).value(), demands_gcd);
      } else {
        demands_gcd = 1;
      }
    }
    num_active_intervals++;
    min_of_starts = std::min(min_of_starts, helper->StartMin(index));
    max_of_ends = std::max(max_of_ends, helper->EndMax(index));
  }

  VLOG(2) << "Span [" << min_of_starts << ".." << max_of_ends << "] with "
          << num_optionals << " optional intervals, and "
          << num_variable_energies << " variable energy tasks out of "
          << num_active_intervals << "/" << num_intervals << " intervals"
          << (makespan.has_value() ? ", and 1 makespan" : "")
          << " sizes_gcd: " << sizes_gcd << " demands_gcd: " << demands_gcd;

  // There are no active intervals, no need to add the relaxation.
  if (num_active_intervals == 0) return;

  // If nothing is variable, and the coefficients cannot be reduced, the linear
  // relaxation will already be enforced by the scheduling propagators.
  if (num_variable_energies + num_optionals == 0 && sizes_gcd == 1 &&
      demands_gcd == 1) {
    return;
  }

  // Specialized case 1: sizes are fixed with a non 1 gcd and no makespan.
  if (sizes_gcd != 1 && !makespan.has_value()) {
    VLOG(2) << "Cumulative relaxation: sizes_gcd = " << sizes_gcd
            << ", demands_gcd = " << demands_gcd
            << ", no makespan, capacity is " << capacity;
    // We can simplify the capacity only if it is fixed.
    // TODO(user): We could use (capacity / demands_gcd) * demands_gcd.
    if (!integer_trail->IsFixed(capacity)) demands_gcd = 1;
    LinearConstraintBuilder lc(model, kMinIntegerValue, IntegerValue(0));
    for (int index = 0; index < num_intervals; ++index) {
      if (helper->IsAbsent(index)) continue;
      if (helper->SizeMax(index) == 0 ||
          demands_helper->DemandMax(index) == 0) {
        continue;
      }

      if (helper->IsOptional(index)) {
        const IntegerValue energy_min = demands_helper->EnergyMin(index);
        if (energy_min == 0) continue;
        DCHECK_EQ(energy_min % (sizes_gcd * demands_gcd), 0);
        if (!lc.AddLiteralTerm(helper->PresenceLiteral(index),
                               energy_min / sizes_gcd / demands_gcd)) {
          return;
        }
      } else {
        // Copy the decomposed energy.
        std::vector<LiteralValueValue> product =
            demands_helper->DecomposedEnergies()[index];
        if (!product.empty()) {
          // The energy is defined if the vector is not empty.
          // Let's reduce the coefficients.
          for (LiteralValueValue& entry : product) {
            DCHECK_EQ(entry.left_value % sizes_gcd, 0);
            entry.left_value /= sizes_gcd;
            DCHECK_EQ(entry.right_value % demands_gcd, 0);
            entry.right_value /= demands_gcd;
          }
          if (!lc.AddDecomposedProduct(product)) return;
        } else {
          // We know the size is fixed.
          const IntegerValue local_size =
              integer_trail->FixedValue(helper->Sizes()[index]);
          DCHECK_EQ(local_size % sizes_gcd, 0);
          if (demands_gcd == 1) {
            lc.AddTerm(demands_helper->Demands()[index],
                       local_size / sizes_gcd);
          } else {
            const IntegerValue local_demand =
                integer_trail->FixedValue(demands_helper->Demands()[index]);
            DCHECK_EQ(local_demand % demands_gcd, 0);
            lc.AddConstant(local_size * local_demand / sizes_gcd / demands_gcd);
          }
        }
      }
    }

    // Add the available energy of the cumulative.
    if (integer_trail->IsFixed(capacity)) {
      const IntegerValue span = max_of_ends - min_of_starts;
      const IntegerValue fixed_capacity = integer_trail->FixedValue(capacity);
      const IntegerValue cap_div(
          -MathUtil::FloorOfRatio(fixed_capacity.value(), demands_gcd));
      const IntegerValue span_div(
          MathUtil::FloorOfRatio(span.value(), sizes_gcd));
      IntegerValue prod;
      if (MulIntoOverflow(cap_div, span_div, &prod)) return;
      lc.AddConstant(prod);
    } else {
      DCHECK_EQ(demands_gcd, 1);
      lc.AddTerm(capacity, -(max_of_ends - min_of_starts) / sizes_gcd);
    }
    LinearConstraint built_lc;
    if (lc.BuildIntoConstraintAndCheckOverflow(&built_lc)) {
      relaxation->linear_constraints.push_back(std::move(built_lc));
    }
    return;
  }

  // TODO(user): Implement demands_gcd != 1 && capacity is fixed.

  LinearConstraintBuilder lc(model, kMinIntegerValue, IntegerValue(0));
  for (int index = 0; index < num_intervals; ++index) {
    if (helper->IsAbsent(index)) continue;
    if (helper->IsOptional(index)) {
      const IntegerValue energy_min = demands_helper->EnergyMin(index);
      if (energy_min == 0) continue;
      if (!lc.AddLiteralTerm(helper->PresenceLiteral(index), energy_min)) {
        return;
      }
    } else {
      const std::vector<LiteralValueValue>& product =
          demands_helper->DecomposedEnergies()[index];
      if (!product.empty()) {
        // The energy is defined if the vector is not empty.
        if (!lc.AddDecomposedProduct(product)) return;
      } else {
        // The energy is not a decomposed product, but it could still be
        // constant or linear. If not, a McCormick relaxation will be
        // introduced. AddQuadraticLowerBound() supports all cases.
        lc.AddQuadraticLowerBound(helper->Sizes()[index],
                                  demands_helper->Demands()[index],
                                  integer_trail);
      }
    }
  }

  // Create and link span_start and span_end to the starts and ends of the
  // tasks.
  //
  // TODO(user): In some cases, we could have only one task that can be
  // first.
  IntegerValue max_for_overflow_check = std::max(-min_of_starts, max_of_ends);
  AffineExpression span_start = min_of_starts;
  if (makespan.has_value()) {
    // If all intervals are optional or with zero duration, min_of_starts can
    // be larger than makespan. For this case, the relaxation
    // `Area <= Capacity * (Makespan - MinStarts) < 0` is invalid.
    span_start =
        std::min(min_of_starts, integer_trail->LowerBound(makespan.value()));
    max_for_overflow_check = std::max(
        max_for_overflow_check, integer_trail->UpperBound(makespan.value()));
  }
  if (ProdOverflow(max_for_overflow_check,
                   integer_trail->UpperBound(capacity))) {
    return;
  }
  const AffineExpression span_end =
      makespan.has_value() ? makespan.value() : max_of_ends;
  lc.AddTerm(span_end, -integer_trail->UpperBound(capacity));
  lc.AddTerm(span_start, integer_trail->UpperBound(capacity));
  LinearConstraint built_lc;
  if (lc.BuildIntoConstraintAndCheckOverflow(&built_lc)) {
    relaxation->linear_constraints.push_back(std::move(built_lc));
  }
}

namespace {
using AffineExprKey = std::tuple<int, int64_t, int64_t>;
using SizePairKey = std::pair<AffineExprKey, AffineExprKey>;

SizePairKey CanonicalSizePairKey(const AffineExpression& a,
                                 const AffineExpression& b) {
  const AffineExprKey ka(a.var.value(), a.coeff.value(), a.constant.value());
  const AffineExprKey kb(b.var.value(), b.coeff.value(), b.constant.value());
  return std::minmax(ka, kb);
}

void AppendNoOverlap2dRelaxationForComponent(
    absl::Span<const int> component, Model* model,
    NoOverlap2DConstraintHelper* no_overlap_helper,
    LinearConstraintManager* manager,
    const absl::flat_hash_map<SizePairKey, std::vector<LiteralValueValue>>&
        energies) {
  std::optional<Rectangle> bounding_box;
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  for (const int b : component) {
    const Rectangle curr_bounding_box =
        no_overlap_helper->GetLevelZeroBoundingRectangle(b);
    if (curr_bounding_box.x_min > curr_bounding_box.x_max ||
        curr_bounding_box.y_min > curr_bounding_box.y_max) {
      // This can happen if the box must be absent.
      continue;
    }
    if (bounding_box.has_value()) {
      bounding_box->GrowToInclude(
          no_overlap_helper->GetLevelZeroBoundingRectangle(b));
    } else {
      bounding_box = no_overlap_helper->GetLevelZeroBoundingRectangle(b);
    }
  }

  if (!bounding_box.has_value()) {
    // All boxes must be absent.
    return;
  }

  const IntegerValue max_area = bounding_box->CapArea();
  if (max_area >= kMaxIntegerValue) return;

  LinearConstraintBuilder lc(model, IntegerValue(0), max_area);
  for (const int b : component) {
    if (no_overlap_helper->IsPresent(b)) {
      const AffineExpression& x_size_affine =
          no_overlap_helper->x_helper().Sizes()[b];
      const AffineExpression& y_size_affine =
          no_overlap_helper->y_helper().Sizes()[b];
      const auto it =
          energies.find(CanonicalSizePairKey(x_size_affine, y_size_affine));
      if (it != energies.end()) {
        if (!lc.AddDecomposedProduct(it->second)) return;
      } else {
        lc.AddQuadraticLowerBound(x_size_affine, y_size_affine, integer_trail);
      }
    } else if (no_overlap_helper->x_helper().IsPresent(b) ||
               no_overlap_helper->y_helper().IsPresent(b) ||
               (no_overlap_helper->x_helper().PresenceLiteral(b) ==
                no_overlap_helper->y_helper().PresenceLiteral(b))) {
      // We have only one active literal.
      const Literal presence_literal =
          no_overlap_helper->x_helper().IsPresent(b)
              ? no_overlap_helper->y_helper().PresenceLiteral(b)
              : no_overlap_helper->x_helper().PresenceLiteral(b);
      const auto& [x_size, y_size] =
          no_overlap_helper->GetLevelZeroBoxSizesMin(b);
      const IntegerValue area_min = x_size * y_size;
      if (area_min > 0) {
        // Not including the term if we don't have a view is ok.
        (void)lc.AddLiteralTerm(presence_literal, area_min);
      }
    }
  }
  LinearConstraint ct;
  if (!lc.BuildIntoConstraintAndCheckOverflow(&ct)) return;
  if (ct.num_terms == 0) return;
  manager->Add(std::move(ct));
}

// Adds the energetic relaxation sum(areas) <= bounding box area.
void AppendNoOverlap2dRelaxation(const ConstraintProto& ct, Model* model,
                                 LinearRelaxation* relaxation) {
  CHECK(ct.has_no_overlap_2d());
  // TODO(user): add support for enforcement literals?
  if (HasEnforcementLiteral(ct)) return;

  auto* mapping = model->GetOrCreate<CpModelMapping>();
  std::vector<IntervalVariable> x_intervals =
      mapping->Intervals(ct.no_overlap_2d().x_intervals());
  std::vector<IntervalVariable> y_intervals =
      mapping->Intervals(ct.no_overlap_2d().y_intervals());

  auto* intervals_repository = model->GetOrCreate<IntervalsRepository>();
  NoOverlap2DConstraintHelper* no_overlap_helper =
      intervals_repository->GetOrCreate2DHelper(/*enforcement_literals=*/{},
                                                x_intervals, y_intervals);
  auto* product_decomposer = model->GetOrCreate<ProductDecomposer>();
  auto* integer_encoder = model->GetOrCreate<IntegerEncoder>();

  absl::flat_hash_map<SizePairKey, std::vector<LiteralValueValue>> energies;
  std::vector<IntegerVariable> energy_vars;
  for (int b = 0; b < no_overlap_helper->NumBoxes(); ++b) {
    if (!no_overlap_helper->IsPresent(b)) continue;
    const AffineExpression& x_size_affine =
        no_overlap_helper->x_helper().Sizes()[b];
    const AffineExpression& y_size_affine =
        no_overlap_helper->y_helper().Sizes()[b];
    const SizePairKey key = CanonicalSizePairKey(x_size_affine, y_size_affine);
    if (energies.contains(key)) continue;
    std::vector<LiteralValueValue> decomposed =
        product_decomposer->TryToDecompose(x_size_affine, y_size_affine);
    if (decomposed.empty()) continue;
    bool all_have_views = true;
    std::vector<IntegerVariable> box_vars;
    box_vars.reserve(decomposed.size());
    for (const LiteralValueValue& term : decomposed) {
      IntegerVariable view = kNoIntegerVariable;
      if (!integer_encoder->LiteralOrNegationHasView(term.literal, &view)) {
        all_have_views = false;
        break;
      }
      box_vars.push_back(PositiveVariable(view));
    }
    if (!all_have_views) continue;
    energy_vars.insert(energy_vars.end(), box_vars.begin(), box_vars.end());
    energies.emplace(key, std::move(decomposed));
  }

  CutGenerator& result = relaxation->cut_generators.emplace_back();
  result.only_run_at_level_zero = true;

  AddIntegerVariableFromIntervals(
      &no_overlap_helper->x_helper(), model, &result.vars,
      IntegerVariablesToAddMask::kSize | IntegerVariablesToAddMask::kPresence);
  AddIntegerVariableFromIntervals(
      &no_overlap_helper->y_helper(), model, &result.vars,
      IntegerVariablesToAddMask::kSize | IntegerVariablesToAddMask::kPresence);
  result.vars.insert(result.vars.end(), energy_vars.begin(), energy_vars.end());
  gtl::STLSortAndRemoveDuplicates(&result.vars);
  result.generate_cuts = [no_overlap_helper, model,
                          energies = std::move(energies),
                          last_level_zero_bound_change_idx = int64_t{-1}](
                             LinearConstraintManager* manager) mutable {
    if (last_level_zero_bound_change_idx ==
        no_overlap_helper->LastLevelZeroChangeIdx()) {
      return true;
    }
    last_level_zero_bound_change_idx =
        no_overlap_helper->LastLevelZeroChangeIdx();
    for (const auto& component : no_overlap_helper->connected_components()) {
      AppendNoOverlap2dRelaxationForComponent(
          component, model, no_overlap_helper, manager, energies);
    }
    return true;
  };
}
}  // namespace

void AppendLinMaxRelaxationPart1(const ConstraintProto& ct, Model* model,
                                 LinearRelaxation* relaxation,
                                 ActivityBoundHelper* activity_helper) {
  auto* mapping = model->GetOrCreate<CpModelMapping>();

  // We want to linearize target = max(exprs[1], exprs[2], ..., exprs[d]).
  // Part 1: Encode target >= max(exprs[1], exprs[2], ..., exprs[d])
  const LinearExpression negated_target =
      NegationOf(mapping->GetExprFromProto(ct.lin_max().target()));
  for (int i = 0; i < ct.lin_max().exprs_size(); ++i) {
    const LinearExpression expr =
        mapping->GetExprFromProto(ct.lin_max().exprs(i));
    LinearConstraintBuilder lc(model, kMinIntegerValue, IntegerValue(0));
    lc.AddLinearExpression(negated_target);
    lc.AddLinearExpression(expr);
    LinearConstraint built_ct;
    if (!lc.BuildIntoConstraintAndCheckOverflow(&built_ct)) continue;
    AppendLinearConstraintRelaxation(ct.enforcement_literal(),
                                     std::move(built_ct), model, relaxation,
                                     activity_helper);
  }
}

// TODO(user): experiment with:
//   1) remove this code
//   2) keep this code
//   3) remove this code and create the cut generator at level 1.
void AppendMaxAffineRelaxation(const ConstraintProto& ct, Model* model,
                               LinearRelaxation* relaxation,
                               ActivityBoundHelper* activity_helper) {
  IntegerVariable var;
  std::vector<std::pair<IntegerValue, IntegerValue>> affines;
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  CollectAffineExpressionWithSingleVariable(ct, mapping, &var, &affines);
  if (var == kNoIntegerVariable ||
      model->GetOrCreate<IntegerTrail>()->IsFixed(var)) {
    return;
  }

  CHECK(VariableIsPositive(var));
  const LinearExpression target_expr =
      PositiveVarExpr(mapping->GetExprFromProto(ct.lin_max().target()));
  LinearConstraintBuilder builder(model);
  if (BuildMaxAffineUpConstraint(target_expr, var, affines, model, &builder)) {
    AppendLinearConstraintRelaxation(ct.enforcement_literal(), builder.Build(),
                                     model, relaxation, activity_helper);
  }
}

namespace {
void AddMaxAffineCutGenerator(const ConstraintProto& ct, Model* model,
                              LinearRelaxation* relaxation) {
  IntegerVariable var;
  std::vector<std::pair<IntegerValue, IntegerValue>> affines;
  auto* mapping = model->GetOrCreate<CpModelMapping>();
  CollectAffineExpressionWithSingleVariable(ct, mapping, &var, &affines);
  if (var == kNoIntegerVariable ||
      model->GetOrCreate<IntegerTrail>()->IsFixed(var)) {
    return;
  }

  // If the target is constant, propagation is enough.
  if (ct.lin_max().target().vars().empty()) return;

  const LinearExpression target_expr =
      PositiveVarExpr(mapping->GetExprFromProto(ct.lin_max().target()));
  relaxation->cut_generators.push_back(CreateMaxAffineCutGenerator(
      target_expr, var, affines, "AffineMax", model));
}
}  // namespace

// Part 2: Encode upper bound on X.
//
// Add linking constraint to the CP solver
// sum zi = 1 and for all i, zi => max = expr_i.
void AppendLinMaxRelaxationPart2(IntegerVariable target,
                                 absl::Span<const Literal> alternative_literals,
                                 absl::Span<const LinearExpression> exprs,
                                 Model* model, LinearRelaxation* relaxation) {
  const int num_exprs = exprs.size();

  // First add the CP constraints.
  for (int i = 0; i < num_exprs; ++i) {
    LinearExpression local_expr;
    local_expr.vars = NegationOf(exprs[i].vars);
    local_expr.vars.push_back(target);
    local_expr.coeffs = exprs[i].coeffs;
    local_expr.coeffs.push_back(IntegerValue(1));
    AddWeightedSumLowerOrEqual({alternative_literals[i]}, local_expr.vars,
                               local_expr.coeffs, exprs[i].offset.value(),
                               model);
  }

  // For the relaxation, we use different constraints with a stronger linear
  // relaxation as explained in the .h
  std::vector<std::vector<IntegerValue>> sum_of_max_corner_diff(
      num_exprs, std::vector<IntegerValue>(num_exprs, IntegerValue(0)));

  // Cache coefficients.
  // TODO(user): Remove hash_map ?
  absl::flat_hash_map<std::pair<int, IntegerVariable>, IntegerValue> cache;
  for (int i = 0; i < num_exprs; ++i) {
    for (int j = 0; j < exprs[i].vars.size(); ++j) {
      cache[std::make_pair(i, exprs[i].vars[j])] = exprs[i].coeffs[j];
    }
  }
  const auto get_coeff = [&cache](IntegerVariable var, int index) {
    const auto it = cache.find(std::make_pair(index, var));
    if (it == cache.end()) return IntegerValue(0);
    return it->second;
  };

  IntegerTrail* integer_trail = model->GetOrCreate<IntegerTrail>();
  std::vector<IntegerVariable> active_vars;
  for (int i = 0; i + 1 < num_exprs; ++i) {
    for (int j = i + 1; j < num_exprs; ++j) {
      active_vars = exprs[i].vars;
      active_vars.insert(active_vars.end(), exprs[j].vars.begin(),
                         exprs[j].vars.end());
      gtl::STLSortAndRemoveDuplicates(&active_vars);
      for (const IntegerVariable x_var : active_vars) {
        const IntegerValue diff = get_coeff(x_var, j) - get_coeff(x_var, i);
        if (diff == 0) continue;

        const IntegerValue lb = integer_trail->LevelZeroLowerBound(x_var);
        const IntegerValue ub = integer_trail->LevelZeroUpperBound(x_var);
        sum_of_max_corner_diff[i][j] += std::max(diff * lb, diff * ub);
        sum_of_max_corner_diff[j][i] += std::max(-diff * lb, -diff * ub);
      }
    }
  }

  for (int i = 0; i < num_exprs; ++i) {
    LinearConstraintBuilder lc(model, kMinIntegerValue, IntegerValue(0));
    lc.AddTerm(target, IntegerValue(1));
    for (int j = 0; j < exprs[i].vars.size(); ++j) {
      lc.AddTerm(exprs[i].vars[j], -exprs[i].coeffs[j]);
    }
    for (int j = 0; j < num_exprs; ++j) {
      CHECK(lc.AddLiteralTerm(alternative_literals[j],
                              -exprs[j].offset - sum_of_max_corner_diff[i][j]));
    }
    LinearConstraint built_lc;
    if (lc.BuildIntoConstraintAndCheckOverflow(&built_lc)) {
      relaxation->linear_constraints.push_back(std::move(built_lc));
    }
  }
}

void AppendLinearConstraintRelaxation(const ConstraintProto& ct, Model* model,
                                      LinearRelaxation* relaxation,
                                      ActivityBoundHelper* activity_helper) {
  // Note that we ignore the holes in the domain.
  //
  // TODO(user): In LoadLinearConstraint() we already created intermediate
  // Booleans for each disjoint interval, we should reuse them here if
  // possible.
  //
  // TODO(user): process the "at most one" part of a == 1 separately?
  const IntegerValue rhs_domain_min = IntegerValue(ct.linear().domain(0));
  const IntegerValue rhs_domain_max =
      IntegerValue(ct.linear().domain(ct.linear().domain_size() - 1));
  if (rhs_domain_min == kint64min && rhs_domain_max == kint64max) return;

  LinearConstraintBuilder lc(model, rhs_domain_min, rhs_domain_max);
  auto* mapping = model->Get<CpModelMapping>();
  for (int i = 0; i < ct.linear().vars_size(); i++) {
    const int ref = ct.linear().vars(i);
    const IntegerVariable int_var = mapping->Integer(ref);
    // Everything here should have a view.
    CHECK_NE(int_var, kNoIntegerVariable);
    const int64_t coeff = ct.linear().coeffs(i);
    lc.AddTerm(int_var, IntegerValue(coeff));
  }
  if (!HasEnforcementLiteral(ct)) {
    // Non-reified version.
    relaxation->linear_constraints.push_back(lc.Build());
    return;
  }

  // Already dealt with?
  if (ct.linear().vars().size() == 1 &&
      mapping->IsLinear1EncodingConstraint(&ct)) {
    ++relaxation->counters.num_skipped_linear1;
    return;
  }
  if (ct.linear().vars_size() == 1 && ct.linear().domain_size() == 2 &&
      ct.linear().domain(0) == ct.linear().domain(1) &&
      ct.linear().coeffs(0) == 1 && ct.enforcement_literal_size() == 1 &&
      relaxation->already_relaxed_implied_values.contains(
          {mapping->Literal(ct.enforcement_literal(0)),
           mapping->Integer(ct.linear().vars(0)), ct.linear().domain(0)})) {
    ++relaxation->counters.num_skipped_linear1;
    return;
  }

  // Reified version.
  AppendLinearConstraintRelaxation(ct.enforcement_literal(), lc.Build(), model,
                                   relaxation, activity_helper);
}

void AppendLinearConstraintRelaxation(absl::Span<const int> enforcement,
                                      LinearConstraint&& linear_constraint,
                                      Model* model,
                                      LinearRelaxation* relaxation,
                                      ActivityBoundHelper* activity_helper) {
  for (int i = 0; i < linear_constraint.num_terms; ++i) {
    if (AtMinOrMaxInt64I(linear_constraint.coeffs[i])) return;
  }
  if (enforcement.empty()) {
    if (!PossibleOverflow(*model->GetOrCreate<IntegerTrail>(),
                          linear_constraint)) {
      relaxation->linear_constraints.push_back(std::move(linear_constraint));
    }
    return;
  }

  // Only do that at high linearization level.
  if (model->GetOrCreate<SatParameters>()->linearization_level() <= 1) {
    return;
  }

  auto* mapping = model->Get<CpModelMapping>();
  std::vector<Literal> enforcing_literals;
  enforcing_literals.reserve(enforcement.size());
  for (const int enforcement_ref : enforcement) {
    enforcing_literals.push_back(mapping->Literal(enforcement_ref));
  }

  bool lb_done = false;
  bool ub_done = false;

  // For multi-enforced linear1, we try to have tighter big-M.
  // This triggers on miplib/ns1111636.mps
  //
  // TODO(user): Generalize to more multi-enforced constraints.
  if (enforcing_literals.size() > 1 && linear_constraint.num_terms == 1) {
    // The constraint is enforcements => var \in [rhs_lb, rhs_ub]
    const IntegerVariable var = linear_constraint.vars[0];
    const IntegerValue coeff = linear_constraint.coeffs[0];
    IntegerValue rhs_lb;
    IntegerValue rhs_ub;
    if (coeff > 0) {
      rhs_lb = CeilRatio(linear_constraint.lb, coeff);
      rhs_ub = FloorRatio(linear_constraint.ub, coeff);
    } else {
      rhs_lb = CeilRatio(-linear_constraint.ub, -coeff);
      rhs_ub = FloorRatio(-linear_constraint.lb, -coeff);
    }

    const auto* implied_bounds = model->Get<ImpliedBounds>();
    if (implied_bounds != nullptr) {
      const auto* integer_trail = model->GetOrCreate<IntegerTrail>();
      const IntegerValue root_var_lb = integer_trail->LowerBound(var);
      const IntegerValue root_var_ub = integer_trail->UpperBound(var);

      // TODO(user): We can probably be even tighter by exploiting more than
      // the best lb/ub implied by a single literal.
      Literal best_lb_lit;
      Literal best_ub_lit;
      IntegerValue best_lb = root_var_lb;
      IntegerValue best_ub = root_var_ub;
      for (const Literal lit : enforcing_literals) {
        const auto [lb, ub] = implied_bounds->GetImpliedBounds(lit, var);
        if (ub < best_ub) {
          best_ub_lit = lit;
          best_ub = ub;
        }
        if (lb > best_lb) {
          best_lb_lit = lit;
          best_lb = lb;
        }
      }

      if (rhs_ub < root_var_ub && best_ub < root_var_ub) {
        // Rather than having X <= rhs_ub + initialBigM * (sum_not_enforced)
        //
        // We can do X <= rhs_ub + initialBigM * Not(best_ub_lit) + tighterBigM
        // * others;
        const IntegerValue initialBigM = root_var_ub - rhs_ub;
        const IntegerValue tighterBigM = best_ub - rhs_ub;
        LinearConstraintBuilder lc(model, kMinIntegerValue, rhs_ub);
        if (tighterBigM > 0) {
          lc.AddTerm(var, IntegerValue(1));
          CHECK(lc.AddLiteralTerm(best_ub_lit.Negated(), -initialBigM));
          for (const Literal lit : enforcing_literals) {
            if (lit == best_ub_lit) continue;
            CHECK(lc.AddLiteralTerm(lit.Negated(), -tighterBigM));
          }
        } else {
          // The basic best_ub_lit => linear1 is tighter.
          lc.ResetBounds(kMinIntegerValue, best_ub);
          lc.AddTerm(var, IntegerValue(1));
          CHECK(lc.AddLiteralTerm(best_ub_lit.Negated(),
                                  -(root_var_ub - best_ub)));
        }

        // Add the tighter constraint.
        LinearConstraint built_ct;
        if (lc.BuildIntoConstraintAndCheckOverflow(&built_ct) &&
            !PossibleOverflow(*integer_trail, built_ct)) {
          ub_done = true;
          ++relaxation->counters.num_tighter_multi_enforced_linear1;
          relaxation->linear_constraints.push_back(std::move(built_ct));
        }
      }

      if (rhs_lb > root_var_lb && best_lb > root_var_lb) {
        // X + initialBigM * (sum_not_enforced) >= rhs_lb;
        const IntegerValue initialBigM = rhs_lb - root_var_lb;
        const IntegerValue tighterBigM = rhs_lb - best_lb;

        LinearConstraintBuilder lc(model, rhs_lb, kMaxIntegerValue);
        if (tighterBigM > 0) {
          lc.AddTerm(var, IntegerValue(1));
          CHECK(lc.AddLiteralTerm(best_lb_lit.Negated(), initialBigM));
          for (const Literal lit : enforcing_literals) {
            if (lit == best_lb_lit) continue;
            CHECK(lc.AddLiteralTerm(lit.Negated(), tighterBigM));
          }
        } else {
          // The basic best_lb_lit => linear1 is tighter.
          lc.ResetBounds(best_lb, kMaxIntegerValue);
          lc.AddTerm(var, IntegerValue(1));
          CHECK(lc.AddLiteralTerm(best_lb_lit.Negated(),
                                  (best_lb - root_var_lb)));
        }

        // Add the tighter constraint.
        LinearConstraint built_ct;
        if (lc.BuildIntoConstraintAndCheckOverflow(&built_ct) &&
            !PossibleOverflow(*integer_trail, built_ct)) {
          lb_done = true;
          ++relaxation->counters.num_tighter_multi_enforced_linear1;
          relaxation->linear_constraints.push_back(std::move(built_ct));
        }
      }
    }
  }

  // Compute min/max activity.
  std::vector<std::pair<int, int64_t>> bool_terms;
  IntegerValue min_activity(0);
  IntegerValue max_activity(0);
  const auto integer_trail = model->GetOrCreate<IntegerTrail>();
  for (int i = 0; i < linear_constraint.num_terms; i++) {
    const IntegerValue coeff = linear_constraint.coeffs[i];
    const IntegerVariable int_var = linear_constraint.vars[i];
    const int ref = mapping->GetProtoVariableFromIntegerVariable(int_var);

    const IntegerValue lb = integer_trail->LowerBound(int_var);
    const IntegerValue ub = integer_trail->UpperBound(int_var);
    if (lb == 0 && ub == 1 && activity_helper != nullptr && ref != -1) {
      bool_terms.push_back({ref, coeff.value()});
    } else {
      if (coeff > 0) {
        min_activity += coeff * lb;
        max_activity += coeff * ub;
      } else {
        min_activity += coeff * ub;
        max_activity += coeff * lb;
      }
    }
  }
  if (activity_helper != nullptr) {
    min_activity +=
        IntegerValue(activity_helper->ComputeMinActivity(bool_terms));
    max_activity +=
        IntegerValue(activity_helper->ComputeMaxActivity(bool_terms));
  }

  if (!lb_done && linear_constraint.lb > min_activity) {
    // And(ei) => terms >= linear_constraint.lb
    // <=> Sum_i (~ei * (linear_constraint.lb - min_activity)) + terms >=
    // rhs_domain_min
    LinearConstraintBuilder lc(model, linear_constraint.lb, kMaxIntegerValue);
    const IntegerValue term = CapSubI(linear_constraint.lb, min_activity);
    if (AtMinOrMaxInt64I(term) && !enforcing_literals.empty()) return;
    for (const Literal& literal : enforcing_literals) {
      CHECK(lc.AddLiteralTerm(literal.Negated(), term));
    }
    for (int i = 0; i < linear_constraint.num_terms; i++) {
      lc.AddTerm(linear_constraint.vars[i], linear_constraint.coeffs[i]);
    }
    LinearConstraint built_ct;
    if (lc.BuildIntoConstraintAndCheckOverflow(&built_ct) &&
        !PossibleOverflow(*integer_trail, built_ct)) {
      relaxation->linear_constraints.push_back(std::move(built_ct));
    }
  }
  if (!ub_done && linear_constraint.ub < max_activity) {
    // And(ei) => terms <= linear_constraint.ub
    // <=> Sum_i (~ei * (linear_constraint.ub - max_activity)) + terms <=
    // linear_constraint.ub
    LinearConstraintBuilder lc(model, kMinIntegerValue, linear_constraint.ub);
    const IntegerValue term = CapSubI(linear_constraint.ub, max_activity);
    if (AtMinOrMaxInt64I(term) && !enforcing_literals.empty()) return;
    for (const Literal& literal : enforcing_literals) {
      CHECK(lc.AddLiteralTerm(literal.Negated(), term));
    }
    for (int i = 0; i < linear_constraint.num_terms; i++) {
      lc.AddTerm(linear_constraint.vars[i], linear_constraint.coeffs[i]);
    }
    LinearConstraint built_ct;
    if (lc.BuildIntoConstraintAndCheckOverflow(&built_ct) &&
        !PossibleOverflow(*integer_trail, built_ct)) {
      relaxation->linear_constraints.push_back(std::move(built_ct));
    }
  }
}

// Add a static and a dynamic linear relaxation of the CP constraint to the set
// of linear constraints. The higher linearization_level is, the more types of
// constraints we encode. This method should be called only for
// linearization_level > 0. The static part is just called a relaxation and is
// called at the root node of the search. The dynamic part is implemented
// through a set of linear cut generators that will be called throughout the
// search.
//
// TODO(user): In full generality, we could encode all the constraints as an LP.
// TODO(user): Add unit tests for this method.
// TODO(user): Remove and merge with model loading.
void TryToLinearizeConstraint(const CpModelProto& /*model_proto*/,
                              const ConstraintProto& ct,
                              int linearization_level, Model* model,
                              LinearRelaxation* relaxation,
                              ActivityBoundHelper* activity_helper) {
  CHECK_EQ(model->GetOrCreate<SatSolver>()->CurrentDecisionLevel(), 0);
  DCHECK_GT(linearization_level, 0);

  const int old_index = relaxation->linear_constraints.size();
  switch (ct.constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr: {
      if (linearization_level > 1) {
        AppendBoolOrRelaxation(ct, model, relaxation);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kBoolAnd: {
      if (linearization_level > 1) {
        AppendBoolAndRelaxation(ct, model, relaxation, activity_helper);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAtMostOne: {
      AppendAtMostOneRelaxation(ct, model, relaxation);
      break;
    }
    case ConstraintProto::ConstraintCase::kExactlyOne: {
      AppendExactlyOneRelaxation(ct, model, relaxation);
      break;
    }
    case ConstraintProto::ConstraintCase::kIntProd: {
      // TODO(user): add support for enforcement literals.
      if (!HasEnforcementLiteral(ct)) {
        const LinearArgumentProto& int_prod = ct.int_prod();
        if (int_prod.exprs_size() == 2 &&
            LinearExpressionProtosAreEqual(int_prod.exprs(0),
                                           int_prod.exprs(1))) {
          AppendSquareRelaxation(ct, model, relaxation);
          AddSquareCutGenerator(ct, linearization_level, model, relaxation);
        } else {
          // No relaxation, just a cut generator.
          AddIntProdCutGenerator(ct, linearization_level, model, relaxation);
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kLinMax: {
      AppendLinMaxRelaxationPart1(ct, model, relaxation, activity_helper);
      const bool is_affine_max =
          ExpressionsContainsOnlyOneVar(ct.lin_max().exprs());
      if (is_affine_max) {
        AppendMaxAffineRelaxation(ct, model, relaxation, activity_helper);
      }

      // Add cut generators.
      // TODO(user): add support for enforcement literals.
      if (linearization_level > 1 && !HasEnforcementLiteral(ct)) {
        if (is_affine_max) {
          AddMaxAffineCutGenerator(ct, model, relaxation);
        } else if (ct.lin_max().exprs().size() < 100) {
          AddLinMaxCutGenerator(ct, model, relaxation);
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAllDiff: {
      // TODO(user): add support for enforcement literals.
      if (!HasEnforcementLiteral(ct)) {
        AddAllDiffRelaxationAndCutGenerator(ct, linearization_level, model,
                                            relaxation);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kLinear: {
      AppendLinearConstraintRelaxation(ct, model, relaxation, activity_helper);
      break;
    }
    case ConstraintProto::ConstraintCase::kCircuit: {
      // TODO(user): add support for enforcement literals?
      if (!HasEnforcementLiteral(ct)) {
        AppendCircuitRelaxation(ct, model, relaxation);
        if (linearization_level > 1) {
          AddCircuitCutGenerator(ct, model, relaxation);
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kRoutes: {
      // TODO(user): add support for enforcement literals?
      if (!HasEnforcementLiteral(ct)) {
        AppendRoutesRelaxation(ct, model, relaxation);
        if (linearization_level > 1) {
          AddRoutesCutGenerator(ct, model, relaxation);
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kNoOverlap: {
      AppendNoOverlapRelaxationAndCutGenerator(ct, model, relaxation);
      break;
    }
    case ConstraintProto::ConstraintCase::kCumulative: {
      AppendCumulativeRelaxationAndCutGenerator(ct, model, relaxation);
      break;
    }
    case ConstraintProto::ConstraintCase::kReservoir: {
      AppendReservoirRelaxationAndCutGenerator(ct, model, relaxation);
      break;
    }
    case ConstraintProto::ConstraintCase::kNoOverlap2D: {
      // TODO(user): Use the same pattern as the other 2 scheduling methods:
      //   - single function
      //   - generate helpers once
      //
      // Adds an energetic relaxation (sum of areas fits in bounding box).
      AppendNoOverlap2dRelaxation(ct, model, relaxation);
      if (linearization_level > 1) {
        // Adds a completion time cut generator and an energetic cut generator.
        AddNoOverlap2dCutGenerator(ct, model, relaxation);
      }
      break;
    }
    default: {
    }
  }

  if (DEBUG_MODE) {
    const auto& integer_trail = *model->GetOrCreate<IntegerTrail>();
    for (int i = old_index; i < relaxation->linear_constraints.size(); ++i) {
      const bool issue =
          PossibleOverflow(integer_trail, relaxation->linear_constraints[i]);
      if (issue) {
        LOG(INFO) << "Possible overflow in linearization of: "
                  << google::protobuf::ShortFormat(ct);
      }
    }
  }
}

// Cut generators.

void AddIntProdCutGenerator(const ConstraintProto& ct, int linearization_level,
                            Model* m, LinearRelaxation* relaxation) {
  if (HasEnforcementLiteral(ct)) return;
  if (ct.int_prod().exprs_size() != 2) return;
  auto* mapping = m->GetOrCreate<CpModelMapping>();

  // Constraint is z == x * y.
  AffineExpression z = mapping->Affine(ct.int_prod().target());
  AffineExpression x = mapping->Affine(ct.int_prod().exprs(0));
  AffineExpression y = mapping->Affine(ct.int_prod().exprs(1));

  // We currently only support variables with non-negative domains.
  //
  // TODO(user): do something about it, as if this happened, these constraints
  // will not appear in the LP at all !
  IntegerTrail* const integer_trail = m->GetOrCreate<IntegerTrail>();
  const IntegerValue x_lb = integer_trail->LowerBound(x);
  const IntegerValue x_ub = integer_trail->UpperBound(x);
  if (x_lb < 0 && x_ub > 0) return;
  const IntegerValue y_lb = integer_trail->LowerBound(y);
  const IntegerValue y_ub = integer_trail->UpperBound(y);
  if (y_lb < 0 && y_ub > 0) return;

  // Change signs to return to the case where all variables are a domain
  // with non-negative values only.
  if (x_ub <= 0) {
    x = x.Negated();
    z = z.Negated();
  }
  if (y_ub <= 0) {
    y = y.Negated();
    z = z.Negated();
  }

  relaxation->cut_generators.push_back(CreatePositiveMultiplicationCutGenerator(
      z, x, y, linearization_level, m));
}

void AppendSquareRelaxation(const ConstraintProto& ct, Model* m,
                            LinearRelaxation* relaxation) {
  // Constraint is square == x * x.
  if (HasEnforcementLiteral(ct)) return;
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const AffineExpression square = mapping->Affine(ct.int_prod().target());
  const AffineExpression x = mapping->Affine(ct.int_prod().exprs(0));

  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  const IntegerValue x_lb = integer_trail->LevelZeroLowerBound(x);
  const IntegerValue x_ub = integer_trail->LevelZeroUpperBound(x);
  if (x_lb == x_ub) return;

  // Check for potential overflows.
  if (x_ub > (int64_t{1} << 31)) return;
  if (x_lb < -(int64_t{1} << 31)) return;
  if (IntTypeAbs(x.coeff) > (int64_t{1} << 29) ||
      IntTypeAbs(x.constant) > (int64_t{1} << 29) ||
      IntTypeAbs(square.constant) > (int64_t{1} << 60)) {
    return;
  }

  relaxation->linear_constraints.push_back(
      ComputeHyperplanAboveSquare(x, square, x_lb, x_ub));

  relaxation->linear_constraints.push_back(
      ComputeHyperplanBelowSquare(x, square, x_lb));

  // TODO(user): We could add all or some below_hyperplans.
  if (x_lb + 1 < x_ub) {
    // The hyperplane will be x_ub - 1 and x_ub.
    relaxation->linear_constraints.push_back(
        ComputeHyperplanBelowSquare(x, square, x_ub - 1));
  }
}

void AddSquareCutGenerator(const ConstraintProto& ct, int linearization_level,
                           Model* m, LinearRelaxation* relaxation) {
  // Constraint is square == x * x.
  if (HasEnforcementLiteral(ct)) return;
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const AffineExpression square = mapping->Affine(ct.int_prod().target());
  const AffineExpression x = mapping->Affine(ct.int_prod().exprs(0));

  // Not needed if range is not bigger than 1.
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  const IntegerValue x_lb = integer_trail->LevelZeroLowerBound(x);
  const IntegerValue x_ub = integer_trail->LevelZeroUpperBound(x);
  if (x_lb + 1 >= x_ub) return;

  relaxation->cut_generators.push_back(
      CreateSquareCutGenerator(square, x, linearization_level, m));
}

void AddCumulativeCutGenerator(const AffineExpression& capacity,
                               SchedulingConstraintHelper* helper,
                               SchedulingDemandHelper* demands_helper,
                               const std::optional<AffineExpression>& makespan,
                               Model* m, LinearRelaxation* relaxation) {
  relaxation->cut_generators.push_back(CreateCumulativeTimeTableCutGenerator(
      helper, demands_helper, capacity, m));
  relaxation->cut_generators.push_back(
      CreateCumulativeCompletionTimeCutGenerator(helper, demands_helper,
                                                 capacity, m));
  relaxation->cut_generators.push_back(CreateCumulativePrecedenceCutGenerator(
      helper, demands_helper, capacity, m));

  // Checks if at least one rectangle has a variable size, is optional, or if
  // the demand or the capacity are variable.
  bool has_variable_part = false;
  IntegerTrail* integer_trail = m->GetOrCreate<IntegerTrail>();
  for (int i = 0; i < helper->NumTasks(); ++i) {
    if (!helper->SizeIsFixed(i)) {
      has_variable_part = true;
      break;
    }
    // Checks variable demand.
    if (!demands_helper->DemandIsFixed(i)) {
      has_variable_part = true;
      break;
    }
  }
  if (has_variable_part || !integer_trail->IsFixed(capacity)) {
    relaxation->cut_generators.push_back(CreateCumulativeEnergyCutGenerator(
        helper, demands_helper, capacity, makespan, m));
  }
}

void AddNoOverlapCutGenerator(SchedulingConstraintHelper* helper,
                              const std::optional<AffineExpression>& makespan,
                              Model* m, LinearRelaxation* relaxation) {
  relaxation->cut_generators.push_back(
      CreateNoOverlapPrecedenceCutGenerator(helper, m));
  relaxation->cut_generators.push_back(
      CreateNoOverlapCompletionTimeCutGenerator(helper, m));

  // Checks if at least one rectangle has a variable size or is optional.
  bool has_variable_or_optional_part = false;
  for (int i = 0; i < helper->NumTasks(); ++i) {
    if (helper->IsAbsent(i)) continue;
    if (!helper->SizeIsFixed(i) || !helper->IsPresent(i)) {
      has_variable_or_optional_part = true;
      break;
    }
  }
  if (has_variable_or_optional_part) {
    relaxation->cut_generators.push_back(
        CreateNoOverlapEnergyCutGenerator(helper, makespan, m));
  }
}

void AddNoOverlap2dCutGenerator(const ConstraintProto& ct, Model* m,
                                LinearRelaxation* relaxation) {
  // TODO(user): add support for enforcement literals?
  if (HasEnforcementLiteral(ct)) return;

  auto* mapping = m->GetOrCreate<CpModelMapping>();
  std::vector<IntervalVariable> x_intervals =
      mapping->Intervals(ct.no_overlap_2d().x_intervals());
  std::vector<IntervalVariable> y_intervals =
      mapping->Intervals(ct.no_overlap_2d().y_intervals());

  IntervalsRepository* intervals_repository =
      m->GetOrCreate<IntervalsRepository>();
  NoOverlap2DConstraintHelper* no_overlap_helper =
      intervals_repository->GetOrCreate2DHelper(/*enforcement_literals=*/{},
                                                x_intervals, y_intervals);

  relaxation->cut_generators.push_back(
      CreateNoOverlap2dCompletionTimeCutGenerator(no_overlap_helper, m));

  // Checks if at least one rectangle has a variable dimension or is optional.
  bool has_variable_part = false;
  for (int i = 0; i < x_intervals.size(); ++i) {
    // Ignore absent rectangles.
    if (intervals_repository->IsAbsent(x_intervals[i]) ||
        intervals_repository->IsAbsent(y_intervals[i])) {
      continue;
    }

    // Checks non-present intervals.
    if (!intervals_repository->IsPresent(x_intervals[i]) ||
        !intervals_repository->IsPresent(y_intervals[i])) {
      has_variable_part = true;
      break;
    }

    // Checks variable sized intervals.
    if (intervals_repository->MinSize(x_intervals[i]) !=
            intervals_repository->MaxSize(x_intervals[i]) ||
        intervals_repository->MinSize(y_intervals[i]) !=
            intervals_repository->MaxSize(y_intervals[i])) {
      has_variable_part = true;
      break;
    }
  }

  if (!has_variable_part) return;

  relaxation->cut_generators.push_back(
      CreateNoOverlap2dEnergyCutGenerator(no_overlap_helper, m));
}

void AddLinMaxCutGenerator(const ConstraintProto& ct, Model* m,
                           LinearRelaxation* relaxation) {
  if (!m->GetOrCreate<SatParameters>()->add_lin_max_cuts()) return;
  if (HasEnforcementLiteral(ct)) return;

  // TODO(user): Support linearization of general target expression.
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  if (ct.lin_max().target().vars_size() != 1) return;
  if (std::abs(ct.lin_max().target().coeffs(0)) != 1) return;

  // Skip if the target variable appears in one of the expressions, which
  // should only happen with presolve disabled.
  if (absl::c_any_of(ct.lin_max().exprs(),
                     [target_var = ct.lin_max().target().vars(0)](
                         const LinearExpressionProto& expr) {
                       for (const int var : expr.vars()) {
                         if (var == target_var) return true;
                       }
                       return false;
                     })) {
    return;
  }

  const IntegerVariable target =
      ct.lin_max().target().coeffs(0) == 1
          ? mapping->Integer(ct.lin_max().target().vars(0))
          : NegationOf(mapping->Integer(ct.lin_max().target().vars(0)));
  const IntegerValue target_offset(ct.lin_max().target().offset());
  std::vector<LinearExpression> exprs;
  exprs.reserve(ct.lin_max().exprs_size());
  for (int i = 0; i < ct.lin_max().exprs_size(); ++i) {
    // Note: Cut generator requires all expressions to contain only positive
    // vars.
    exprs.push_back(
        PositiveVarExpr(mapping->GetExprFromProto(ct.lin_max().exprs(i))));
    exprs.back().offset -= target_offset;
  }

  const std::vector<Literal> alternative_literals =
      CreateAlternativeLiteralsWithView(exprs.size(), m, relaxation);

  // TODO(user): Move this out of here.
  //
  // Add initial big-M linear relaxation.
  // z_vars[i] == 1 <=> target = exprs[i].
  AppendLinMaxRelaxationPart2(target, alternative_literals, exprs, m,
                              relaxation);

  std::vector<IntegerVariable> z_vars;
  auto* encoder = m->GetOrCreate<IntegerEncoder>();
  for (const Literal lit : alternative_literals) {
    z_vars.push_back(encoder->GetLiteralView(lit));
    CHECK_NE(z_vars.back(), kNoIntegerVariable);
  }
  relaxation->cut_generators.push_back(
      CreateLinMaxCutGenerator(target, exprs, z_vars, m));
}

// If we have an exactly one between literals l_i, and each l_i => var ==
// value_i, then we can add a strong linear relaxation: var = sum l_i * value_i.
//
// This code detects this and adds the corresponding linear equations.
//
// TODO(user): We can do something similar with just an at most one, however
// it is harder to detect that if all literals are false then none of the
// implied values can be taken.
namespace {
void AppendElementEncodingRelaxation(Model* m, LinearRelaxation* relaxation) {
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  auto* element_encodings = m->GetOrCreate<ElementEncodings>();

  int num_exactly_one_elements = 0;
  for (const IntegerVariable var :
       element_encodings->GetElementEncodedVariables()) {
    for (const auto& [index, literal_value_list] :
         element_encodings->Get(var)) {
      IntegerValue min_value = kMaxIntegerValue;
      for (const auto& literal_value : literal_value_list) {
        min_value = std::min(min_value, literal_value.value);
      }

      LinearConstraintBuilder builder(m, -min_value, -min_value);
      builder.AddTerm(var, IntegerValue(-1));
      for (const auto& [value, literal] : literal_value_list) {
        const IntegerValue delta_min = value - min_value;
        if (delta_min != 0) {
          // If the term has no view, we abort.
          if (!builder.AddLiteralTerm(literal, delta_min)) {
            return;
          }
        }
      }
      ++num_exactly_one_elements;
      LinearConstraint lc = builder.Build();
      if (!PossibleOverflow(*integer_trail, lc)) {
        relaxation->linear_constraints.push_back(std::move(lc));
        // Mark the linear1 constraint used as redundant for the linear
        // relaxation.
        for (const auto& [value, literal] : literal_value_list) {
          relaxation->already_relaxed_implied_values.insert(
              {literal, var, value});
        }
      }
    }
  }

  if (num_exactly_one_elements != 0) {
    auto* logger = m->GetOrCreate<SolverLogger>();
    SOLVER_LOG(logger,
               "[ElementLinearRelaxation]"
               " #from_exactly_one:",
               num_exactly_one_elements);
  }
}

// Marks arc-enforced 1-variable or 2-variable difference transition
// constraints on an unenforced `kRoutes` dimension as already linearized when
// none of the dimension's non-Boolean variables appear in the objective or in
// any other constraint.
//
// In that case, big-M linearizations of the arc-enforced transitions add large
// numbers of weak LP rows without tightening the LP relaxation, whereas
// `routing_cuts` already derives stronger cuts directly from the same
// conditional linear relations.
void MarkRedundantRoutesDimensionConstraintsAsLinearized(
    const CpModelProto& model_proto, const CpModelMapping& mapping,
    std::vector<bool>* already_linearized) {
  struct DimensionInfo {
    absl::flat_hash_set<int> arc_literals;
    absl::flat_hash_set<int> dim_vars;
    std::vector<int> candidate_constraints;
  };
  std::vector<DimensionInfo> dimensions;
  for (const ConstraintProto& ct : model_proto.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kRoutes ||
        HasEnforcementLiteral(ct) || ct.routes().dimensions().empty()) {
      continue;
    }
    absl::flat_hash_set<int> arc_literals;
    for (const int literal : ct.routes().literals()) {
      arc_literals.insert(literal);
    }
    for (const RoutesConstraintProto::NodeExpressions& node_exprs :
         ct.routes().dimensions()) {
      DimensionInfo info;
      info.arc_literals = arc_literals;
      bool all_affine = true;
      for (const LinearExpressionProto& expr : node_exprs.exprs()) {
        if (expr.vars_size() > 1) {
          all_affine = false;
          break;
        }
        if (expr.vars_size() == 1) {
          const int var = PositiveRef(expr.vars(0));
          if (!mapping.IsBoolean(var)) {
            info.dim_vars.insert(var);
          }
        }
      }
      if (all_affine && !info.dim_vars.empty()) {
        dimensions.push_back(std::move(info));
      }
    }
  }
  if (dimensions.empty()) return;

  const int num_vars = model_proto.variables_size();
  std::vector<bool> var_used_elsewhere(num_vars, false);
  for (const int var : model_proto.objective().vars()) {
    var_used_elsewhere[PositiveRef(var)] = true;
  }
  for (const int var : model_proto.floating_point_objective().vars()) {
    var_used_elsewhere[PositiveRef(var)] = true;
  }

  const int num_constraints = model_proto.constraints_size();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& constraint = model_proto.constraints(c);
    if (constraint.constraint_case() == ConstraintProto::kRoutes &&
        !HasEnforcementLiteral(constraint)) {
      for (const int literal : constraint.routes().literals()) {
        var_used_elsewhere[PositiveRef(literal)] = true;
      }
      continue;
    }
    bool matched_dimension = false;
    if (constraint.constraint_case() == ConstraintProto::kLinear &&
        constraint.enforcement_literal_size() == 1 &&
        (constraint.linear().vars_size() == 1 ||
         constraint.linear().vars_size() == 2)) {
      const LinearConstraintProto& linear = constraint.linear();
      auto effective_coeff = [&](int index) {
        return RefIsPositive(linear.vars(index)) ? linear.coeffs(index)
                                                 : -linear.coeffs(index);
      };
      const bool valid_transition_shape =
          (linear.vars_size() == 1 && linear.coeffs(0) != 0) ||
          (linear.vars_size() == 2 &&
           PositiveRef(linear.vars(0)) != PositiveRef(linear.vars(1)) &&
           linear.coeffs(0) != 0 && linear.coeffs(1) != 0 &&
           (effective_coeff(0) > 0) != (effective_coeff(1) > 0));
      if (valid_transition_shape) {
        const int enforcement_literal = constraint.enforcement_literal(0);
        for (DimensionInfo& dimension : dimensions) {
          if (!dimension.arc_literals.contains(enforcement_literal)) continue;
          bool all_in_dim = true;
          for (const int var : linear.vars()) {
            if (!dimension.dim_vars.contains(PositiveRef(var))) {
              all_in_dim = false;
              break;
            }
          }
          if (all_in_dim) {
            dimension.candidate_constraints.push_back(c);
            matched_dimension = true;
          }
        }
      }
    }
    if (!matched_dimension) {
      for (const int literal : constraint.enforcement_literal()) {
        var_used_elsewhere[PositiveRef(literal)] = true;
      }
      const IndexReferences refs = GetReferencesUsedByConstraint(constraint);
      for (const int var : refs.variables) {
        var_used_elsewhere[PositiveRef(var)] = true;
      }
      for (const int literal : refs.literals) {
        var_used_elsewhere[PositiveRef(literal)] = true;
      }
    }
  }

  int num_skipped = 0;
  for (const DimensionInfo& dimension : dimensions) {
    bool any_used_elsewhere = false;
    for (const int var : dimension.dim_vars) {
      if (var_used_elsewhere[var]) {
        any_used_elsewhere = true;
        break;
      }
    }
    if (any_used_elsewhere) continue;
    for (const int c : dimension.candidate_constraints) {
      if (!(*already_linearized)[c]) {
        (*already_linearized)[c] = true;
        ++num_skipped;
      }
    }
  }
  if (num_skipped > 0) {
    VLOG(2) << "Skipped " << num_skipped
            << " redundant routes dimension constraints in linear relaxation.";
  }
}
}  // namespace

// Appends the network flow relaxation of an unexpanded automaton constraint on
// its compiled layered DAG, which describes the convex hull of its accepted
// tuples when it is not enforced and its expressions use distinct variables.
// One new [0, 1] LP variable y_e is created per edge, only used by the LP: any
// feasible assignment has a valid 0/1 path flow, so this is sound. These
// variables are marked as continuous so that the search heuristics never
// branch on them, and they are not mapped to the proto, so solutions, hints
// and LNS ignore them. The rows are:
//  - flow conservation at each node except the root and the sink,
//  - root outflow = 1, or = the enforcement literal if there is exactly one
//    (we do nothing with more than one enforcement literal),
//  - expr_k = sum_{e leaving layer k} label_e * y_e when not enforced,
//  - sum_{e leaving layer k with label v} y_e = [expr_k == v] (or <= if
//    enforced) when the literal [expr_k == v] exists and has an integer view.
// Returns false if nothing was added.
bool AppendAutomatonFlowRelaxation(const CompiledAutomaton& automaton,
                                   const ConstraintProto& ct, Model* model,
                                   LinearRelaxation* relaxation) {
  if (ct.enforcement_literal_size() > 1) return false;
  if (automaton.is_empty || automaton.num_layers == 0) return false;
  const int n = automaton.num_layers;

  auto* mapping = model->GetOrCreate<CpModelMapping>();
  auto* encoder = model->GetOrCreate<IntegerEncoder>();
  const bool enforced = !ct.enforcement_literal().empty();
  std::optional<Literal> enforcement;
  if (enforced) {
    enforcement = mapping->Literal(ct.enforcement_literal(0));
    // We need an integer view of the enforcement literal.
    LinearConstraintBuilder lc(model);
    if (!lc.AddLiteralTerm(*enforcement, IntegerValue(1))) return false;
  }

  // The edge variables are marked as continuous so that the search never
  // branches on them: they have no meaning outside of the LP.
  // TODO(user): Propagate y_e <= [expr == label] in CP without creating a
  // literal view of y_e (which the search could branch on).
  // Edges whose label cannot be taken by their expression get no variable,
  // as if they were absent. This is needed for the convex hull property.
  auto* continuous = model->GetOrCreate<ContinuousVariables>();
  auto* integer_trail = model->GetOrCreate<IntegerTrail>();
  std::vector<AffineExpression> exprs;
  for (const LinearExpressionProto& expr : ct.automaton().exprs()) {
    exprs.push_back(mapping->Affine(expr));
  }
  // edge_vars[k][e] is the variable of edge e of layer k.
  std::vector<std::vector<IntegerVariable>> edge_vars(n);
  for (int k = 0; k < n; ++k) {
    const CompiledAutomaton::Layer& layer = automaton.layers[k];
    const AffineExpression& expr = exprs[k];
    std::vector<bool> possible_values(layer.values.size());
    for (int v = 0; v < layer.values.size(); ++v) {
      const IntegerValue label(layer.values[v]);
      if (expr.IsConstant()) {
        possible_values[v] = expr.constant == label;
        continue;
      }
      const IntegerValue shifted = label - expr.constant;
      possible_values[v] = shifted % expr.coeff == 0 &&
                           integer_trail->LevelZeroDomain(expr.var).Contains(
                               (shifted / expr.coeff).value());
    }
    edge_vars[k].assign(layer.edges.size(), kNoIntegerVariable);
    for (int e = 0; e < layer.edges.size(); ++e) {
      if (!possible_values[layer.edges[e].val_idx]) continue;
      edge_vars[k][e] = model->Add(NewIntegerVariable(0, 1));
      continuous->MarkContinuous(edge_vars[k][e]);
    }
  }

  // Flow conservation at the nodes of layers 0 to n - 1: in - out = -outflow
  // at the root, 0 elsewhere. The sink row is implied.
  for (int k = 0; k < n; ++k) {
    const CompiledAutomaton::Layer& layer = automaton.layers[k];
    for (int u = 0; u < layer.num_nodes; ++u) {
      LinearConstraintBuilder lc(model, IntegerValue(0), IntegerValue(0));
      if (k > 0) {
        const CompiledAutomaton::Layer& previous = automaton.layers[k - 1];
        for (const int32_t e : previous.in_edges[u]) {
          const IntegerVariable var = edge_vars[k - 1][e];
          if (var != kNoIntegerVariable) lc.AddTerm(var, IntegerValue(1));
        }
      }
      for (int32_t e = layer.out_starts[u]; e < layer.out_starts[u + 1]; ++e) {
        const IntegerVariable var = edge_vars[k][e];
        if (var != kNoIntegerVariable) lc.AddTerm(var, IntegerValue(-1));
      }
      if (k == 0) {
        if (enforced) {
          CHECK(lc.AddLiteralTerm(*enforcement, IntegerValue(1)));
        } else {
          lc.AddConstant(IntegerValue(1));
        }
      }
      relaxation->linear_constraints.push_back(lc.Build());
    }
  }

  for (int k = 0; k < n; ++k) {
    const CompiledAutomaton::Layer& layer = automaton.layers[k];
    const AffineExpression& expr = exprs[k];
    if (!enforced) {
      LinearConstraintBuilder lc(model, IntegerValue(0), IntegerValue(0));
      lc.AddTerm(expr, IntegerValue(1));
      for (int e = 0; e < layer.edges.size(); ++e) {
        if (edge_vars[k][e] == kNoIntegerVariable) continue;
        lc.AddTerm(edge_vars[k][e],
                   IntegerValue(-layer.values[layer.edges[e].val_idx]));
      }
      relaxation->linear_constraints.push_back(lc.Build());
    }
    if (expr.IsConstant()) continue;

    // Link the edges of each label with the encoding literal of this value,
    // if it exists. Note that a value of a variable can only be reached by
    // one label since the expression is affine.
    for (int v = 0; v < layer.values.size(); ++v) {
      const IntegerValue shifted =
          IntegerValue(layer.values[v]) - expr.constant;
      if (shifted % expr.coeff != 0) continue;
      const LiteralIndex lit_index =
          encoder->GetAssociatedEqualityLiteral(expr.var, shifted / expr.coeff);
      if (lit_index == kNoLiteralIndex) continue;
      LinearConstraintBuilder lc(model,
                                 enforced ? kMinIntegerValue : IntegerValue(0),
                                 IntegerValue(0));
      for (const int32_t e : layer.val_edges[v]) {
        const IntegerVariable var = edge_vars[k][e];
        if (var != kNoIntegerVariable) lc.AddTerm(var, IntegerValue(1));
      }
      if (!lc.AddLiteralTerm(Literal(lit_index), IntegerValue(-1))) continue;
      relaxation->linear_constraints.push_back(lc.Build());
    }
  }
  return true;
}

LinearRelaxation ComputeLinearRelaxation(const CpModelProto& model_proto,
                                         Model* m) {
  LinearRelaxation relaxation;
  const SatParameters& params = *m->GetOrCreate<SatParameters>();
  TimeLimit* time_limit = m->GetOrCreate<TimeLimit>();

  // Collect AtMostOne to compute better Big-M.
  ActivityBoundHelper activity_bound_helper;
  if (params.linearization_level() > 1) {
    activity_bound_helper.AddAllAtMostOnes(model_proto);
  }

  // The linear1 that are loaded as part of variable encoding do not need to
  // be linearized further.
  const int num_constraints = model_proto.constraints().size();
  std::vector<bool> already_linearized(num_constraints, false);

  // Linearize the encoding of variables that are fully encoded.
  int num_loose_equality_encoding_relaxations = 0;
  int num_tight_equality_encoding_relaxations = 0;
  int num_inequality_encoding_relaxations = 0;
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  for (int i = 0; i < model_proto.variables_size(); ++i) {
    if (mapping->IsBoolean(i)) continue;

    const IntegerVariable var = mapping->Integer(i);
    if (m->Get(IsFixed(var))) continue;

    // We first try to linearize the values encoding.
    AppendRelaxationForEqualityEncoding(
        var, *m, &relaxation, &num_tight_equality_encoding_relaxations,
        &num_loose_equality_encoding_relaxations);

    // Then we try to linearize the inequality encoding. Note that on some
    // problems like pizza27i.mps.gz, adding both equality and inequality
    // encoding is a must.
    //
    // Even if the variable is fully encoded, sometimes not all its associated
    // literals have a view (if they are not part of the original model for
    // instance).
    //
    // TODO(user): Should we add them to the LP anyway? this isn't clear as
    // we can sometimes create a lot of Booleans like this.
    const int old = relaxation.linear_constraints.size();
    AppendPartialGreaterThanEncodingRelaxation(var, *m, &relaxation);
    if (relaxation.linear_constraints.size() > old) {
      ++num_inequality_encoding_relaxations;
    }
  }

  if (VLOG_IS_ON(1)) {
    auto* stats = m->Mutable<SharedStatistics>();
    if (stats != nullptr) {
      if (num_loose_equality_encoding_relaxations > 0) {
        stats->AddStats({{"LpRelaxation/linear1_partial_eq_encoding",
                          num_loose_equality_encoding_relaxations}});
      }
      if (num_tight_equality_encoding_relaxations > 0) {
        stats->AddStats({{"LpRelaxation/linear1_full_eq_encoding",
                          num_tight_equality_encoding_relaxations}});
      }
      if (num_inequality_encoding_relaxations > 0) {
        stats->AddStats({{"LpRelaxation/linear1_gt_encoding",
                          num_inequality_encoding_relaxations}});
      }
    }
  }

  // TODO(user): This is similar to AppendRelaxationForEqualityEncoding() above.
  // Investigate if we can merge the code.
  if (params.linearization_level() >= 2) {
    AppendElementEncodingRelaxation(m, &relaxation);
  }

  // Finally we try to regroup many "complex linear1" into a single constraint.
  // This is done after the "encoding" above.
  if (params.linearization_level() > 1) {
    LinearizeComplexLinear1(m, model_proto, &already_linearized, &relaxation);
    MarkRedundantRoutesDimensionConstraintsAsLinearized(model_proto, *mapping,
                                                        &already_linearized);
  }

  if (time_limit->LimitReached()) return relaxation;

  TimeLimitCheckEveryNCalls time_limit_check(100, time_limit);
  // Linearize the constraints.
  {
    DeterministicTimer<{.scale = 3.5e-07, .offset = 6.0e-07}> dt(time_limit);
    for (int c = 0; c < num_constraints; ++c) {
      if (time_limit_check.LimitReached()) {
        dt.Advance(c + 1);
        return relaxation;
      }
      if (already_linearized[c]) continue;
      const ConstraintProto& ct = model_proto.constraints(c);
      TryToLinearizeConstraint(model_proto, ct, params.linearization_level(), m,
                               &relaxation, &activity_bound_helper);
    }
    dt.Advance(num_constraints);
  }

  // The automaton constraints that are not expanded are relaxed as network
  // flows on their compiled layered DAG at linearization level 2, but only when
  // there is an objective, since the flow mainly helps the objective bound.
  // Each relaxed constraint creates one LP variable per edge, even when its
  // compiled automaton is shared with other constraints, so the total number
  // of new LP variables is limited to the number of columns of the relaxation
  // built so far: the flows can at most double the LP size. Smaller automata
  // are relaxed first.
  if (params.linearization_level() > 1 && model_proto.has_objective() &&
      !time_limit->LimitReached()) {
    int64_t budget = 0;
    {
      absl::flat_hash_set<IntegerVariable> lp_columns;
      for (const LinearConstraint& lc : relaxation.linear_constraints) {
        for (const IntegerVariable var : lc.VarsAsSpan()) {
          lp_columns.insert(PositiveVariable(var));
        }
      }
      budget = lp_columns.size();
    }
    auto* memo = m->GetOrCreate<AutomatonMemo>();
    auto* cache = m->GetOrCreate<SharedAutomatonCache>();
    std::vector<std::pair<int64_t, int>> automaton_constraints;
    std::vector<std::shared_ptr<const CompiledAutomaton>> automata(
        num_constraints);
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = model_proto.constraints(c);
      if (!ct.has_automaton()) continue;
      automata[c] = memo->GetOrCompile(model_proto, ct.automaton(), cache);
      automaton_constraints.push_back({automata[c]->total_edges, c});
    }
    absl::c_sort(automaton_constraints);
    int num_relaxed = 0;
    int num_skipped = 0;
    int64_t num_edge_variables = 0;
    for (const auto [num_edges, c] : automaton_constraints) {
      if (num_edges > budget) {
        ++num_skipped;
        continue;
      }
      DeterministicTimer<{.scale = 1.0e-7}> timer(time_limit, num_edges);
      if (AppendAutomatonFlowRelaxation(
              *automata[c], model_proto.constraints(c), m, &relaxation)) {
        budget -= num_edges;
        num_edge_variables += num_edges;
        ++num_relaxed;
      }
    }
    if (num_relaxed + num_skipped > 0) {
      SOLVER_LOG(m->GetOrCreate<SolverLogger>(),
                 "[AutomatonFlowLinearRelaxation] #relaxed:", num_relaxed,
                 " #skipped_over_budget:", num_skipped,
                 " #edge_variables:", num_edge_variables);
      if (auto* stats = m->Mutable<SharedStatistics>(); stats != nullptr) {
        stats->AddStats(
            {{"LpRelaxation/automaton_flow", num_relaxed},
             {"LpRelaxation/automaton_flow_skipped", num_skipped},
             {"LpRelaxation/automaton_flow_edge_vars", num_edge_variables}});
      }
    }
  }

  if (params.infer_all_diffs() && !time_limit->LimitReached()) {
    AppendInferredAllDiffAndNoOverlapRelaxationAndCutGenerators(model_proto, m,
                                                                &relaxation);
  }

  if (params.linearization_level() > 0 && !time_limit->LimitReached()) {
    auto* cache = m->Mutable<InferredConstraintsCache>();
    if (cache != nullptr && !cache->cumulatives.empty()) {
      for (LinearConstraint& ct : cache->extra_linear_constraints) {
        relaxation.linear_constraints.push_back(std::move(ct));
      }
      cache->extra_linear_constraints.clear();
      auto* repository = m->GetOrCreate<IntervalsRepository>();
      for (const InferredConstraintsCache::CumulativeEntry& entry :
           cache->cumulatives) {
        const bool do_lp = entry.add_lp_relaxation;
        const bool do_cuts = entry.add_cuts &&
                             params.linearization_level() > 1 &&
                             params.cut_level() > 0;
        if (!do_lp && !do_cuts) continue;
        SchedulingConstraintHelper* helper = repository->GetOrCreateHelper(
            /*enforcement_literals=*/{}, entry.intervals);
        if (!helper->SynchronizeAndSetTimeDirection(true)) return relaxation;
        SchedulingDemandHelper* demands_helper =
            repository->GetOrCreateDemandHelper(helper, entry.demands);
        const std::optional<AffineExpression> makespan =
            DetectMakespanFromPrecedences(*helper, m);
        if (do_lp) {
          AddCumulativeRelaxation(entry.capacity, helper, demands_helper,
                                  makespan, m, &relaxation);
        }
        if (do_cuts) {
          AddCumulativeCutGenerator(entry.capacity, helper, demands_helper,
                                    makespan, m, &relaxation);
        }
      }
    }
  }

  // TODO(user): I am not sure this is still needed. Investigate and explain why
  // or remove.
  if (!m->GetOrCreate<SatSolver>()->FinishPropagation()) {
    return relaxation;
  }

  // We display the stats before linearizing the at most ones.
  auto* logger = m->GetOrCreate<SolverLogger>();
  if (num_tight_equality_encoding_relaxations != 0 ||
      num_loose_equality_encoding_relaxations != 0 ||
      num_inequality_encoding_relaxations != 0) {
    SOLVER_LOG(logger,
               "[EncodingLinearRelaxation]"
               " #tight_equality:",
               num_tight_equality_encoding_relaxations,
               " #loose_equality:", num_loose_equality_encoding_relaxations,
               " #inequality:", num_inequality_encoding_relaxations,
               " #skipped_linear1:", relaxation.counters.num_skipped_linear1);
  }
  if (!relaxation.linear_constraints.empty() ||
      !relaxation.at_most_ones.empty()) {
    SOLVER_LOG(logger,
               "[LinearRelaxationBeforeCliqueExpansion]"
               " #linear:",
               relaxation.linear_constraints.size(),
               " #at_most_ones:", relaxation.at_most_ones.size());
  }
  if (relaxation.counters.num_tighter_multi_enforced_linear1 > 0) {
    SOLVER_LOG(logger, "[LinearRelaxation] num_tighter_multi_enforced_linear1:",
               relaxation.counters.num_tighter_multi_enforced_linear1);
  }

  // Linearize the at most one constraints. Note that we transform them
  // into maximum "at most one" first and we remove redundant ones.
  if (!m->GetOrCreate<BinaryImplicationGraph>()->TransformIntoMaxCliques(
          &relaxation.at_most_ones,
          SafeDoubleToInt64(params.merge_at_most_one_work_limit()))) {
    m->GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
    return relaxation;
  }

  if (time_limit->LimitReached()) return relaxation;

  {
    int64_t num_inner_iters = 0;
    DeterministicTimer2<{.scale1 = 1.1e-07, .scale2 = 6.7e-08}> dt(time_limit);
    for (const std::vector<Literal>& at_most_one : relaxation.at_most_ones) {
      if (at_most_one.empty()) continue;

      LinearConstraintBuilder lc(m, kMinIntegerValue, IntegerValue(1));
      num_inner_iters += at_most_one.size();
      for (const Literal literal : at_most_one) {
        // Note that it is okay to simply ignore the literal if it has no
        // integer view.
        const bool unused [[maybe_unused]] =
            lc.AddLiteralTerm(literal, IntegerValue(1));
      }
      relaxation.linear_constraints.push_back(lc.Build());
    }
    dt.Advance(relaxation.at_most_ones.size(), num_inner_iters);
  }

  // We converted all at_most_one to LP constraints, so we need to clear them
  // so that we don't do extra work in the connected component computation.
  relaxation.at_most_ones.clear();

  // Propagate unary constraints.
  {
    SatSolver* sat_solver = m->GetOrCreate<SatSolver>();
    CHECK_EQ(sat_solver->CurrentDecisionLevel(), 0);
    IntegerTrail* integer_trail = m->GetOrCreate<IntegerTrail>();
    for (const LinearConstraint& lc : relaxation.linear_constraints) {
      if (lc.num_terms == 0) {
        if (lc.lb > 0 || lc.ub < 0) {
          sat_solver->NotifyThatModelIsUnsat();
          return relaxation;
        }
      } else if (lc.num_terms == 1) {
        const AffineExpression expr(lc.vars[0], lc.coeffs[0]);
        if (lc.lb > integer_trail->LevelZeroLowerBound(expr)) {
          if (!integer_trail->Enqueue(expr.GreaterOrEqual(lc.lb), {}, {})) {
            sat_solver->NotifyThatModelIsUnsat();
            return relaxation;
          }
        }
        if (lc.ub < integer_trail->LevelZeroUpperBound(expr)) {
          if (!integer_trail->Enqueue(expr.LowerOrEqual(lc.ub), {}, {})) {
            sat_solver->NotifyThatModelIsUnsat();
            return relaxation;
          }
        }
      }
    }
    if (!sat_solver->FinishPropagation()) return relaxation;
  }

  // Remove size one LP constraints from the main algorithms, they are not
  // useful.
  std::erase_if(relaxation.linear_constraints,
                [](const LinearConstraint& lc) { return lc.num_terms <= 1; });

  if (!relaxation.linear_constraints.empty() ||
      !relaxation.cut_generators.empty()) {
    SOLVER_LOG(logger,
               "[FinalLinearRelaxation]"
               " #linear:",
               relaxation.linear_constraints.size(),
               " #cut_generators:", relaxation.cut_generators.size());
  }

  return relaxation;
}

}  // namespace sat
}  // namespace operations_research
