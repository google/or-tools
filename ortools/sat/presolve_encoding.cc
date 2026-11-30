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

#include "ortools/sat/presolve_encoding.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "google/protobuf/repeated_field.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {
bool ConstraintIsEncodingBound(const ConstraintProto& ct) {
  if (ct.constraint_case() != ConstraintProto::kLinear) return false;
  if (ct.linear().vars_size() != 1) return false;
  if (ct.linear().coeffs(0) != 1) return false;
  if (ct.enforcement_literal_size() != 1) return false;
  if (PositiveRef(ct.enforcement_literal(0)) == ct.linear().vars(0)) {
    return false;
  }
  return true;
}
}  // namespace

std::vector<VariableEncodingLocalModel> CreateVariableEncodingLocalModels(
    PresolveContext* context) {
  // In this function we want to make sure we don't waste too much time on
  // problems that do not have many linear1. Thus, the first thing we do is to
  // filter out as soon and cheaply as possible the bare minimum of constraints
  // that could be relevant to the final output.

  // Constraints taking a list of literals that can, under some conditions,
  // accept the following substitution:
  //   constraint(a, b, ...) => constraint(a | b, ...)
  // one obvious case is bool_or. But if we can know that a and b cannot be
  // both true, we can also apply this to at_most_one and exactly_one.
  //
  // Note that in the implementation we might for simplicity refer to the
  // constraints we are interested in as "bool_or" but this is just to avoid
  // mentioning all the three types over and over.
  // TODO(user): this should also work for linear constraints with the two
  // booleans having the same coefficient?
  std::vector<int> constraint_encoding_or;  // bool_or, exactly_one, at_most_one

  // Do a pass to gather all linear1 constraints.
  absl::flat_hash_map<int, absl::InlinedVector<int, 1>> var_to_linear1;
  {
    DeterministicTimer<{.scale = 1.6e-08, .offset = 6.5e-08}> timer(
        context->time_limit(), context->NumConstraints());
    for (int i = 0; i < context->NumConstraints(); ++i) {
      const ConstraintProto& ct = context->Constraint(i);
      if (ct.constraint_case() == ConstraintProto::kBoolOr ||
          ct.constraint_case() == ConstraintProto::kAtMostOne ||
          ct.constraint_case() == ConstraintProto::kExactlyOne) {
        constraint_encoding_or.push_back(i);
        continue;
      }
      if (!ConstraintIsEncodingBound(ct)) {
        continue;
      }
      var_to_linear1[ct.linear().vars(0)].push_back(i);
    }

    // Filter out the variables that do not have an interesting encoding.
    absl::erase_if(var_to_linear1, [context](const auto& p) {
      if (p.second.size() > 1) return false;
      return context->VarToConstraints(p.first).size() > 2;
    });
  }

  if (var_to_linear1.empty()) return {};

  absl::flat_hash_map<int, absl::InlinedVector<int, 2>> bool_to_var_encodings;

  // Now we use the linear1 we found to see which bool_or/amo/exactly_one are
  // linking two encodings of the same variable. But first, since some models
  // have a lot of bool_or, we use a simple heuristic to filter out all that are
  // not related to the encodings. We use a bitset to keep track of all booleans
  // potentially encoding a domain for any variable and we filter out all
  // bool_or that are not linked to at least two of these booleans.
  Bitset64<int> booleans_potentially_encoding_domain(context->NumVariables());

  {
    DeterministicTimer<{.scale = 9.4e-08}> timer(context->time_limit());
    uint64_t work_done = 0;
    for (const auto& [var, linear1_cts] : var_to_linear1) {
      for (const int c : linear1_cts) {
        const ConstraintProto& ct = context->Constraint(c);
        const int bool_var = PositiveRef(ct.enforcement_literal(0));
        booleans_potentially_encoding_domain.Set(bool_var);
        bool_to_var_encodings[bool_var].push_back(var);
      }
      work_done += linear1_cts.size();
    }
    for (auto& [bool_var, var_encodings] : bool_to_var_encodings) {
      // Remove the potential duplicate for the negation.
      gtl::STLSortAndRemoveDuplicates(&var_encodings);
      work_done += var_encodings.size();
    }
    int new_encoding_or_count = 0;
    for (int i = 0; i < constraint_encoding_or.size(); ++i) {
      const int c = constraint_encoding_or[i];
      const ConstraintProto& ct = context->Constraint(c);
      const BoolArgumentProto& bool_ct =
          ct.constraint_case() == ConstraintProto::kAtMostOne
              ? ct.at_most_one()
              : (ct.constraint_case() == ConstraintProto::kExactlyOne
                     ? ct.exactly_one()
                     : ct.bool_or());
      int count = 0;
      for (const int ref : bool_ct.literals()) {
        if (booleans_potentially_encoding_domain[PositiveRef(ref)]) ++count;
      }
      if (count < 2) continue;
      constraint_encoding_or[new_encoding_or_count++] = c;
    }
    constraint_encoding_or.resize(new_encoding_or_count);
    timer.Advance(work_done + new_encoding_or_count);
  }

  // Track the number of times a given boolean appears in the local model for a
  // given variable.
  struct VariableAndBoolInfo {
    // Can only be 1 or 2 (for negation) if properly presolved.
    int linear1_count = 0;
    // Number of times the boolean will appear in
    // `constraints_linking_two_encoding_booleans`.
    int bool_or_count = 0;
  };
  absl::flat_hash_map<std::pair<int, int>, VariableAndBoolInfo> var_bool_counts;

  // Now that we have a potentially smaller set of bool_or, we actually check
  // which of them are linking two encodings of the same variable.
  absl::flat_hash_map<int, std::vector<int>> var_to_constraints_encoding_or;

  // Map from variable to the bools that appear in a given bool_or.
  absl::flat_hash_map<int, std::vector<int>> var_to_bools;

  {
    DeterministicTimer<{.scale = 1.3e-07}> timer(context->time_limit());
    uint64_t work_done = 0;
    for (const int c : constraint_encoding_or) {
      var_to_bools.clear();
      const ConstraintProto& ct = context->Constraint(c);
      const BoolArgumentProto& bool_ct =
          ct.constraint_case() == ConstraintProto::kAtMostOne
              ? ct.at_most_one()
              : (ct.constraint_case() == ConstraintProto::kExactlyOne
                     ? ct.exactly_one()
                     : ct.bool_or());
      work_done += bool_ct.literals().size();
      for (const int ref : bool_ct.literals()) {
        const int bool_var = PositiveRef(ref);
        if (!booleans_potentially_encoding_domain[bool_var]) continue;
        for (const int var : bool_to_var_encodings[bool_var]) {
          var_to_bools[var].push_back(bool_var);
        }
      }
      for (const auto& [var, bools] : var_to_bools) {
        if (bools.size() >= 2) {
          // We have two encodings of `var` in the same constraint `c`. Thus `c`
          // should be part of the local model for `var`.
          var_to_constraints_encoding_or[var].push_back(c);
          for (const int bool_var : bools) {
            var_bool_counts[{var, bool_var}].bool_or_count++;
          }
          work_done += bools.size();
        }
      }
    }
    timer.Advance(work_done);
  }

  std::vector<VariableEncodingLocalModel> local_models;
  // Now that we have all the information, we can create the local models.
  {
    DeterministicTimer<{.scale = 3.0e-07}> timer(context->time_limit());
    uint64_t work_done = 0;
    for (const auto& [var, linear1_cts] : var_to_linear1) {
      VariableEncodingLocalModel& encoding_model = local_models.emplace_back();
      encoding_model.var = var;
      encoding_model.linear1_constraints.assign(linear1_cts.begin(),
                                                linear1_cts.end());
      encoding_model.constraints_linking_two_encoding_booleans =
          var_to_constraints_encoding_or[var];
      absl::c_sort(encoding_model.constraints_linking_two_encoding_booleans);
      encoding_model.var_in_more_than_one_constraint_outside_the_local_model =
          (context->VarToConstraints(var).size() - linear1_cts.size() > 1);
      for (const int ct : linear1_cts) {
        const int bool_var =
            PositiveRef(context->Constraint(ct).enforcement_literal(0));
        encoding_model.bools_only_used_inside_the_local_model.insert(bool_var);
        var_bool_counts[{var, bool_var}].linear1_count++;
      }
      absl::erase_if(encoding_model.bools_only_used_inside_the_local_model,
                     [context, v = var, &var_bool_counts](int bool_var) {
                       const auto& counts = var_bool_counts[{v, bool_var}];
                       return context->VarToConstraints(bool_var).size() !=
                              counts.linear1_count + counts.bool_or_count;
                     });
      auto it = context->ObjectiveMap().find(var);
      if (it != context->ObjectiveMap().end()) {
        encoding_model.variable_coeff_in_objective = it->second;
      }
      work_done +=
          linear1_cts.size() +
          encoding_model.constraints_linking_two_encoding_booleans.size();
    }
    absl::c_sort(local_models, [](const VariableEncodingLocalModel& a,
                                  const VariableEncodingLocalModel& b) {
      return a.var < b.var;
    });
    timer.Advance(work_done);
  }
  return local_models;
}

ChangeStatus BasicPresolveAndGetFullyEncodedDomains(
    PresolveContext* context, VariableEncodingLocalModel& local_model,
    absl::flat_hash_map<int, Domain>* result) {
  bool changed = false;
  absl::flat_hash_map<int, int> ref_to_linear1;
  TimeLimit* time_limit = context->time_limit();

  // Fill ref_to_linear1 and do some basic presolving.
  Domain var_domain = context->DomainOf(local_model.var);
  {
    DeterministicTimer<{.scale = 3.5e-07}> timer(
        time_limit, local_model.linear1_constraints.size());
    for (const int ct : local_model.linear1_constraints) {
      const ConstraintProto& ct_proto = context->Constraint(ct);
      DCHECK(ConstraintIsEncodingBound(ct_proto));
      const int ref = ct_proto.enforcement_literal(0);
      const Domain domain = ReadDomainFromProto(ct_proto.linear());
      if (!domain.OverlapsWith(var_domain)) {
        changed = true;
        context->UpdateRuleStats(
            "variables: linear1 with domain not included in variable domain");
        if (context->SetLiteralToFalse(ref).unsat()) {
          return kUnsat;
        }
        context->ClearConstraint(ct);
        continue;
      }
      auto [it, inserted] = ref_to_linear1.insert({ref, ct});
      if (!inserted) {
        changed = true;
        const Domain old_ct_domain =
            ReadDomainFromProto(context->Constraint(it->second).linear());
        const Domain new_domain = domain.IntersectionWith(old_ct_domain);
        context->ClearConstraint(ct);
        if (new_domain.IsEmpty()) {
          context->UpdateRuleStats(
              "variables: linear1 with same variable and enforcement and "
              "non-overlapping domain, setting enforcement to false");
          if (context->SetLiteralToFalse(ref).unsat()) {
            return kUnsat;
          }
          context->ClearConstraint(it->second);
          ref_to_linear1.erase(ref);
        } else {
          context->SetLinearDomain(it->second, new_domain);
          context->UpdateRuleStats(
              "variables: merged two linear1 with same variable and "
              "enforcement");
        }
      }
    }
  }

  // Remove from the local model anything that was removed in the loop above.
  int new_linear1_size = 0;
  for (int i = 0; i < local_model.linear1_constraints.size(); ++i) {
    const int ct = local_model.linear1_constraints[i];
    const ConstraintProto& ct_proto = context->Constraint(ct);
    if (ct_proto.constraint_case() != ConstraintProto::kLinear) continue;
    if (context->IsFixed(ct_proto.enforcement_literal(0))) {
      continue;
    }
    DCHECK(ConstraintIsEncodingBound(ct_proto));
    local_model.linear1_constraints[new_linear1_size++] = ct;
  }
  if (new_linear1_size != local_model.linear1_constraints.size()) {
    local_model.linear1_constraints.resize(new_linear1_size);
    // Rerun the presolve loop to recompute ref_to_linear1.
    return kModified;
  }

  {
    DeterministicTimer<{.scale = 1.7e-06}> timer(time_limit);
    for (const auto& [ref, ct] : ref_to_linear1) {
      auto it = ref_to_linear1.find(NegatedRef(ref));
      if (it == ref_to_linear1.end()) continue;
      const ConstraintProto& positive_ct = context->Constraint(ct);
      const ConstraintProto& negative_ct = context->Constraint(it->second);
      const Domain positive_domain = ReadDomainFromProto(positive_ct.linear());
      const Domain negative_domain = ReadDomainFromProto(negative_ct.linear());
      // b => x in D1
      // ~b => x in D2
      //
      // So x in (D1 U D2).
      bool domain_modified = false;
      if (context
              ->IntersectDomainWith(local_model.var,
                                    positive_domain.UnionWith(negative_domain),
                                    &domain_modified)
              .unsat()) {
        return kUnsat;
      }
      if (domain_modified) {
        changed = true;
        var_domain = context->DomainOf(local_model.var);
        context->UpdateRuleStats(
            "variables: restricted domain to union of a linear1 and its "
            "negation");
      }
      if (!positive_domain.IntersectionWith(negative_domain).IsEmpty()) {
        // This is not a fully encoded domain. For example, it could be
        //    l => x in {-inf,inf}
        //   ~l => x in {-inf,inf}
        // which actually means that `l` doesn't really encode anything.
        continue;
      }
      result->insert({ref, positive_domain});
      result->insert({NegatedRef(ref), negative_domain});
    }
    timer.Advance(result->size());
  }

  // Now detect a different way of fully encoding a domain:
  //   l1 => x in D1
  //   l2 => x in D2
  //   l3 => x in D3
  //   ...
  //   l_n => x in D_n
  //   bool_or(l1, l2, l3, ..., l_n)
  //
  // where D1, D2, ..., D_n are non-overlapping. This works too for exactly_one.
  DeterministicTimer<{.scale = 2.5e-08, .offset = 3.2e-08}> timer(
      time_limit, local_model.constraints_linking_two_encoding_booleans.size());
  for (const int ct : local_model.constraints_linking_two_encoding_booleans) {
    const ConstraintProto& ct_proto = context->Constraint(ct);
    if (ct_proto.constraint_case() != ConstraintProto::kBoolOr &&
        ct_proto.constraint_case() != ConstraintProto::kExactlyOne) {
      continue;
    }
    if (!ct_proto.enforcement_literal().empty()) continue;
    const BoolArgumentProto& bool_or =
        ct_proto.constraint_case() == ConstraintProto::kExactlyOne
            ? ct_proto.exactly_one()
            : ct_proto.bool_or();
    if (bool_or.literals().size() < 2) continue;
    bool encoding_detected = true;
    Domain non_overlapping_domain;
    std::vector<std::pair<int, Domain>> ref_and_domains;
    for (const int ref : bool_or.literals()) {
      auto it = ref_to_linear1.find(ref);
      if (it == ref_to_linear1.end()) {
        encoding_detected = false;
        break;
      }
      const Domain domain =
          ReadDomainFromProto(context->Constraint(it->second).linear());
      ref_and_domains.push_back({ref, domain});
      if (!non_overlapping_domain.IntersectionWith(domain).IsEmpty()) {
        encoding_detected = false;
        break;
      }
      non_overlapping_domain = non_overlapping_domain.UnionWith(domain);
    }
    if (encoding_detected) {
      context->UpdateRuleStats("variables: detected fully encoded domain");
      bool domain_modified = false;
      if (context
              ->IntersectDomainWith(local_model.var, non_overlapping_domain,
                                    &domain_modified)
              .unsat()) {
        return kUnsat;
      }
      DeterministicTimer<{.scale = 9.5e-07}> timer(time_limit,
                                                   ref_and_domains.size());
      if (domain_modified) {
        var_domain = context->DomainOf(local_model.var);
        context->UpdateRuleStats(
            "variables: restricted domain to fully encoded domain");
      }
      changed = changed || domain_modified;
      for (const auto& [ref, domain] : ref_and_domains) {
        result->insert({ref, domain});
        result->insert({NegatedRef(ref),
                        var_domain.IntersectionWith(domain.Complement())});
      }
      // Promote a bool_or to an exactly_one.
      if (ct_proto.constraint_case() == ConstraintProto::kBoolOr) {
        context->UpdateRuleStats(
            "variables: promoted bool_or to exactly_one for fully encoded "
            "domain");
        context->SetTypeAndBoolArgument(ct, ConstraintProto::kExactlyOne,
                                        bool_or.literals());
        changed = true;
      }
      // Reinforce any negated encodings that might exist
      for (const auto& [ref, domain] : ref_and_domains) {
        auto it = ref_to_linear1.find(NegatedRef(ref));
        if (it == ref_to_linear1.end()) continue;
        // If we are here, we have:
        //   l0 => x in D0
        //   l1 => x in D1
        //   ...
        //   l_n => x in D_n
        //   bool_or(l0, ..., l_n)
        // and we checked that the {D0, ..., D_n} are disjoint and thus
        // l0 <=> x in D0, etc. Moreover we found another related linear1 in the
        // model:
        //   ~l0 => x in D'
        // which is potentially weaker than the `~l0 => x in D0.Complement()`
        // that we got from the bool_or. Thus we can apply a logic similar to
        // the one earlier in this function that detects two redundant
        // encodings:
        //   ~l0 => x in D'
        //   ~l0 => x in D0.Complement()
        //
        // This is also useful to make things more canonical downstream, since
        // the linear1 holding the ~l0 encoding and the implicit encoding for
        // ~l0 coming from the bool_or are equivalent.
        const Domain negated_ct_domain =
            ReadDomainFromProto(context->Constraint(it->second).linear());
        const Domain potential_new_domain =
            domain.Complement().IntersectionWith(negated_ct_domain);
        // Check if restricting the domain will actually remove any valid values
        if (potential_new_domain
                .IntersectionWith(negated_ct_domain.Complement())
                .OverlapsWith(var_domain)) {
          changed = true;
          context->SetLinearDomain(it->second, potential_new_domain);
          context->UpdateRuleStats(
              "variables: reinforced negated encodings for fully encoded "
              "domain");
        }
      }
    }
  }
  return ChangeStatus(changed);
}

namespace {
ChangeStatus DetectEncodedComplexDomain(
    PresolveContext* context, int ct_index,
    VariableEncodingLocalModel& local_model,
    absl::flat_hash_map<int, Domain>* fully_encoded_domains) {
  const ConstraintProto& ct = context->Constraint(ct_index);

  DCHECK(ct.constraint_case() == ConstraintProto::kAtMostOne ||
         ct.constraint_case() == ConstraintProto::kExactlyOne ||
         ct.constraint_case() == ConstraintProto::kBoolOr);

  // Handling exactly_one, at_most_one and bool_or is pretty similar. If we have
  // l1 <=> v \in D1
  // l2 <=> v \in D2
  //
  // We build
  //   l <=> v \in (D1 U D2).
  //
  // Moreover, if we have exactly_one(l1, l2, ...) or at_most_one(l1, l2, ...),
  // we know that v cannot be in the intersection of D1 and D2. Thus, we first
  // unconditionally remove (D1 ∩ D2) from the domain of v, making
  // (l1=true and l2=true) impossible and allowing us to write our clauses as
  // exactly_one(l1 or l2, ...) or at_most_one(l1 or l2, ...).
  //
  // Thus, other than the domain reduction that should not be done for the
  // bool_or, all we need is to create a variable
  // (l1 or l2) == l <=> (v \in (D1 U D2)).
  const google::protobuf::RepeatedField<int32_t>& literals =
      ct.constraint_case() == ConstraintProto::kAtMostOne
          ? ct.at_most_one().literals()
          : (ct.constraint_case() == ConstraintProto::kExactlyOne
                 ? ct.exactly_one().literals()
                 : ct.bool_or().literals());
  if (literals.size() <= 1) return kUnchanged;

  if (!ct.enforcement_literal().empty()) {
    // TODO(user): support this case if it any problem needs it.
    return kUnchanged;
  }

  // When we have
  //     lit => var in D1
  //    ~lit => var in D2
  // we can represent this on a line:
  //
  //             ----------------D1----------------
  //  ----------------D2---------------
  // |+++++++++++|*********************|++++++++++|
  //   lit=false    lit unconstrained     lit=true
  //
  // Handling the case where the variable is unconstrained by the lit is a
  // bit of a pain: we want to replace two literals in a exactly_one by a
  // single one, and if they are both unconstrained we might be forced to pick
  // one arbitrarily to set to true. In any case, this is not a proper
  // encoding of a complex domain, so we just ignore it.
  // TODO(user): This can be implemented if it turns out to be common.

  // The solver does not handle very well linear1 with complex domains. So, when
  // we look at two encodings to merge, we will only consider the pair if the
  // new domain that will replace both is not more complex than any of the
  // original domains.
  // TODO(user): if those linear1 are that bad, we should consider expanding
  // them in the end of the presolve instead of avoiding them.
  const Domain var_domain = context->DomainOf(local_model.var);

  // We use as a proxy for the complexity the number of literals that will be
  // needed to encode it. Note: this assumes `domain = domain ∩ var_domain` or
  // `domain = domain.SimplifyUsingImpliedDomain(var_domain)`.
  const auto encoding_complexity = [&var_domain](const Domain& domain) {
    return 2 * domain.NumIntervals() - (domain.Min() == var_domain.Min()) -
           (domain.Max() == var_domain.Max());
  };

  struct Candidate {
    int lit_var;
    Domain domain;
    int complexity;
  };
  std::vector<Candidate> candidates;
  absl::flat_hash_map<int64_t, int> start_to_candidate_index;
  TimeLimit* time_limit = context->time_limit();
  candidates.reserve(literals.size());
  for (int i = 0; i < literals.size(); ++i) {
    const int lit_var = literals.Get(i);
    if (!local_model.bools_only_used_inside_the_local_model.contains(
            PositiveRef(lit_var))) {
      continue;
    }
    auto it = fully_encoded_domains->find(lit_var);
    if (it == fully_encoded_domains->end()) {
      continue;
    }
    if (!var_domain.OverlapsWith(it->second)) {
      // We will handle this on the next pass.
      continue;
    }
    candidates.push_back(
        {lit_var, it->second, encoding_complexity(it->second)});
  }

  absl::c_stable_sort(candidates, [](const auto& a, const auto& b) {
    return a.domain.Max() < b.domain.Max();
  });

  if (candidates.size() < 2) return kUnchanged;

  for (int i = 0; i < candidates.size(); ++i) {
    start_to_candidate_index[candidates[i].domain.Min()] = i;
  }

  // This function checks whether we think applying the heuristic is a good
  // idea. It returns whether the complexity of the union and the complement of
  // the union is at most the complexity of the original domains.
  const auto merge_domains_and_compare_complexity =
      [&var_domain, &encoding_complexity](const Candidate& candidate1,
                                          const Candidate& candidate2,
                                          Domain* domain_union) {
        *domain_union = candidate1.domain.UnionWith(candidate2.domain)
                            .SimplifyUsingImpliedDomain(var_domain);
        const int initial_complexity =
            std::max(candidate1.complexity, candidate2.complexity);
        return encoding_complexity(*domain_union) <= initial_complexity;
      };

  std::vector<int> indexes_to_merge;
  Domain domain_new_var;

  // Some crazy models have many thousands of encodings for a single variable!
  // So we need to first try to find a suitable set of encodings to merge with a
  // quick heuristic.
  int cur_candidate = 0;
  while (cur_candidate < candidates.size()) {
    const auto& candidate1 = candidates[cur_candidate];
    // Look for a candidate that starts when this ends.
    if (candidate1.domain.Max() >= kMaxIntegerValue) break;
    auto it = start_to_candidate_index.find(candidate1.domain.Max() + 1);
    if (it == start_to_candidate_index.end()) {
      ++cur_candidate;
      continue;
    }
    const int j = it->second;
    DCHECK_NE(cur_candidate, j);
    const auto& candidate2 = candidates[j];
    if (merge_domains_and_compare_complexity(candidate1, candidate2,
                                             &domain_new_var)) {
      // We found a pair! Let's try greedily merging more intervals.
      indexes_to_merge = {cur_candidate, j};
      Candidate candidate_new_var;
      candidate_new_var.domain = domain_new_var;
      candidate_new_var.complexity =
          encoding_complexity(candidate_new_var.domain);
      if (candidate_new_var.domain.Max() >= kMaxIntegerValue) break;
      auto it =
          start_to_candidate_index.find(candidate_new_var.domain.Max() + 1);
      while (it != start_to_candidate_index.end()) {
        const auto& candidate = candidates[it->second];
        Domain domain_new_var_tmp;
        if (merge_domains_and_compare_complexity(candidate, candidate_new_var,
                                                 &domain_new_var_tmp)) {
          if (domain_new_var_tmp.Max() <= candidate_new_var.domain.Max()) {
            // Avoid infinite loop in corner cases by making sure the
            // resulting domain always increases its max.
            break;
          }
          indexes_to_merge.push_back(it->second);
          candidate_new_var.complexity =
              encoding_complexity(domain_new_var_tmp);
          candidate_new_var.domain = std::move(domain_new_var_tmp);
          domain_new_var = candidate_new_var.domain;
        } else {
          break;
        }
        it = start_to_candidate_index.find(candidate_new_var.domain.Max() + 1);
      }
      break;
    }
    ++cur_candidate;
  }

  // If the greedy approach failed, we will just try all pairs if there are not
  // too many.
  if (indexes_to_merge.empty() && candidates.size() < 100) {
    DeterministicTimer<{.scale = 6.8e-08, .offset = 1.8e-07}> timer(time_limit);
    uint64_t work_done = 0;
    for (int i = 0; i < candidates.size(); ++i) {
      if (!indexes_to_merge.empty()) break;
      for (int j = i + 1; j < candidates.size(); ++j) {
        ++work_done;
        const auto& candidate1 = candidates[i];
        const auto& candidate2 = candidates[j];
        if (merge_domains_and_compare_complexity(candidate1, candidate2,
                                                 &domain_new_var)) {
          indexes_to_merge = {i, j};
          break;
        }
      }
    }
    timer.Advance(work_done);
  }

  if (indexes_to_merge.empty()) {
    VLOG(2) << "Not found any merge for variable=" << local_model.var
            << " variable_domain=" << var_domain.ToString() << " encodings=["
            << absl::StrJoin(candidates, ",",
                             [](std::string* out, const Candidate& c) {
                               absl::StrAppend(out, c.domain.ToString());
                             })
            << "]";
    return kUnchanged;
  }

  VLOG(2) << "variable=" << local_model.var
          << " variable_domain=" << var_domain.ToString()
          << " merging_encodings=["
          << absl::StrJoin(indexes_to_merge, ",",
                           [&candidates](std::string* out, const int i) {
                             absl::StrAppend(out,
                                             candidates[i].domain.ToString());
                           })
          << "] into " << domain_new_var.ToString();

  // We found a set of literals that each fully encodes an interval and are all
  // only used in the encoding and in the bool_or/exactly_one/at_most_one. We
  // can thus replace the literals by their OR. Since this code is already
  // rather complex, we will just simplify a set of literals at a time, and
  // leave for the presolve fixpoint to handle disconnected regions.
  context->UpdateRuleStats(
      "variables: detected encoding of a complex domain with multiple "
      "linear1");

  if (ct.constraint_case() != ConstraintProto::kBoolOr) {
    // In virtue of the AMO, var must not be in the intersection of any two
    // domains where both literals are true.
    Domain intervals_union;
    Domain forbidden_domain;
    DeterministicTimer<{.scale = 7.9e-08, .offset = 4.7e-08}> timer(
        time_limit, indexes_to_merge.size());
    for (const int index : indexes_to_merge) {
      const auto& candidate = candidates[index];
      const Domain intersection_with_other_domain =
          candidate.domain.IntersectionWith(intervals_union);
      forbidden_domain =
          forbidden_domain.UnionWith(intersection_with_other_domain);
      intervals_union = intervals_union.UnionWith(candidate.domain);
    }
    if (context
            ->IntersectDomainWith(local_model.var,
                                  forbidden_domain.Complement())
            .unsat()) {
      return kUnsat;
    }
    DCHECK(intervals_union.SimplifyUsingImpliedDomain(var_domain) ==
           domain_new_var);
  }

  std::vector<int> literals_to_remove;
  absl::flat_hash_set<int> bools_to_remove_set;
  {
    DeterministicTimer<{.scale = 5.5e-08, .offset = 1.2e-06}> timer(
        time_limit, indexes_to_merge.size());
    for (const int index : indexes_to_merge) {
      const int lit = candidates[index].lit_var;
      literals_to_remove.push_back(lit);
      bools_to_remove_set.insert(PositiveRef(lit));
    }

    // Now we want to build a new_lit = (lit1 or lit2 or ...) to use in the
    // AMO/bool_or.
    const int new_var = context->NewBoolVarWithClause(literals_to_remove);

    const Domain domain_new_var_complement =
        domain_new_var.Complement().SimplifyUsingImpliedDomain(var_domain);
    if (domain_new_var.IsEmpty()) {
      CHECK_EQ(context->SetLiteralToFalse(new_var), kOk);
    } else if (domain_new_var_complement.IsEmpty()) {
      CHECK_EQ(context->SetLiteralToTrue(new_var), kOk);
    } else {
      local_model.linear1_constraints.push_back(
          context->AddConstraint([&](ConstraintProto* new_ct) {
            new_ct->add_enforcement_literal(new_var);
            new_ct->mutable_linear()->add_vars(local_model.var);
            new_ct->mutable_linear()->add_coeffs(1);
            FillDomainInProto(domain_new_var, new_ct->mutable_linear());
          }));
      local_model.bools_only_used_inside_the_local_model.insert(
          PositiveRef(new_var));
      local_model.linear1_constraints.push_back(
          context->AddConstraint([&](ConstraintProto* new_ct) {
            new_ct->add_enforcement_literal(NegatedRef(new_var));
            new_ct->mutable_linear()->add_vars(local_model.var);
            new_ct->mutable_linear()->add_coeffs(1);
            FillDomainInProto(domain_new_var_complement,
                              new_ct->mutable_linear());
          }));
      fully_encoded_domains->insert({new_var, domain_new_var});
      fully_encoded_domains->insert(
          {NegatedRef(new_var), domain_new_var_complement});
    }

    // Remove the merged literals from the AMO/bool_or and add `new_var`.
    context->ModifyConstraint(ct_index, [&](ConstraintProto* mutable_ct) {
      auto* mut_literals =
          mutable_ct->constraint_case() == ConstraintProto::kAtMostOne
              ? mutable_ct->mutable_at_most_one()->mutable_literals()
              : (mutable_ct->constraint_case() == ConstraintProto::kExactlyOne
                     ? mutable_ct->mutable_exactly_one()->mutable_literals()
                     : mutable_ct->mutable_bool_or()->mutable_literals());
      int new_size = 0;
      for (int i = 0; i < mut_literals->size(); ++i) {
        if (!bools_to_remove_set.contains(PositiveRef(mut_literals->Get(i)))) {
          mut_literals->Set(new_size++, mut_literals->Get(i));
        }
      }
      mut_literals->Truncate(new_size);
      mut_literals->Add(new_var);
    });
  }

  // Add the removed encodings to the mapping model. Note that we cannot just
  // simply copy the ones we removed, since we detect some full encodings that
  // were only full due to an exactly_one constraint.
  absl::flat_hash_set<int> already_added;
  {
    DeterministicTimer<{.scale = 3.9e-07}> timer(time_limit,
                                                 literals_to_remove.size());
    for (const int lit : literals_to_remove) {
      auto [unused_it, inserted] = already_added.insert(PositiveRef(lit));
      if (!inserted) continue;
      for (const int l : {lit, NegatedRef(lit)}) {
        ConstraintProto* ct = context->NewMappingConstraint(__FILE__, __LINE__);
        const auto it = fully_encoded_domains->find(l);
        CHECK(it != fully_encoded_domains->end());
        ct->add_enforcement_literal(l);
        ct->mutable_linear()->add_vars(local_model.var);
        ct->mutable_linear()->add_coeffs(1);
        FillDomainInProto(it->second, ct->mutable_linear());
      }
    }

    // Finally, move all the removable linear1 to the mapping model.
    for (const int lit : literals_to_remove) {
      fully_encoded_domains->erase(lit);
      fully_encoded_domains->erase(NegatedRef(lit));
      context->MarkVariableAsRemoved(PositiveRef(lit));
      local_model.bools_only_used_inside_the_local_model.erase(
          PositiveRef(lit));
    }
  }

  int new_linear1_size = 0;
  DeterministicTimer<{.scale = 3.6e-08}> timer(
      time_limit, local_model.linear1_constraints.size());
  for (int i = 0; i < local_model.linear1_constraints.size(); ++i) {
    const int ct = local_model.linear1_constraints[i];
    const ConstraintProto& ct_proto = context->Constraint(ct);
    if (bools_to_remove_set.contains(
            PositiveRef(ct_proto.enforcement_literal(0)))) {
      context->ClearConstraint(ct);
      continue;
    }
    local_model.linear1_constraints[new_linear1_size++] = ct;
  }
  local_model.linear1_constraints.resize(new_linear1_size);

  return kModified;
}
}  // namespace

FeasibilityStatus DetectAllEncodedComplexDomain(
    PresolveContext* context, VariableEncodingLocalModel& local_model) {
  absl::flat_hash_map<int, Domain> fully_encoded_domains;
  if (BasicPresolveAndGetFullyEncodedDomains(context, local_model,
                                             &fully_encoded_domains)
          .unsat()) {
    return kUnsat;
  }
  if (local_model.constraints_linking_two_encoding_booleans.size() != 1) {
    return kOk;
  }
  const int ct = local_model.constraints_linking_two_encoding_booleans[0];
  while (true) {
    const ChangeStatus status = DetectEncodedComplexDomain(
        context, ct, local_model, &fully_encoded_domains);
    if (status.unsat()) return kUnsat;
    if (!status.modified()) break;
  }
  return kOk;
}

FeasibilityStatus MaybeTransferLinear1ToAnotherVariable(
    VariableEncodingLocalModel& local_model, PresolveContext* context) {
  if (local_model.var == -1) return kOk;
  if (!context->VariableIsUnfixedRepresentative(local_model.var)) return kOk;
  if (local_model.variable_coeff_in_objective != 0) return kOk;
  if (local_model.single_constraint_using_the_var_outside_the_local_model ==
      -1) {
    return kOk;
  }
  const int other_c =
      local_model.single_constraint_using_the_var_outside_the_local_model;
  if (context->CanonicalizeConstraint(other_c).unsat()) return kUnsat;
  if (!context->VariableIsUnfixedRepresentative(local_model.var)) return kOk;

  const std::vector<int>& to_rewrite = local_model.linear1_constraints;

  // In general a constraint with more than two variables can't be removed.
  // Similarly for linear2 with non-fixed rhs as we would need to check the form
  // of all implied domains.
  const auto& other_ct = context->Constraint(other_c);
  if (context->ConstraintToVars(other_c).size() != 2 ||
      !other_ct.enforcement_literal().empty() ||
      other_ct.constraint_case() == ConstraintProto::kLinear) {
    return kOk;
  }

  // This will be the rewriting function. It takes the implied domain of var
  // from linear1, and returns a pair {new_var, new_var_implied_domain}.
  std::function<std::pair<int, Domain>(const Domain& implied)> transfer_f =
      nullptr;

  const int var = local_model.var;
  // We only support a few cases.
  //
  // TODO(user): implement more! Note that the linear2 case was tempting, but if
  // we don't have an equality, we can't transfer, and if we do, we actually
  // have affine equivalence already.
  std::string_view rule_stats;
  if (other_ct.constraint_case() == ConstraintProto::kLinMax &&
      other_ct.lin_max().target().vars().size() == 1 &&
      other_ct.lin_max().target().vars(0) == var &&
      std::abs(other_ct.lin_max().target().coeffs(0)) == 1 &&
      IsAffineIntAbs(other_ct)) {
    rule_stats = "linear1: transferred from abs(X) to X";
    const LinearExpressionProto& target = other_ct.lin_max().target();
    const LinearExpressionProto& expr = other_ct.lin_max().exprs(0);
    transfer_f = [target = target, expr = expr](const Domain& implied) {
      Domain target_domain =
          implied.ContinuousMultiplicationBy(target.coeffs(0))
              .AdditionWith(Domain(target.offset()));
      target_domain = target_domain.IntersectionWith(Domain(0, kint64max));

      // We have target = abs(expr).
      const Domain expr_domain =
          target_domain.UnionWith(target_domain.Negation());
      const Domain new_domain = expr_domain.AdditionWith(Domain(-expr.offset()))
                                    .InverseMultiplicationBy(expr.coeffs(0));
      return std::make_pair(expr.vars(0), new_domain);
    };
  }

  if (transfer_f == nullptr) {
    context->UpdateRuleStats(
        "TODO linear1: appear in only one extra 2-var constraint");
    return kOk;
  }

  // Canonicalize and validate all `to_rewrite` constraints before mutating any
  // constraint or transferring `var`'s domain.
  for (const int c : to_rewrite) {
    if (context->CanonicalizeConstraint(c).unsat()) return kUnsat;
  }
  if (!context->VariableIsUnfixedRepresentative(var) ||
      !context->VariableIsUnfixedRepresentative(
          other_ct.lin_max().exprs(0).vars(0))) {
    return kOk;
  }
  const auto mentions_var = [var](int ref) { return PositiveRef(ref) == var; };
  for (const int c : to_rewrite) {
    const ConstraintProto& ct = context->Constraint(c);
    if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) continue;
    if (absl::c_any_of(ct.enforcement_literal(), mentions_var)) {
      LOG(INFO) << "Aborted in MaybeTransferLinear1ToAnotherVariable()";
      return kOk;
    }
    if (ct.constraint_case() == ConstraintProto::kBoolOr &&
        absl::c_none_of(ct.bool_or().literals(), mentions_var)) {
      continue;
    }
    if (ct.constraint_case() != ConstraintProto::kLinear ||
        ct.linear().vars_size() != 1 || ct.linear().vars(0) != var ||
        ct.linear().coeffs(0) != 1) {
      // This shouldn't happen.
      LOG(INFO) << "Aborted in MaybeTransferLinear1ToAnotherVariable()";
      return kOk;
    }
  }

  context->UpdateRuleStats(rule_stats);

  // Propagate `var`'s own domain onto `new_var` first (including any unenforced
  // `linear1` absorbed into `DomainOf(var)` during canonicalization above), so
  // removing `other_c` and `var` preserves `DomainOf(var)` during postsolve.
  const Domain var_domain = context->DomainOf(var);
  {
    const auto [new_var, new_domain] = transfer_f(var_domain);
    if (context->IntersectDomainWith(new_var, new_domain).unsat()) {
      return kUnsat;
    }
  }

  // Applies transfer_f to all remaining linear1 constraints.
  for (const int c : to_rewrite) {
    const ConstraintProto& ct = context->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;

    const Domain implied =
        var_domain.IntersectionWith(ReadDomainFromProto(ct.linear()));
    auto [new_var, new_domain] = transfer_f(implied);
    const Domain current = context->DomainOf(new_var);
    new_domain = new_domain.IntersectionWith(current);
    if (new_domain.IsEmpty()) {
      if (context->MarkConstraintAsFalse(c, "linear1: unsat transfer")
              .unsat()) {
        return kUnsat;
      }
    } else if (new_domain == current) {
      // Note that we don't need to remove this constraint from
      // local_model.linear1_constraints since we will set
      // local_model.var = -1 below.
      context->ClearConstraint(c);
    } else {
      context->ModifyConstraint(c, [&](ConstraintProto* mutable_ct) {
        LinearConstraintProto* lin = mutable_ct->mutable_linear();
        lin->set_vars(0, new_var);
        FillDomainInProto(new_domain, lin);
      });
    }
  }

  // Copy other_ct to the mapping model and delete var!
  context->NewMappingConstraint(other_ct, __FILE__, __LINE__);
  context->ClearConstraint(other_c);
  context->MarkVariableAsRemoved(var);
  local_model.var = -1;
  return kOk;
}
}  // namespace sat
}  // namespace operations_research
