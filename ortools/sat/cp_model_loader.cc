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

#include "ortools/sat/cp_model_loader.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numeric>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/log/vlog_is_on.h"
#include "absl/numeric/bits.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/algorithms/sparse_permutation.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/sat/all_different.h"
#include "ortools/sat/automaton.h"
#include "ortools/sat/circuit.h"
#include "ortools/sat/clause.h"
#include "ortools/sat/cp_constraints.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/cumulative.h"
#include "ortools/sat/diffn.h"
#include "ortools/sat/disjunctive.h"
#include "ortools/sat/implied_bounds.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/integer_expr.h"
#include "ortools/sat/intervals.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/lrat_proof_handler.h"
#include "ortools/sat/model.h"
#include "ortools/sat/pb_constraint.h"
#include "ortools/sat/precedences.h"
#include "ortools/sat/sat_clause.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_solver.h"
#include "ortools/sat/sat_trail.h"
#include "ortools/sat/symmetry.h"
#include "ortools/sat/timetable.h"
#include "ortools/sat/util.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

// We check if the constraint is a sum(ax * xi) == value.
bool ConstraintIsEq(const LinearConstraintProto& proto) {
  return proto.domain_size() == 2 && proto.domain(0) == proto.domain(1);
}

// We check if the constraint is a sum(ax * xi) != value.
bool ConstraintIsNEq(const LinearConstraintProto& proto,
                     CpModelMapping* mapping, IntegerTrail* integer_trail,
                     int64_t* single_value) {
  const auto [sum_min, sum_max] =
      mapping->ComputeMinMaxActivity(proto, integer_trail);

  const Domain complement =
      Domain(sum_min, sum_max)
          .IntersectionWith(ReadDomainFromProto(proto).Complement());
  if (complement.IsEmpty()) return false;
  const int64_t value = complement.Min();

  if (complement.Size() == 1) {
    if (single_value != nullptr) {
      *single_value = value;
    }
    return true;
  }
  return false;
}

}  // namespace

void LoadVariables(const CpModelProto& model_proto,
                   bool view_all_booleans_as_integers, Model* m) {
  DeterministicTimer2<{.scale1 = 2.1e-08, .scale2 = 9.7e-08, .offset = 7.4e-08}>
      dt(m->GetOrCreate<TimeLimit>());
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const int num_proto_variables = model_proto.variables_size();

  // We assume this is alive during the whole solve.
  mapping->model_proto_ = &model_proto;

  // All [0, 1] variables always have a corresponding Boolean, even if it is
  // fixed to 0 (domain == [0,0]) or fixed to 1 (domain == [1,1]).
  {
    auto* sat_solver = m->GetOrCreate<SatSolver>();
    CHECK_EQ(sat_solver->NumVariables(), 0);

    BooleanVariable new_var(0);
    std::vector<BooleanVariable> false_variables;
    std::vector<BooleanVariable> true_variables;

    mapping->booleans_.resize(num_proto_variables, kNoBooleanVariable);
    mapping->reverse_boolean_map_.resize(num_proto_variables, -1);
    dt.Advance(num_proto_variables, 0);
    for (int i = 0; i < num_proto_variables; ++i) {
      const auto& domain = model_proto.variables(i).domain();
      if (domain.size() != 2) continue;
      if (domain[0] >= 0 && domain[1] <= 1) {
        mapping->booleans_[i] = new_var;
        mapping->reverse_boolean_map_[new_var] = i;
        if (domain[1] == 0) {
          false_variables.push_back(new_var);
        } else if (domain[0] == 1) {
          true_variables.push_back(new_var);
        }
        ++new_var;
      } else {
        ++mapping->num_non_boolean_integers_;
      }
    }

    BooleanVariable new_fixed_true_var = kNoBooleanVariable;
    if (false_variables.empty() && true_variables.empty()) {
      new_fixed_true_var = new_var++;
    }

    sat_solver->SetNumVariables(new_var.value());
    dt.Advance(true_variables.size() + false_variables.size(), 0);
    for (const BooleanVariable var : true_variables) {
      AddClauseConstraint({sat::Literal(var, true)}, m);
    }
    for (const BooleanVariable var : false_variables) {
      AddClauseConstraint({sat::Literal(var, false)}, m);
    }

    auto* trivial_literals = m->GetOrCreate<TrivialLiterals>();
    if (!true_variables.empty()) {
      trivial_literals->InitializeTrueLiteral(
          sat::Literal(true_variables[0], true));
    } else if (!false_variables.empty()) {
      trivial_literals->InitializeTrueLiteral(
          sat::Literal(false_variables[0], false));
    } else {
      CHECK_NE(new_fixed_true_var, kNoBooleanVariable);
      auto* lrat_proof_handler = m->Mutable<LratProofHandler>();
      auto* trail = m->GetOrCreate<Trail>();

      const Literal literal_true = Literal(new_fixed_true_var, true);
      trivial_literals->InitializeTrueLiteral(literal_true);
      if (lrat_proof_handler != nullptr) {
        // We cannot prove `literal_true` by unit propagation, but we can with a
        // RAT inference (trivial here since there are no clauses containing the
        // negation of the pivot `literal_true`).
        lrat_proof_handler->AddInferredClause(ClausePtr(literal_true), {});
      }
      trail->EnqueueWithUnitReason(literal_true);
    }
  }

  // Compute the list of positive variable reference for which we need to
  // create an IntegerVariable.
  std::vector<int> var_to_instantiate_as_integer;
  if (view_all_booleans_as_integers) {
    var_to_instantiate_as_integer.resize(num_proto_variables);
    dt.Advance(num_proto_variables, 0);
    for (int i = 0; i < num_proto_variables; ++i) {
      var_to_instantiate_as_integer[i] = i;
    }
  } else {
    // Compute the integer variable references used by the model.
    absl::flat_hash_set<int> used_variables;

    const bool some_linearization =
        m->GetOrCreate<SatParameters>()->linearization_level() > 0;

    IndexReferences refs;
    dt.Advance(model_proto.constraints_size(), 0);
    for (int c = 0; c < model_proto.constraints_size(); ++c) {
      const ConstraintProto& ct = model_proto.constraints(c);
      GetReferencesUsedByConstraint(ct, &refs.variables, &refs.literals);
      dt.Advance(refs.variables.size(), 0);
      for (const int ref : refs.variables) {
        used_variables.insert(PositiveRef(ref));
      }

      // We always add a linear relaxation for circuit/routes except for
      // linearization level zero.
      if (some_linearization) {
        if (ct.constraint_case() == ConstraintProto::kCircuit) {
          dt.Advance(ct.circuit().literals_size(), 0);
          for (const int ref : ct.circuit().literals()) {
            used_variables.insert(PositiveRef(ref));
          }
        } else if (ct.constraint_case() == ConstraintProto::kRoutes) {
          dt.Advance(ct.routes().literals_size(), 0);
          for (const int ref : ct.routes().literals()) {
            used_variables.insert(PositiveRef(ref));
          }
        }
      }
    }

    // Add the objective variables that need to be referenceable as integer
    // even if they are only used as Booleans.
    if (model_proto.has_objective()) {
      dt.Advance(model_proto.objective().vars_size(), 0);
      for (const int obj_var : model_proto.objective().vars()) {
        used_variables.insert(PositiveRef(obj_var));
      }
    }

    // Make sure any unused variable, that is not already a Boolean is
    // considered "used".
    dt.Advance(num_proto_variables, 0);
    for (int i = 0; i < num_proto_variables; ++i) {
      if (mapping->booleans_[i] == kNoBooleanVariable) {
        used_variables.insert(i);
      }
    }

    // We want the variable in the problem order.
    dt.Advance(used_variables.size(), 0);
    var_to_instantiate_as_integer.assign(used_variables.begin(),
                                         used_variables.end());
    {
      const uint64_t n = var_to_instantiate_as_integer.size();
      dt.Advance(0, n * absl::bit_width(n));
      gtl::STLSortAndRemoveDuplicates(&var_to_instantiate_as_integer);
    }
  }
  mapping->integers_.resize(num_proto_variables, kNoIntegerVariable);

  // It is important for memory usage to reserve tight vectors as we have many
  // indexed by IntegerVariable. Unfortunately, we create intermediate
  // IntegerVariable while loading large linear constraint, or when we have
  // disjoint LP components. So this is a best effort at a tight upper bound.
  int reservation_size = var_to_instantiate_as_integer.size();
  dt.Advance(model_proto.constraints_size(), 0);
  for (const ConstraintProto& ct : model_proto.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const int ct_size = ct.linear().vars().size();
    if (ct_size > 100) {
      reservation_size += static_cast<int>(std::round(std::sqrt(ct_size)));
    }
  }
  if (model_proto.has_objective()) {
    reservation_size += 1;  // Objective var.
    const int ct_size = model_proto.objective().vars().size() + 1;
    if (ct_size > 100) {
      reservation_size += static_cast<int>(std::round(std::sqrt(ct_size)));
    }
  }

  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  integer_trail->ReserveSpaceForNumVariables(reservation_size);
  m->GetOrCreate<GenericLiteralWatcher>()->ReserveSpaceForNumVariables(
      reservation_size);
  mapping->reverse_integer_map_.resize(var_to_instantiate_as_integer.size(),
                                       -1);
  dt.Advance(var_to_instantiate_as_integer.size(), 0);
  for (const int i : var_to_instantiate_as_integer) {
    const auto& var_proto = model_proto.variables(i);
    mapping->integers_[i] =
        integer_trail->AddIntegerVariable(ReadDomainFromProto(var_proto));
    DCHECK(VariableIsPositive(mapping->integers_[i]));
    const PositiveOnlyIndex index = GetPositiveOnlyIndex(mapping->integers_[i]);
    DCHECK_LT(index, mapping->reverse_integer_map_.size());
    mapping->reverse_integer_map_[index] = i;
  }

  auto* encoder = m->GetOrCreate<IntegerEncoder>();
  auto* intervals_repository = m->GetOrCreate<IntervalsRepository>();

  // Link any variable that has both views.
  dt.Advance(num_proto_variables, 0);
  for (int i = 0; i < num_proto_variables; ++i) {
    if (mapping->integers_[i] == kNoIntegerVariable) continue;
    if (mapping->booleans_[i] == kNoBooleanVariable) continue;

    // Associate with corresponding integer variable.
    encoder->AssociateToIntegerEqualValue(
        sat::Literal(mapping->booleans_[i], true), mapping->integers_[i],
        IntegerValue(1));
  }

  // Create the interval variables.
  mapping->intervals_.resize(model_proto.constraints_size(),
                             kNoIntervalVariable);
  dt.Advance(model_proto.constraints_size(), 0);
  for (int c = 0; c < model_proto.constraints_size(); ++c) {
    const ConstraintProto& ct = model_proto.constraints(c);
    if (ct.constraint_case() != ConstraintProto::ConstraintCase::kInterval) {
      continue;
    }
    if (HasEnforcementLiteral(ct)) {
      const sat::Literal enforcement_literal =
          mapping->Literal(ct.enforcement_literal(0));
      // TODO(user): Fix the constant variable situation. An optional interval
      // with constant start/end or size cannot share the same constant
      // variable if it is used in a non-optional situation.
      mapping->intervals_[c] = intervals_repository->CreateInterval(
          mapping->Affine(ct.interval().start()),
          mapping->Affine(ct.interval().end()),
          mapping->Affine(ct.interval().size()), enforcement_literal.Index(),
          /*add_linear_relation=*/false);
    } else {
      mapping->intervals_[c] = intervals_repository->CreateInterval(
          mapping->Affine(ct.interval().start()),
          mapping->Affine(ct.interval().end()),
          mapping->Affine(ct.interval().size()), kNoLiteralIndex,
          /*add_linear_relation=*/false);
    }
    mapping->already_loaded_ct_.insert(&ct);
  }
}

void LoadBooleanSymmetries(const CpModelProto& model_proto, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const SymmetryProto& symmetry = model_proto.symmetry();
  if (symmetry.permutations().empty()) return;

  // We currently can only use symmetries that touch a subset of variables.
  const int num_vars = model_proto.variables().size();
  std::vector<bool> can_be_used_in_symmetry(num_vars, true);

  // First, we currently only support loading symmetry between Booleans.
  for (int v = 0; v < num_vars; ++v) {
    if (!mapping->IsBoolean(v)) can_be_used_in_symmetry[v] = false;
  }

  auto* sat_solver = m->GetOrCreate<SatSolver>();
  auto* symmetry_handler = m->GetOrCreate<SymmetryPropagator>();
  sat_solver->AddPropagator(symmetry_handler);
  const int num_literals = 2 * sat_solver->NumVariables();
  symmetry_handler->SetNumLiterals(num_literals);

  for (const SparsePermutationProto& perm : symmetry.permutations()) {
    bool can_be_used = true;
    for (const int var : perm.support()) {
      if (!can_be_used_in_symmetry[var]) {
        can_be_used = false;
        break;
      }
    }
    if (!can_be_used) continue;

    // Convert the variable symmetry to a "literal" one.
    auto literal_permutation =
        std::make_unique<SparsePermutation>(num_literals);
    int support_index = 0;
    const int num_cycle = perm.cycle_sizes().size();
    for (int i = 0; i < num_cycle; ++i) {
      const int size = perm.cycle_sizes(i);
      const int saved_support_index = support_index;
      for (int j = 0; j < size; ++j) {
        const int var = perm.support(support_index++);
        literal_permutation->AddToCurrentCycle(
            mapping->Literal(var).Index().value());
      }
      literal_permutation->CloseCurrentCycle();

      // Note that we also need to add the corresponding cycle for the negated
      // literals.
      support_index = saved_support_index;
      for (int j = 0; j < size; ++j) {
        const int var = perm.support(support_index++);
        literal_permutation->AddToCurrentCycle(
            mapping->Literal(var).NegatedIndex().value());
      }
      literal_permutation->CloseCurrentCycle();
    }
    symmetry_handler->AddSymmetry(std::move(literal_permutation));
  }

  SOLVER_LOG(m->GetOrCreate<SolverLogger>(), "Added ",
             symmetry_handler->num_permutations(),
             " symmetries to the SAT solver.");
}

// The logic assumes that the linear constraints have been presolved, so that
// equality with a domain bound have been converted to <= or >= and so that we
// never have any trivial inequalities.
//
// TODO(user): Regroup/presolve two encoding like b => x > 2 and the same
// Boolean b => x > 5. These shouldn't happen if we merge linear constraints.
void ExtractEncoding(const CpModelProto& model_proto, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* encoder = m->GetOrCreate<IntegerEncoder>();
  auto* logger = m->GetOrCreate<SolverLogger>();
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  auto* sat_solver = m->GetOrCreate<SatSolver>();
  auto* time_limit = m->GetOrCreate<TimeLimit>();
  DeterministicTimer<{.scale = 2.3e-07, .offset = 1.2e-07}> dt(time_limit);

  // TODO(user): Debug what makes it unsat at this point.
  if (sat_solver->ModelIsUnsat()) return;

  // Detection of literals equivalent to (i_var == value). We collect all the
  // half-reified constraints lit => equality or lit => inequality for a given
  // variable, and we will later sort them to detect equivalence.
  struct EqualityDetectionHelper {
    const ConstraintProto* ct;
    sat::Literal literal;
    int64_t value;
    bool is_equality;  // false if != instead.

    bool operator<(const EqualityDetectionHelper& o) const {
      if (literal.Variable() == o.literal.Variable()) {
        if (value == o.value) return is_equality && !o.is_equality;
        return value < o.value;
      }
      return literal.Variable() < o.literal.Variable();
    }
  };
  std::vector<std::vector<EqualityDetectionHelper>> var_to_equalities(
      model_proto.variables_size());

  // TODO(user): We will re-add the same implied bounds during probing, so
  // it might not be necessary to do that here. Also, it might be too early
  // if some of the literal view used in the LP are created later, but that
  // should be fixable via calls to implied_bounds->NotifyNewIntegerView().
  auto* implied_bounds = m->GetOrCreate<ImpliedBounds>();
  auto* detector = m->GetOrCreate<ProductDetector>();

  // `ImpliedBounds::GetImpliedValues()` is only consumed by
  // `ExtractElementEncoding()` on unenforced exactly_one, circuit, and routes
  // constraints. Skip populating it when none are present.
  bool has_element_encoding_candidate = false;
  for (const ConstraintProto& ct : model_proto.constraints()) {
    if (!ct.enforcement_literal().empty()) continue;
    switch (ct.constraint_case()) {
      case ConstraintProto::kExactlyOne:
      case ConstraintProto::kCircuit:
      case ConstraintProto::kRoutes:
        has_element_encoding_candidate = true;
        break;
      default:
        break;
    }
    if (has_element_encoding_candidate) break;
  }
  if (!has_element_encoding_candidate) {
    implied_bounds->ClearAndDisableImpliedValues();
  }

  // Detection of literals equivalent to (i_var >= bound). We also collect
  // all the half-reified parts and we will sort the vector for detection of the
  // equivalence.
  struct InequalityDetectionHelper {
    const ConstraintProto* ct;
    sat::Literal literal;
    IntegerLiteral i_lit;

    bool operator<(const InequalityDetectionHelper& o) const {
      if (literal.Variable() == o.literal.Variable()) {
        return i_lit.var < o.i_lit.var;
      }
      return literal.Variable() < o.literal.Variable();
    }
  };
  std::vector<InequalityDetectionHelper> inequalities;

  // These loops can be long on large models, and they are run by each worker
  // before it can check the time limit. Aborting early is safe: constraints
  // not marked as already loaded will just be loaded normally.
  TimeLimitCheckEveryNCalls time_limit_check(1000, time_limit);

  // Loop over all constraints and fill var_to_equalities and inequalities.
  for (const ConstraintProto& ct : model_proto.constraints()) {
    if (time_limit_check.LimitReached()) return;
    if (ct.constraint_case() != ConstraintProto::ConstraintCase::kLinear) {
      continue;
    }
    if (ct.enforcement_literal().size() != 1) continue;
    if (ct.linear().vars_size() != 1) continue;

    // ct is a linear constraint with one term and one enforcement literal.
    const sat::Literal enforcement_literal =
        mapping->Literal(ct.enforcement_literal(0));
    if (sat_solver->Assignment().LiteralIsFalse(enforcement_literal)) continue;

    const int ref = ct.linear().vars(0);
    const int var = PositiveRef(ref);

    const Domain domain = ReadDomainFromProto(model_proto.variables(var));
    const Domain domain_if_enforced =
        ReadDomainFromProto(ct.linear())
            .InverseMultiplicationBy(ct.linear().coeffs(0) *
                                     (RefIsPositive(ref) ? 1 : -1));

    if (domain_if_enforced.IsEmpty()) {
      if (!sat_solver->AddUnitClause(enforcement_literal.Negated())) return;
      continue;
    }

    // Detect enforcement_literal => (var >= value or var <= value).
    if (domain_if_enforced.NumIntervals() == 1) {
      if (domain_if_enforced.Max() >= domain.Max() &&
          domain_if_enforced.Min() > domain.Min()) {
        inequalities.push_back({&ct, enforcement_literal,
                                IntegerLiteral::GreaterOrEqual(
                                    mapping->Integer(var),
                                    IntegerValue(domain_if_enforced.Min()))});
      } else if (domain_if_enforced.Min() <= domain.Min() &&
                 domain_if_enforced.Max() < domain.Max()) {
        inequalities.push_back({&ct, enforcement_literal,
                                IntegerLiteral::LowerOrEqual(
                                    mapping->Integer(var),
                                    IntegerValue(domain_if_enforced.Max()))});
      }
    }

    // Detect implied bounds. The test is less strict than the above
    // test.
    if (domain_if_enforced.Min() > domain.Min()) {
      implied_bounds->Add(
          enforcement_literal,
          IntegerLiteral::GreaterOrEqual(
              mapping->Integer(var), IntegerValue(domain_if_enforced.Min())));
    }
    if (domain_if_enforced.Max() < domain.Max()) {
      implied_bounds->Add(
          enforcement_literal,
          IntegerLiteral::LowerOrEqual(mapping->Integer(var),
                                       IntegerValue(domain_if_enforced.Max())));
    }

    // Detect enforcement_literal => (var == value or var != value).
    //
    // Note that for domains with 2 values like [0, 1], we will detect both ==
    // 0 and != 1. Similarly, for a domain in [min, max], we should both
    // detect (== min) and (<= min), and both detect (== max) and (>= max).
    {
      const Domain inter = domain.IntersectionWith(domain_if_enforced);
      if (!inter.IsEmpty() && inter.Min() == inter.Max()) {
        if (inter.Min() == 0) {
          detector->ProcessConditionalZero(enforcement_literal,
                                           mapping->Integer(var));
        }
        var_to_equalities[var].push_back(
            {&ct, enforcement_literal, inter.Min(), true});
      }
    }
    {
      const Domain inter =
          domain.IntersectionWith(domain_if_enforced.Complement());
      if (!inter.IsEmpty() && inter.Min() == inter.Max()) {
        var_to_equalities[var].push_back(
            {&ct, enforcement_literal, inter.Min(), false});
      }
    }
  }

  // Detect Literal <=> X >= value
  int num_inequalities = 0;
  {
    const uint64_t n = inequalities.size();
    dt.Advance(n * absl::bit_width(n));
    std::sort(inequalities.begin(), inequalities.end());
  }
  for (int i = 0; i + 1 < inequalities.size(); i++) {
    if (inequalities[i].literal != inequalities[i + 1].literal.Negated()) {
      continue;
    }

    // TODO(user): In these cases, we could fix the enforcement literal right
    // away or ignore the constraint. Note that it will be done later anyway
    // though.
    if (integer_trail->IntegerLiteralIsTrue(inequalities[i].i_lit) ||
        integer_trail->IntegerLiteralIsFalse(inequalities[i].i_lit)) {
      continue;
    }
    if (integer_trail->IntegerLiteralIsTrue(inequalities[i + 1].i_lit) ||
        integer_trail->IntegerLiteralIsFalse(inequalities[i + 1].i_lit)) {
      continue;
    }

    const auto pair_a = encoder->Canonicalize(inequalities[i].i_lit);
    const auto pair_b = encoder->Canonicalize(inequalities[i + 1].i_lit);
    if (pair_a.first == pair_b.second) {
      ++num_inequalities;
      encoder->AssociateToIntegerLiteral(inequalities[i].literal,
                                         inequalities[i].i_lit);
      mapping->already_loaded_ct_.insert(inequalities[i].ct);
      mapping->already_loaded_ct_.insert(inequalities[i + 1].ct);
      mapping->encoding_ct_.insert(inequalities[i].ct);
      mapping->encoding_ct_.insert(inequalities[i + 1].ct);
    }
  }

  // Encode the half-inequalities.
  int num_half_inequalities = 0;
  for (const auto inequality : inequalities) {
    if (time_limit_check.LimitReached()) return;
    if (mapping->ConstraintIsAlreadyLoaded(inequality.ct)) continue;
    AddImplication(inequality.literal,
                   encoder->GetOrCreateAssociatedLiteral(inequality.i_lit), m);
    if (sat_solver->ModelIsUnsat()) return;

    ++num_half_inequalities;
    mapping->already_loaded_ct_.insert(inequality.ct);
  }
  if (!inequalities.empty()) {
    SOLVER_LOG(logger, "[Encoding] ", num_inequalities,
               " literals associated to VAR >= value, and ",
               num_half_inequalities, " half-associations.");
  }

  // Detect Literal <=> X == value and associate them in the IntegerEncoder.
  //
  // TODO(user): Fully encode variables that are almost fully encoded?
  int num_equalities = 0;
  int num_half_equalities = 0;
  int num_fully_encoded = 0;
  int num_partially_encoded = 0;
  for (int i = 0; i < var_to_equalities.size(); ++i) {
    std::vector<EqualityDetectionHelper>& encoding = var_to_equalities[i];
    if (encoding.empty()) continue;
    {
      const uint64_t n = encoding.size();
      dt.Advance(n * absl::bit_width(n));
      std::sort(encoding.begin(), encoding.end());
    }

    absl::flat_hash_set<int64_t> values;
    const IntegerVariable var = mapping->integers_[i];
    for (int j = 0; j + 1 < encoding.size(); j++) {
      if ((encoding[j].value != encoding[j + 1].value) ||
          (encoding[j].literal != encoding[j + 1].literal.Negated()) ||
          (encoding[j].is_equality != true) ||
          (encoding[j + 1].is_equality != false)) {
        continue;
      }

      ++num_equalities;
      encoder->AssociateToIntegerEqualValue(encoding[j].literal, var,
                                            IntegerValue(encoding[j].value));
      mapping->already_loaded_ct_.insert(encoding[j].ct);
      mapping->already_loaded_ct_.insert(encoding[j + 1].ct);
      mapping->encoding_ct_.insert(encoding[j].ct);
      mapping->encoding_ct_.insert(encoding[j + 1].ct);
      values.insert(encoding[j].value);
    }

    // TODO(user): Try to remove it. Normally we caught UNSAT above, but
    // tests are very flaky (it only happens in parallel). Keeping it there for
    // the time being.
    if (sat_solver->ModelIsUnsat()) return;

    if (time_limit->LimitReached()) return;

    // Encode the half-equalities.
    //
    // TODO(user): delay this after PropagateEncodingFromEquivalenceRelations()?
    // Otherwise we might create new Boolean variables for no reason. Note
    // however, that in the presolve, we should only use the "representative" in
    // linear constraints, so we should be fine.
    for (const auto equality : encoding) {
      if (mapping->ConstraintIsAlreadyLoaded(equality.ct)) continue;
      if (equality.is_equality) {
        // If we have just an half-equality, let's not create the <=> literal
        // but just add two implications. If we don't create holes, we don't
        // really need the reverse literal. This way it is also possible for
        // the ExtractElementEncoding() to detect later that actually this
        // literal is <=> to var == value, and this way we create one fewer
        // Boolean for the same result.
        //
        // TODO(user): It is not 100% clear what is the best encoding and if
        // we should create equivalent literals or rely on propagator instead
        // to push bounds.
        AddImplication(equality.literal,
                       encoder->GetOrCreateAssociatedLiteral(
                           IntegerLiteral::GreaterOrEqual(var, equality.value)),
                       m);
        AddImplication(equality.literal,
                       encoder->GetOrCreateAssociatedLiteral(
                           IntegerLiteral::LowerOrEqual(var, equality.value)),
                       m);
      } else {
        const Literal eq = encoder->GetOrCreateLiteralAssociatedToEquality(
            var, equality.value);
        AddImplication(equality.literal, eq.Negated(), m);
      }

      ++num_half_equalities;
      mapping->already_loaded_ct_.insert(equality.ct);
    }

    // Update stats.
    if (encoder->VariableIsFullyEncoded(var)) {
      ++num_fully_encoded;
    } else {
      ++num_partially_encoded;
    }
  }

  if (num_equalities > 0 || num_half_equalities > 0) {
    SOLVER_LOG(logger, "[Encoding] ", num_equalities,
               " literals associated to VAR == value, and ",
               num_half_equalities, " half-associations.");
  }
  if (num_fully_encoded > 0) {
    SOLVER_LOG(logger,
               "[Encoding] num_fully_encoded_variables:", num_fully_encoded);
  }
  if (num_partially_encoded > 0) {
    SOLVER_LOG(logger, "[Encoding] num_partially_encoded_variables:",
               num_partially_encoded);
  }
}

void ExtractElementEncoding(const CpModelProto& model_proto, Model* m) {
  int num_element_encoded = 0;
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* logger = m->GetOrCreate<SolverLogger>();
  auto* encoder = m->GetOrCreate<IntegerEncoder>();
  auto* sat_solver = m->GetOrCreate<SatSolver>();
  auto* implied_bounds = m->GetOrCreate<ImpliedBounds>();
  auto* element_encodings = m->GetOrCreate<ElementEncodings>();

  // Scan all exactly_one constraints and look for literal => var == value to
  // detect element encodings.
  int num_support_clauses = 0;
  int num_dedicated_propagator = 0;
  std::vector<Literal> clause;
  std::vector<Literal> selectors;
  std::vector<AffineExpression> exprs;
  std::vector<AffineExpression> negated_exprs;
  int exactly_one_index = 0;
  auto process_exactly_one = [&](absl::Span<const int> exo_proto_literals,
                                 absl::string_view log_name) {
    ++exactly_one_index;  // Increase once for each exactly_one.

    // Project the implied values onto each integer variable.
    absl::btree_map<IntegerVariable, std::vector<ValueLiteralPair>>
        var_to_value_literal_list;
    for (const int ref : exo_proto_literals) {
      const Literal literal = mapping->Literal(ref);
      for (const auto& var_value : implied_bounds->GetImpliedValues(literal)) {
        var_to_value_literal_list[var_value.first].push_back(
            {var_value.second, literal});
      }
    }

    // Used for logging only.
    std::vector<IntegerVariable> encoded_variables;
    std::string encoded_variables_str;

    // Search for variables fully covered by the literals of the exactly_one.
    for (auto& [var, encoding] : var_to_value_literal_list) {
      if (encoding.size() < exo_proto_literals.size()) {
        VLOG(2) << "X" << var.value() << " has " << encoding.size()
                << " implied values, and a domain of size "
                << m->GetOrCreate<IntegerTrail>()->LevelZeroDomain(var).Size();
        continue;
      }

      // We use the order of literals of the exactly_one.
      ++num_element_encoded;
      element_encodings->Add(var, encoding, exactly_one_index);
      if (VLOG_IS_ON(1)) {
        encoded_variables.push_back(var);
        absl::StrAppend(&encoded_variables_str, " X", var.value());
      }

      // Encode the holes propagation (but we don't create extra literals if
      // they are not already there). If there are non-encoded values, we
      // also add the direct min/max propagation.
      bool need_extra_propagation = false;
      std::sort(encoding.begin(), encoding.end(),
                ValueLiteralPair::CompareByValue());
      for (int i = 0, j = 0; i < encoding.size(); i = j) {
        j = i + 1;
        const IntegerValue value = encoding[i].value;
        while (j < encoding.size() && encoding[j].value == value) ++j;

        if (j - i == 1) {
          // Let's not create var >= value or var <= value if they do not
          // exist.
          if (!encoder->IsFixedOrHasAssociatedLiteral(
                  IntegerLiteral::GreaterOrEqual(var, value)) ||
              !encoder->IsFixedOrHasAssociatedLiteral(
                  IntegerLiteral::LowerOrEqual(var, value))) {
            need_extra_propagation = true;
            continue;
          }
          encoder->AssociateToIntegerEqualValue(encoding[i].literal, var,
                                                value);
        } else {
          // We do not create an extra literal if it doesn't exist.
          if (encoder->GetAssociatedEqualityLiteral(var, value) ==
              kNoLiteralIndex) {
            need_extra_propagation = true;
            continue;
          }

          // If all literals supporting a value are false, then the value
          // must be false. Note that such a clause is only useful if there
          // is more than one literal supporting the value, otherwise we
          // should already have detected the equivalence.
          ++num_support_clauses;
          clause.clear();
          for (int k = i; k < j; ++k) clause.push_back(encoding[k].literal);
          const Literal eq_lit =
              encoder->GetOrCreateLiteralAssociatedToEquality(var, value);
          clause.push_back(eq_lit.Negated());

          // TODO(user): It should be safe otherwise the exactly_one will
          // have duplicate literals, but I am not sure that if presolve is
          // off we can assume that.
          sat_solver->AddProblemClause(clause);
        }
      }
      if (need_extra_propagation) {
        ++num_dedicated_propagator;
        selectors.clear();
        exprs.clear();
        negated_exprs.clear();
        for (const auto [value, literal] : encoding) {
          selectors.push_back(literal);
          exprs.push_back(AffineExpression(value));
          negated_exprs.push_back(AffineExpression(-value));
        }
        auto* constraint =
            new GreaterThanAtLeastOneOfPropagator(var, exprs, selectors, {}, m);
        constraint->RegisterWith(m->GetOrCreate<GenericLiteralWatcher>());
        m->TakeOwnership(constraint);

        // And the <= side.
        constraint = new GreaterThanAtLeastOneOfPropagator(
            NegationOf(var), negated_exprs, selectors, {}, m);
        constraint->RegisterWith(m->GetOrCreate<GenericLiteralWatcher>());
        m->TakeOwnership(constraint);
      }
    }
    if (encoded_variables.size() > 1 && VLOG_IS_ON(1)) {
      VLOG(1) << log_name << " encodes " << encoded_variables.size()
              << " variables at the same time: " << encoded_variables_str;
    }
  };

  std::vector<std::vector<int>> incoming_node_literals;
  std::vector<std::vector<int>> outgoing_node_literals;
  std::vector<int> tmp_tails;
  std::vector<int> tmp_heads;
  for (int c = 0; c < model_proto.constraints_size(); ++c) {
    const ConstraintProto& ct = model_proto.constraints(c);
    if (!ct.enforcement_literal().empty()) continue;
    if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      process_exactly_one(ct.exactly_one().literals(),
                          absl::StrCat("exactly_one(", c, ")"));
    } else if (ct.constraint_case() == ConstraintProto::kCircuit) {
      tmp_tails = {ct.circuit().tails().begin(), ct.circuit().tails().end()};
      tmp_heads = {ct.circuit().heads().begin(), ct.circuit().heads().end()};
      const int num_nodes = ReindexArcs(&tmp_tails, &tmp_heads);
      incoming_node_literals.clear();
      incoming_node_literals.resize(num_nodes);
      outgoing_node_literals.clear();
      outgoing_node_literals.resize(num_nodes);
      for (int i = 0; i < tmp_tails.size(); ++i) {
        const int lit = ct.circuit().literals(i);
        incoming_node_literals[tmp_heads[i]].push_back(lit);
        outgoing_node_literals[tmp_tails[i]].push_back(lit);
      }
      for (const auto& literals : incoming_node_literals) {
        process_exactly_one(literals, absl::StrCat("circuit_in(", c, ")"));
      }
      for (const auto& literals : outgoing_node_literals) {
        process_exactly_one(literals, absl::StrCat("circuit_out(", c, ")"));
      }
    } else if (ct.constraint_case() == ConstraintProto::kRoutes) {
      tmp_tails = {ct.routes().tails().begin(), ct.routes().tails().end()};
      tmp_heads = {ct.routes().heads().begin(), ct.routes().heads().end()};
      const int num_nodes = ReindexArcs(&tmp_tails, &tmp_heads);
      incoming_node_literals.clear();
      incoming_node_literals.resize(num_nodes);
      outgoing_node_literals.clear();
      outgoing_node_literals.resize(num_nodes);
      for (int i = 0; i < tmp_tails.size(); ++i) {
        const int lit = ct.routes().literals(i);
        incoming_node_literals[tmp_heads[i]].push_back(lit);
        outgoing_node_literals[tmp_tails[i]].push_back(lit);
      }
      for (int i = 1; i < num_nodes; ++i) {
        process_exactly_one(incoming_node_literals[i],
                            absl::StrCat("routes_in(", c, ")"));
        process_exactly_one(outgoing_node_literals[i],
                            absl::StrCat("routes_out(", c, ")"));
      }
    }
  }

  // `ImpliedBounds::GetImpliedValues()` is no longer read after this point.
  implied_bounds->ClearAndDisableImpliedValues();

  if (num_element_encoded > 0) {
    SOLVER_LOG(logger,
               "[Encoding] num_element_encodings: ", num_element_encoded);
  }
  if (num_support_clauses > 0) {
    SOLVER_LOG(logger, "[Encoding] Added ", num_support_clauses,
               " element support clauses, and ", num_dedicated_propagator,
               " dedicated propagators.");
  }
}

void PropagateEncodingFromEquivalenceRelations(const CpModelProto& model_proto,
                                               Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* encoder = m->GetOrCreate<IntegerEncoder>();
  auto* sat_solver = m->GetOrCreate<SatSolver>();

  // Loop over all constraints and find affine ones.
  int64_t num_associations = 0;
  int64_t num_set_to_false = 0;
  for (const ConstraintProto& ct : model_proto.constraints()) {
    if (!ct.enforcement_literal().empty()) continue;
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    if (ct.linear().vars_size() != 2) continue;
    if (!ConstraintIsEq(ct.linear())) continue;

    const IntegerValue rhs(ct.linear().domain(0));

    // Make sure the coefficients are positive.
    IntegerVariable var1 = mapping->Integer(ct.linear().vars(0));
    IntegerVariable var2 = mapping->Integer(ct.linear().vars(1));
    IntegerValue coeff1(ct.linear().coeffs(0));
    IntegerValue coeff2(ct.linear().coeffs(1));
    if (coeff1 < 0) {
      var1 = NegationOf(var1);
      coeff1 = -coeff1;
    }
    if (coeff2 < 0) {
      var2 = NegationOf(var2);
      coeff2 = -coeff2;
    }

    // TODO(user): This is not supposed to happen, but apparently it did
    // once on routing_GCM_0001_sat.fzn. Investigate and fix.
    if (coeff1 == 0 || coeff2 == 0) continue;

    // We first map the >= literals.
    // It is important to do that first, since otherwise mapping a == literal
    // might create the underlying >= and <= literals.
    for (int i = 0; i < 2; ++i) {
      for (const auto [value1, literal1] :
           encoder->PartialGreaterThanEncoding(var1)) {
        const IntegerValue bound2 = FloorRatio(rhs - value1 * coeff1, coeff2);
        ++num_associations;
        encoder->AssociateToIntegerLiteral(
            literal1, IntegerLiteral::LowerOrEqual(var2, bound2));
      }
      std::swap(var1, var2);
      std::swap(coeff1, coeff2);
    }

    // Same for the == literals.
    //
    // TODO(user): This is similar to LoadEquivalenceAC() for un-reified
    // constraints, but when the latter is called, more encoding might have
    // taken place.
    for (int i = 0; i < 2; ++i) {
      const auto copy = encoder->PartialDomainEncoding(var1);
      for (const auto value_literal : copy) {
        const IntegerValue value1 = value_literal.value;
        const IntegerValue intermediate = rhs - value1 * coeff1;
        if (intermediate % coeff2 != 0) {
          // Using this function deals properly with UNSAT.
          ++num_set_to_false;
          if (!sat_solver->AddUnitClause(value_literal.literal.Negated())) {
            return;
          }
          continue;
        }
        ++num_associations;
        encoder->AssociateToIntegerEqualValue(value_literal.literal, var2,
                                              intermediate / coeff2);
      }
      std::swap(var1, var2);
      std::swap(coeff1, coeff2);
    }
  }

  if (num_associations > 0) {
    VLOG(1) << "Num associations from equivalences = " << num_associations;
  }
  if (num_set_to_false > 0) {
    VLOG(1) << "Num literals set to false from equivalences = "
            << num_set_to_false;
  }
}

void DetectOptionalVariables(const CpModelProto& model_proto, Model* m) {
  const SatParameters& parameters = *(m->GetOrCreate<SatParameters>());
  if (!parameters.use_optional_variables()) return;
  if (parameters.enumerate_all_solutions()) return;

  // The variables from the objective cannot be marked as optional!
  const int num_proto_variables = model_proto.variables_size();
  std::vector<bool> already_seen(num_proto_variables, false);
  if (model_proto.has_objective()) {
    for (const int ref : model_proto.objective().vars()) {
      already_seen[PositiveRef(ref)] = true;
    }
  }

  // Compute for each variable the intersection of the enforcement literals
  // of the constraints in which they appear.
  //
  // TODO(user): This deals with the simplest cases, but we could try to
  // detect literals that imply all the constraints in which a variable
  // appears to be false. This can be done with an LCA computation in the tree
  // of Boolean implications (once the presolve removes cycles). Not sure if we
  // can properly exploit that afterwards though. Do some research!
  std::vector<std::vector<int>> enforcement_intersection(num_proto_variables);
  absl::btree_set<int> literals_set;
  for (int c = 0; c < model_proto.constraints_size(); ++c) {
    const ConstraintProto& ct = model_proto.constraints(c);
    if (ct.enforcement_literal().empty()) {
      for (const int var : UsedVariables(ct)) {
        already_seen[var] = true;
        enforcement_intersection[var].clear();
      }
    } else {
      literals_set.clear();
      literals_set.insert(ct.enforcement_literal().begin(),
                          ct.enforcement_literal().end());
      for (const int var : UsedVariables(ct)) {
        if (!already_seen[var]) {
          enforcement_intersection[var].assign(ct.enforcement_literal().begin(),
                                               ct.enforcement_literal().end());
        } else {
          // Take the intersection.
          std::vector<int>& vector_ref = enforcement_intersection[var];
          int new_size = 0;
          for (const int literal : vector_ref) {
            if (literals_set.contains(literal)) {
              vector_ref[new_size++] = literal;
            }
          }
          vector_ref.resize(new_size);
        }
        already_seen[var] = true;
      }
    }
  }

  // Auto-detect optional variables.
  int num_optionals = 0;
  for (int var = 0; var < num_proto_variables; ++var) {
    const IntegerVariableProto& var_proto = model_proto.variables(var);
    const int64_t min = var_proto.domain(0);
    const int64_t max = var_proto.domain(var_proto.domain().size() - 1);
    if (min == max) continue;
    if (min == 0 && max == 1) continue;
    if (enforcement_intersection[var].empty()) continue;

    ++num_optionals;
  }

  if (num_optionals > 0) {
    SOLVER_LOG(m->GetOrCreate<SolverLogger>(), "Auto-detected ", num_optionals,
               " optional variables. Note that for now we DO NOT do anything "
               "with this information.");
  }
}

void DetectContinuousVariables(const CpModelProto& model_proto, Model* m) {
  const SatParameters& parameters = *(m->GetOrCreate<SatParameters>());
  if (parameters.enumerate_all_solutions()) return;

  const int num_proto_vars = model_proto.variables_size();
  if (num_proto_vars == 0) return;
  const auto* mapping = m->Get<CpModelMapping>();
  const auto* integer_trail = m->Get<IntegerTrail>();
  const auto* trail = m->Get<Trail>();
  if (mapping == nullptr || integer_trail == nullptr || trail == nullptr) {
    return;
  }

  std::vector<bool> only_in_linear(num_proto_vars, true);
  std::vector<bool> in_any_linear(num_proto_vars, false);
  for (const ConstraintProto& ct : model_proto.constraints()) {
    for (const int lit : ct.enforcement_literal()) {
      only_in_linear[PositiveRef(lit)] = false;
    }
    if (ct.constraint_case() == ConstraintProto::kLinear) {
      for (const int ref : ct.linear().vars()) {
        in_any_linear[PositiveRef(ref)] = true;
      }
    } else if (ct.constraint_case() == ConstraintProto::kInterval) {
      // Fixed-size shifted intervals `[x + o, x + o + s]` (e.g., extracted from
      // big-M disjunctions by DetectNoOverlapConstraints) are purely linear /
      // disjunctive in `x` and preserve its continuous-like semantics.
      const IntervalConstraintProto& iv = ct.interval();
      const bool is_fixed_size_shifted =
          iv.size().vars().empty() && iv.start().vars_size() == 1 &&
          iv.end().vars_size() == 1 && iv.start().vars(0) == iv.end().vars(0) &&
          std::abs(iv.start().coeffs(0)) == 1 &&
          iv.start().coeffs(0) == iv.end().coeffs(0);
      if (!is_fixed_size_shifted) {
        for (const int var : UsedVariables(ct)) {
          only_in_linear[PositiveRef(var)] = false;
        }
      }
    } else {
      for (const int var : UsedVariables(ct)) {
        only_in_linear[PositiveRef(var)] = false;
      }
    }
  }

  constexpr double kMinContinuousSpan = 1000.0;
  constexpr double kMaxRelativeRowStep = 1e-3;
  std::vector<double> var_lb(num_proto_vars, 0.0);
  std::vector<double> var_ub(num_proto_vars, 0.0);
  std::vector<double> var_span(num_proto_vars, 0.0);
  std::vector<bool> is_candidate(num_proto_vars, false);
  int num_candidates = 0;
  for (int v = 0; v < num_proto_vars; ++v) {
    if (mapping->IsInteger(v)) {
      const IntegerVariable var = mapping->Integer(v);
      var_lb[v] = ToDouble(integer_trail->LevelZeroLowerBound(var));
      var_ub[v] = ToDouble(integer_trail->LevelZeroUpperBound(var));
      var_span[v] = var_ub[v] - var_lb[v];
    } else if (mapping->IsBoolean(v)) {
      const Literal lit = mapping->Literal(v);
      if (trail->Assignment().VariableIsAssigned(lit.Variable())) {
        const double val = trail->Assignment().LiteralIsTrue(lit) ? 1.0 : 0.0;
        var_lb[v] = val;
        var_ub[v] = val;
        var_span[v] = 0.0;
      } else {
        var_lb[v] = 0.0;
        var_ub[v] = 1.0;
        var_span[v] = 1.0;
      }
      continue;
    } else {
      continue;
    }
    if (!only_in_linear[v] || !in_any_linear[v]) continue;
    if (var_span[v] < kMinContinuousSpan) continue;
    const Domain domain = ReadDomainFromProto(model_proto.variables(v));
    if (static_cast<double>(domain.Size()) < kMinContinuousSpan ||
        static_cast<double>(domain.Size()) < 0.01 * var_span[v]) {
      continue;
    }
    is_candidate[v] = true;
    ++num_candidates;
  }
  if (num_candidates == 0) return;

  for (const ConstraintProto& ct : model_proto.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    const LinearConstraintProto& lin = ct.linear();
    // Skip unary enforced indicator bounds (e.g., not(y) => x == 0).
    if (lin.vars_size() <= 1 && !ct.enforcement_literal().empty()) continue;
    double min_activity = 0.0;
    double max_activity = 0.0;
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int v = PositiveRef(lin.vars(i));
      const double coeff = static_cast<double>(lin.coeffs(i));
      const double t1 = coeff * var_lb[v];
      const double t2 = coeff * var_ub[v];
      min_activity += std::min(t1, t2);
      max_activity += std::max(t1, t2);
    }
    double row_scale = max_activity - min_activity;
    if (row_scale <= 0.0) continue;
    if (lin.domain_size() >= 2) {
      const int64_t ct_lb = lin.domain(0);
      const int64_t ct_ub = lin.domain(lin.domain_size() - 1);
      if (ct_lb > kint64min && static_cast<double>(ct_lb) > min_activity) {
        const double lb = static_cast<double>(ct_lb);
        row_scale =
            std::min(row_scale, std::max(std::abs(lb), lb - min_activity));
      }
      if (ct_ub < kint64max && static_cast<double>(ct_ub) < max_activity) {
        const double ub = static_cast<double>(ct_ub);
        row_scale =
            std::min(row_scale, std::max(std::abs(ub), max_activity - ub));
      }
    }
    for (int i = 0; i < lin.vars_size(); ++i) {
      const int v = PositiveRef(lin.vars(i));
      if (is_candidate[v] && std::abs(static_cast<double>(lin.coeffs(i))) >
                                 kMaxRelativeRowStep * row_scale) {
        is_candidate[v] = false;
      }
    }
  }

  auto* continuous_vars = m->GetOrCreate<ContinuousVariables>();
  for (int v = 0; v < num_proto_vars; ++v) {
    if (is_candidate[v]) {
      continuous_vars->MarkContinuous(mapping->Integer(v));
    }
  }
  if (continuous_vars->num_continuous > 0) {
    VLOG(1) << "Detected " << continuous_vars->num_continuous << " / "
            << num_proto_vars << " continuous-like variables.";
  }
}

void AddFullEncodingFromSearchBranching(const CpModelProto& model_proto,
                                        Model* m) {
  if (model_proto.search_strategy().empty()) return;

  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  for (const DecisionStrategyProto& strategy : model_proto.search_strategy()) {
    if (strategy.domain_reduction_strategy() ==
        DecisionStrategyProto::SELECT_MEDIAN_VALUE) {
      for (const LinearExpressionProto& expr : strategy.exprs()) {
        const int var = expr.vars(0);
        if (!mapping->IsInteger(var)) continue;
        const IntegerVariable variable = mapping->Integer(var);
        if (!integer_trail->IsFixed(variable)) {
          m->Add(FullyEncodeVariable(variable));
        }
      }
    }
  }
}

// ============================================================================
// Constraint loading functions.
// ============================================================================

void LoadBoolOrConstraint(const ConstraintProto& ct, Model* m) {
  DeterministicTimer<{.scale = 9.5e-09, .offset = 3.3e-07}> dt(
      m->GetOrCreate<TimeLimit>(),
      ct.bool_or().literals_size() + ct.enforcement_literal_size());
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* sat_solver = m->GetOrCreate<SatSolver>();
  std::vector<Literal> literals = mapping->Literals(ct.bool_or().literals());
  for (const int ref : ct.enforcement_literal()) {
    literals.push_back(mapping->Literal(ref).Negated());
  }
  sat_solver->AddProblemClause(literals);
  if (literals.size() == 3) {
    m->GetOrCreate<ProductDetector>()->ProcessTernaryClause(literals);
  }
}

void LoadBoolAndConstraint(const ConstraintProto& ct, Model* m) {
  DeterministicTimer<{.scale = 3.4e-07}> dt(
      m->GetOrCreate<TimeLimit>(),
      ct.enforcement_literal_size() + ct.bool_and().literals_size());
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* sat_solver = m->GetOrCreate<SatSolver>();

  const int num_enforcements = ct.enforcement_literal().size();
  const int num_literals = ct.bool_and().literals().size();
  const int64_t expanded_literals =
      static_cast<int64_t>(num_enforcements + 1) * num_literals;
  const int64_t encoded_literals =
      (num_enforcements + 1) + 2 * (num_enforcements + num_literals);
  if (expanded_literals - encoded_literals > 100) {
    const Literal implied(m->Add(NewBooleanVariable()), true);
    for (const Literal literal : mapping->Literals(ct.bool_and().literals())) {
      sat_solver->AddProblemClause({implied.Negated(), literal});
    }
    std::vector<Literal> clause;
    clause.reserve(num_enforcements + 1);
    for (const int ref : ct.enforcement_literal()) {
      const Literal e_lit = mapping->Literal(ref);
      clause.push_back(e_lit.Negated());
      sat_solver->AddProblemClause({e_lit, implied.Negated()});
    }
    clause.push_back(implied);
    sat_solver->AddProblemClause(clause);
    return;
  }

  std::vector<Literal> literals;
  literals.reserve(num_enforcements + 1);
  for (const int ref : ct.enforcement_literal()) {
    literals.push_back(mapping->Literal(ref).Negated());
  }
  for (const Literal literal : mapping->Literals(ct.bool_and().literals())) {
    literals.push_back(literal);
    sat_solver->AddProblemClause(literals);
    literals.pop_back();
  }
}

void LoadAtMostOneConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* implications = m->GetOrCreate<BinaryImplicationGraph>();
  CHECK(!HasEnforcementLiteral(ct)) << "Not supported.";
  if (!implications->AddAtMostOne(
          mapping->Literals(ct.at_most_one().literals()))) {
    m->GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
  }
}

void LoadExactlyOneConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  CHECK(!HasEnforcementLiteral(ct)) << "Not supported.";
  const auto& literals = mapping->Literals(ct.exactly_one().literals());
  AddExactlyOneConstraint(literals, m);
  if (literals.size() == 3) {
    m->GetOrCreate<ProductDetector>()->ProcessTernaryExactlyOne(literals);
  }
}

void LoadBoolXorConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  AddLiteralXorIs(mapping->Literals(ct.enforcement_literal()),
                  mapping->Literals(ct.bool_xor().literals()), true, m);
}

namespace {

// Boolean encoding of:
// enforcement_literal => coeff1 * var1 + coeff2 * var2 == rhs;
void LoadEquivalenceAC(const std::vector<Literal>& enforcement_literal,
                       IntegerValue coeff1, IntegerVariable var1,
                       IntegerValue coeff2, IntegerVariable var2,
                       const IntegerValue rhs, Model* m) {
  auto* encoder = m->GetOrCreate<IntegerEncoder>();
  CHECK(encoder->VariableIsFullyEncoded(var1));
  CHECK(encoder->VariableIsFullyEncoded(var2));
  absl::flat_hash_map<IntegerValue, Literal> term1_value_to_literal;
  for (const auto value_literal : encoder->FullDomainEncoding(var1)) {
    term1_value_to_literal[coeff1 * value_literal.value] =
        value_literal.literal;
  }
  const auto copy = encoder->FullDomainEncoding(var2);
  for (const auto value_literal : copy) {
    const IntegerValue target = rhs - value_literal.value * coeff2;
    if (!term1_value_to_literal.contains(target)) {
      AddEnforcedClause(enforcement_literal, {value_literal.literal.Negated()},
                        m);
    } else {
      const Literal target_literal = term1_value_to_literal[target];
      AddEnforcedClause(enforcement_literal,
                        {value_literal.literal.Negated(), target_literal}, m);
      AddEnforcedClause(enforcement_literal,
                        {value_literal.literal, target_literal.Negated()}, m);

      // This "target" can never be reached again, so it is safe to remove it.
      // We do that so we know the term1 values that are never reached.
      term1_value_to_literal.erase(target);
    }
  }

  // Exclude the values that can never be "matched" by coeff2 * var2.
  // We need the std::sort() to be deterministic!
  std::vector<Literal> implied_false;
  for (const auto entry : term1_value_to_literal) {
    implied_false.push_back(entry.second);
  }
  std::sort(implied_false.begin(), implied_false.end());
  for (const Literal l : implied_false) {
    AddEnforcedClause(enforcement_literal, {l.Negated()}, m);
  }
}

// Boolean encoding of:
// enforcement_literal => coeff1 * var1 + coeff2 * var2 != rhs;
void LoadEquivalenceNeqAC(const std::vector<Literal>& enforcement_literal,
                          IntegerValue coeff1, IntegerVariable var1,
                          IntegerValue coeff2, IntegerVariable var2,
                          const IntegerValue rhs, Model* m) {
  auto* encoder = m->GetOrCreate<IntegerEncoder>();
  CHECK(encoder->VariableIsFullyEncoded(var1));
  CHECK(encoder->VariableIsFullyEncoded(var2));
  absl::flat_hash_map<IntegerValue, Literal> term1_value_to_literal;
  for (const auto value_literal : encoder->FullDomainEncoding(var1)) {
    term1_value_to_literal[coeff1 * value_literal.value] =
        value_literal.literal;
  }
  const auto copy = encoder->FullDomainEncoding(var2);
  for (const auto value_literal : copy) {
    const IntegerValue target_value = rhs - value_literal.value * coeff2;
    const auto& it = term1_value_to_literal.find(target_value);
    if (it != term1_value_to_literal.end()) {
      const Literal target_literal = it->second;
      AddEnforcedClause(
          enforcement_literal,
          {value_literal.literal.Negated(), target_literal.Negated()}, m);
    }
  }
}

bool IsPartOfProductEncoding(const ConstraintProto& ct) {
  if (ct.enforcement_literal().size() != 1) return false;
  if (ct.linear().vars().size() > 2) return false;
  if (ct.linear().domain().size() != 2) return false;
  if (ct.linear().domain(0) != 0) return false;
  if (ct.linear().domain(1) != 0) return false;
  for (const int64_t coeff : ct.linear().coeffs()) {
    if (std::abs(coeff) != 1) return false;
  }
  return true;
}

}  // namespace

void SplitAndLoadIntermediateConstraints(bool lb_required, bool ub_required,
                                         std::vector<IntegerVariable>* vars,
                                         std::vector<IntegerValue>* coeffs,
                                         Model* m) {
  if (vars->empty()) return;
  const uint64_t n = vars->size();
  DeterministicTimer<{.scale = 2.4e-08, .offset = 1.6e-07}> dt(
      m->GetOrCreate<TimeLimit>(), n * absl::bit_width(n));
  // If we enumerate all solutions, then we want intermediate variables to be
  // tight independently of what side is required.
  if (m->GetOrCreate<SatParameters>()->enumerate_all_solutions()) {
    lb_required = true;
    ub_required = true;
  }

  // We sort by absolute value of coefficients. They separate - from +, and then
  // by variable order, usually variables with the same "meaning" are defined
  // together in a model.
  const int num_terms = vars->size();
  std::vector<std::pair<IntegerVariable, IntegerValue>> terms;
  {
    terms.reserve(num_terms);
    for (int i = 0; i < num_terms; ++i) {
      terms.push_back({(*vars)[i], (*coeffs)[i]});
    }
    std::sort(terms.begin(), terms.end(),
              [](const std::pair<IntegerVariable, IntegerValue> a,
                 const std::pair<IntegerVariable, IntegerValue> b) {
                const int64_t abs_coeff_a = std::abs(a.second.value());
                const int64_t abs_coeff_b = std::abs(b.second.value());
                if (abs_coeff_a != abs_coeff_b) {
                  return abs_coeff_a < abs_coeff_b;
                }
                if (a.second != b.second) {
                  return a.second < b.second;
                }
                return a.first < b.first;
              });
  }
  std::vector<int64_t> sorted_coeffs;
  sorted_coeffs.resize(num_terms);
  for (int i = 0; i < num_terms; ++i) {
    sorted_coeffs[i] = terms[i].second.value();
  }
  const std::vector<std::pair<int, int>> buckets =
      HeuristicallySplitLongLinear(sorted_coeffs);

  std::vector<IntegerVariable> bucket_sum_vars;
  std::vector<IntegerValue> bucket_sum_coeffs;
  std::vector<IntegerVariable> local_vars;
  std::vector<IntegerValue> local_coeffs;

  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  for (const auto [start, size] : buckets) {
    // Just keep the same variable if the size of that bucket is one.
    if (size == 1) {
      const auto [var, coeff] = terms[start];
      bucket_sum_vars.push_back(var);
      bucket_sum_coeffs.push_back(coeff);
      continue;
    }

    local_vars.clear();
    local_coeffs.clear();
    int64_t bucket_lb = 0;
    int64_t bucket_ub = 0;
    int64_t gcd = 0;

    for (int i = 0; i < size; ++i) {
      const auto [var, coeff] = terms[start + i];
      gcd = std::gcd(gcd, std::abs(coeff.value()));
      local_vars.push_back(var);
      local_coeffs.push_back(coeff);
      const int64_t term1 = (coeff * integer_trail->LowerBound(var)).value();
      const int64_t term2 = (coeff * integer_trail->UpperBound(var)).value();
      bucket_lb += std::min(term1, term2);
      bucket_ub += std::max(term1, term2);
    }

    if (gcd == 0) continue;
    if (gcd > 1) {
      // Everything should be exactly divisible!
      for (IntegerValue& ref : local_coeffs) ref /= gcd;
      bucket_lb /= gcd;
      bucket_ub /= gcd;
    }

    const IntegerVariable bucket_sum =
        integer_trail->AddIntegerVariable(bucket_lb, bucket_ub);
    bucket_sum_vars.push_back(bucket_sum);
    bucket_sum_coeffs.push_back(IntegerValue(gcd));
    local_vars.push_back(bucket_sum);
    local_coeffs.push_back(-1);

    if (lb_required) {
      // We have sum bucket_var >= lb, so we need local_vars >= bucket_var.
      AddWeightedSumGreaterOrEqual(local_vars, local_coeffs, 0, m);
    }
    if (ub_required) {
      // Similarly, bucket_var <= ub, so we need local_vars <= bucket_var
      AddWeightedSumLowerOrEqual(local_vars, local_coeffs, 0, m);
    }
  }

  // Rewrite the constraint.
  *vars = bucket_sum_vars;
  *coeffs = bucket_sum_coeffs;
}

void LoadLinearConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();

  if (ct.linear().vars().empty()) {
    const Domain rhs = ReadDomainFromProto(ct.linear());
    if (rhs.Contains(0)) return;
    if (HasEnforcementLiteral(ct)) {
      std::vector<Literal> clause;
      for (const int ref : ct.enforcement_literal()) {
        clause.push_back(mapping->Literal(ref).Negated());
      }
      AddClauseConstraint(clause, m);
    } else {
      VLOG(1) << "Trivially UNSAT constraint: " << ct;
      m->GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
    }
    return;
  }

  if (IsPartOfProductEncoding(ct)) {
    const Literal l = mapping->Literal(ct.enforcement_literal(0));
    auto* detector = m->GetOrCreate<ProductDetector>();
    if (ct.linear().vars().size() == 1) {
      // TODO(user): Actually this should never be called since we process
      // linear1 in ExtractEncoding().
      detector->ProcessConditionalZero(l,
                                       mapping->Integer(ct.linear().vars(0)));
    } else if (ct.linear().vars().size() == 2) {
      const IntegerVariable x = mapping->Integer(ct.linear().vars(0));
      const IntegerVariable y = mapping->Integer(ct.linear().vars(1));
      detector->ProcessConditionalEquality(
          l, x,
          ct.linear().coeffs(0) == ct.linear().coeffs(1) ? NegationOf(y) : y);
    }
  }

  // TODO(user): We should probably reuse memory to avoid allocating for large
  // problems with many small constraints.
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  std::vector<IntegerVariable> vars = mapping->Integers(ct.linear().vars());
  std::vector<IntegerValue> coeffs(ct.linear().coeffs().begin(),
                                   ct.linear().coeffs().end());

  // Compute the min/max to relax the bounds if needed.
  //
  // TODO(user): Reuse ComputeLinearBounds()? but then we need another loop
  // to detect if we only have Booleans.
  IntegerValue min_sum(0);
  IntegerValue max_sum(0);
  IntegerValue max_domain_size(0);
  bool all_booleans = true;
  for (int i = 0; i < vars.size(); ++i) {
    if (all_booleans && !mapping->IsBoolean(ct.linear().vars(i))) {
      all_booleans = false;
    }
    const IntegerValue lb = integer_trail->LowerBound(vars[i]);
    const IntegerValue ub = integer_trail->UpperBound(vars[i]);
    max_domain_size = std::max(max_domain_size, ub - lb + 1);
    const IntegerValue term_a = coeffs[i] * lb;
    const IntegerValue term_b = coeffs[i] * ub;
    min_sum += std::min(term_a, term_b);
    max_sum += std::max(term_a, term_b);
  }

  // Load precedences.
  if (!HasEnforcementLiteral(ct)) {
    auto* root_level_lin2_bounds = m->GetOrCreate<RootLevelLinear2Bounds>();

    // To avoid overflow in the code below, we tighten the bounds.
    // Note that we detect and do not add trivial relations.
    int64_t rhs_min = ct.linear().domain(0);
    int64_t rhs_max = ct.linear().domain(ct.linear().domain().size() - 1);
    rhs_min = std::max(rhs_min, min_sum.value());
    rhs_max = std::min(rhs_max, max_sum.value());

    if (vars.size() == 2) {
      LinearExpression2 expr(vars[0], vars[1], coeffs[0], coeffs[1]);
      root_level_lin2_bounds->Add(expr, rhs_min, rhs_max);
    } else if (vars.size() == 3) {
      // TODO(user): This is a weaker duplication of the logic of
      // BinaryRelationsMaps, but it is useful for the transitive closure in
      // PrecedenceRelations::Build(). Replace this by getting the
      // BinaryRelationsMaps affine bounds at level zero.
      for (int i = 0; i < 3; ++i) {
        for (int j = 0; j < 3; ++j) {
          if (i == j) continue;
          const int other = 3 - i - j;  // i + j + other = 0 + 1 + 2.

          const IntegerValue coeff = coeffs[other];
          const IntegerValue other_lb =
              coeff > 0
                  ? coeff * integer_trail->LowerBound(vars[other]).value()
                  : coeff * integer_trail->UpperBound(vars[other]).value();
          const IntegerValue other_ub =
              coeff > 0
                  ? coeff * integer_trail->UpperBound(vars[other]).value()
                  : coeff * integer_trail->LowerBound(vars[other]).value();
          LinearExpression2 expr(vars[i], vars[j], coeffs[i], coeffs[j]);
          root_level_lin2_bounds->Add(expr, rhs_min - other_ub,
                                      rhs_max - other_lb);
        }
      }
    }
  }

  const SatParameters& params = *m->GetOrCreate<SatParameters>();
  const IntegerValue domain_size_limit(
      params.max_domain_size_when_encoding_eq_neq_constraints());
  if (ct.linear().vars_size() == 2 && !integer_trail->IsFixed(vars[0]) &&
      !integer_trail->IsFixed(vars[1]) &&
      max_domain_size <= domain_size_limit) {
    auto* encoder = m->GetOrCreate<IntegerEncoder>();
    if (params.boolean_encoding_level() > 0 && ConstraintIsEq(ct.linear()) &&
        ct.linear().domain(0) != min_sum && ct.linear().domain(0) != max_sum &&
        encoder->VariableIsFullyEncoded(vars[0]) &&
        encoder->VariableIsFullyEncoded(vars[1])) {
      VLOG(3) << "Load AC version of " << ct
              << ", var0 domain = " << integer_trail->LevelZeroDomain(vars[0])
              << ", var1 domain = " << integer_trail->LevelZeroDomain(vars[1]);
      return LoadEquivalenceAC(mapping->Literals(ct.enforcement_literal()),
                               IntegerValue(coeffs[0]), vars[0],
                               IntegerValue(coeffs[1]), vars[1],
                               IntegerValue(ct.linear().domain(0)), m);
    }

    int64_t single_value = 0;
    if (params.boolean_encoding_level() > 0 &&
        ConstraintIsNEq(ct.linear(), mapping, integer_trail, &single_value) &&
        single_value != min_sum && single_value != max_sum &&
        encoder->VariableIsFullyEncoded(vars[0]) &&
        encoder->VariableIsFullyEncoded(vars[1])) {
      VLOG(3) << "Load NAC version of " << ct
              << ", var0 domain = " << integer_trail->LevelZeroDomain(vars[0])
              << ", var1 domain = " << integer_trail->LevelZeroDomain(vars[1])
              << ", value = " << single_value;
      return LoadEquivalenceNeqAC(mapping->Literals(ct.enforcement_literal()),
                                  IntegerValue(coeffs[0]), vars[0],
                                  IntegerValue(coeffs[1]), vars[1],
                                  IntegerValue(single_value), m);
    }
  }

  // Note that the domain/enforcement of the main constraint does not change.
  // Same for the min/sum and max_sum. The intermediate variables are always
  // equal to the intermediate sum, independently of the enforcement.
  const bool pseudo_boolean = ct.linear().domain_size() == 2 && all_booleans;
  if (!pseudo_boolean &&
      ct.linear().vars().size() > params.linear_split_size()) {
    const auto& domain = ct.linear().domain();
    SplitAndLoadIntermediateConstraints(
        domain.size() > 2 || min_sum < domain[0],
        domain.size() > 2 || max_sum > domain[1], &vars, &coeffs, m);
  }

  if (ct.linear().domain_size() == 2) {
    const int64_t lb = ct.linear().domain(0);
    const int64_t ub = ct.linear().domain(1);
    std::vector<Literal> enforcement_literals =
        mapping->Literals(ct.enforcement_literal());
    if (all_booleans) {
      std::vector<LiteralWithCoeff> cst;
      for (int i = 0; i < vars.size(); ++i) {
        const int ref = ct.linear().vars(i);
        cst.push_back({mapping->Literal(ref), coeffs[i].value()});
      }
      m->GetOrCreate<SatSolver>()->AddLinearConstraint(
          /*use_lower_bound=*/(min_sum < lb), lb,
          /*use_upper_bound=*/(max_sum > ub), ub, &enforcement_literals, &cst);
    } else {
      if (max_sum > ub) {
        AddWeightedSumLowerOrEqual(enforcement_literals, vars, coeffs, ub, m);
      }
      if (min_sum < lb) {
        // AddWeightedSumGreaterOrEqual() allocates a vector, so we do the
        // conversion here since we already allocated one.
        for (IntegerValue& ref : coeffs) ref = -ref;
        AddWeightedSumLowerOrEqual(enforcement_literals, vars, coeffs, -lb, m);
      }
    }
    return;
  }

  // We have a linear with a complex Domain, we need to create extra Booleans.

  // For enforcement => var \in domain, we can potentially reuse the encoding
  // literal directly rather than creating new ones.
  const bool is_linear1 = vars.size() == 1 && coeffs[0] == 1;

  bool special_case = false;
  std::vector<Literal> clause;
  std::vector<Literal> for_enumeration;
  auto* encoding = m->GetOrCreate<IntegerEncoder>();
  const int domain_size = ct.linear().domain_size();
  for (int i = 0; i < domain_size; i += 2) {
    const int64_t lb = ct.linear().domain(i);
    const int64_t ub = ct.linear().domain(i + 1);

    // Skip non-reachable intervals.
    if (min_sum > ub) continue;
    if (max_sum < lb) continue;

    // Skip trivial constraint. Note that when this happens, all the intervals
    // before were non-reachable.
    if (min_sum >= lb && max_sum <= ub) return;

    if (is_linear1) {
      if (lb == ub) {
        clause.push_back(
            encoding->GetOrCreateLiteralAssociatedToEquality(vars[0], lb));
        continue;
      } else if (min_sum >= lb) {
        clause.push_back(encoding->GetOrCreateAssociatedLiteral(
            IntegerLiteral::LowerOrEqual(vars[0], ub)));
        continue;
      } else if (max_sum <= ub) {
        clause.push_back(encoding->GetOrCreateAssociatedLiteral(
            IntegerLiteral::GreaterOrEqual(vars[0], lb)));
        continue;
      }
    }

    // If there are just two terms and no enforcement, we don't need to create
    // an extra boolean as the second case can be controlled by the negation of
    // the first.
    if (ct.enforcement_literal().empty() && clause.size() == 1 &&
        i + 1 == domain_size) {
      special_case = true;
    }

    const Literal subdomain_literal(
        special_case ? clause.back().Negated()
                     : Literal(m->Add(NewBooleanVariable()), true));
    clause.push_back(subdomain_literal);
    for_enumeration.push_back(subdomain_literal);

    if (min_sum < lb) {
      AddWeightedSumGreaterOrEqual({subdomain_literal}, vars, coeffs, lb, m);
    }
    if (max_sum > ub) {
      AddWeightedSumLowerOrEqual({subdomain_literal}, vars, coeffs, ub, m);
    }
  }

  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());

  // Make sure all booleans are tight when enumerating all solutions.
  if (params.enumerate_all_solutions() && !enforcement_literals.empty()) {
    Literal linear_is_enforced;
    if (enforcement_literals.size() == 1) {
      linear_is_enforced = enforcement_literals[0];
    } else {
      linear_is_enforced = Literal(m->Add(NewBooleanVariable()), true);
      std::vector<Literal> maintain_linear_is_enforced;
      for (const Literal e_lit : enforcement_literals) {
        AddImplication(e_lit.Negated(), linear_is_enforced.Negated(), m);
        maintain_linear_is_enforced.push_back(e_lit.Negated());
      }
      maintain_linear_is_enforced.push_back(linear_is_enforced);
      AddClauseConstraint(maintain_linear_is_enforced, m);
    }
    for (const Literal lit : for_enumeration) {
      AddImplication(linear_is_enforced.Negated(), lit.Negated(), m);
      if (special_case) break;  // For the unique Boolean var to be false.
    }
  }

  if (!special_case) {
    for (const Literal e_lit : enforcement_literals) {
      clause.push_back(e_lit.Negated());
    }
    AddClauseConstraint(clause, m);
  }
}

void LoadAllDiffConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const std::vector<AffineExpression> expressions =
      mapping->Affines(ct.all_diff().exprs());
  AddAllDifferentOnBounds(enforcement_literals, expressions, m);
}

namespace {
void LoadAlwaysFalseConstraint(const ConstraintProto& ct, Model* m) {
  if (ct.enforcement_literal().empty()) {
    m->GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
  }
  ConstraintProto new_ct = ct;
  BoolArgumentProto& bool_or = *new_ct.mutable_bool_or();
  for (const int literal : ct.enforcement_literal()) {
    bool_or.add_literals(NegatedRef(literal));
  }
  LoadBoolOrConstraint(new_ct, m);
}
}  // namespace

void LoadIntProdConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const AffineExpression prod = mapping->Affine(ct.int_prod().target());
  std::vector<AffineExpression> terms;
  for (const LinearExpressionProto& expr : ct.int_prod().exprs()) {
    terms.push_back(mapping->Affine(expr));
  }
  switch (terms.size()) {
    case 0: {
      auto* integer_trail = m->GetOrCreate<IntegerTrail>();
      if (prod.IsConstant()) {
        if (prod.constant.value() != 1) {
          LoadAlwaysFalseConstraint(ct, m);
        }
      } else if (enforcement_literals.empty()) {
        if (!integer_trail->Enqueue(prod.LowerOrEqual(1)) ||
            !integer_trail->Enqueue(prod.GreaterOrEqual(1))) {
          m->GetOrCreate<SatSolver>()->NotifyThatModelIsUnsat();
        }
      } else {
        LinearConstraintBuilder builder(m, /*lb=*/1, /*ub=*/1);
        builder.AddTerm(prod, 1);
        LoadConditionalLinearConstraint(enforcement_literals, builder.Build(),
                                        m);
      }
      break;
    }
    case 1: {
      LinearConstraintBuilder builder(m, /*lb=*/0, /*ub=*/0);
      builder.AddTerm(prod, 1);
      builder.AddTerm(terms[0], -1);
      LoadConditionalLinearConstraint(enforcement_literals, builder.Build(), m);
      break;
    }
    case 2: {
      AddProductConstraint(enforcement_literals, terms[0], terms[1], prod, m);
      break;
    }
    default: {
      LOG(FATAL) << "Loading int_prod with arity > 2, should not be here.";
      break;
    }
  }
}

void LoadIntDivConstraint(const ConstraintProto& ct, Model* m) {
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const AffineExpression div = mapping->Affine(ct.int_div().target());
  const AffineExpression num = mapping->Affine(ct.int_div().exprs(0));
  const AffineExpression denom = mapping->Affine(ct.int_div().exprs(1));
  if (integer_trail->IsFixed(denom)) {
    AddFixedDivisionConstraint(enforcement_literals, num,
                               integer_trail->FixedValue(denom), div, m);
  } else {
    if (VLOG_IS_ON(1)) {
      LinearConstraintBuilder builder(m);
      if (m->GetOrCreate<ProductDecomposer>()->TryToLinearize(num, denom,
                                                              &builder)) {
        VLOG(1) << "Division " << ct << " can be linearized";
      }
    }
    AddDivisionConstraint(enforcement_literals, num, denom, div, m);
  }
}

namespace {
void LoadIntModConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* integer_trail = m->GetOrCreate<IntegerTrail>();

  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const AffineExpression target = mapping->Affine(ct.int_mod().target());
  const AffineExpression expr = mapping->Affine(ct.int_mod().exprs(0));
  const AffineExpression mod = mapping->Affine(ct.int_mod().exprs(1));
  CHECK(integer_trail->IsFixed(mod));
  const IntegerValue fixed_modulo = integer_trail->FixedValue(mod);
  AddFixedModuloConstraint(enforcement_literals, expr, fixed_modulo, target, m);
}
}  // namespace

void LoadLinMaxConstraint(const ConstraintProto& ct, Model* m) {
  if (ct.lin_max().exprs().empty()) {
    LoadAlwaysFalseConstraint(ct, m);
    return;
  }

  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const LinearExpression max = mapping->GetExprFromProto(ct.lin_max().target());
  std::vector<LinearExpression> negated_exprs;
  negated_exprs.reserve(ct.lin_max().exprs_size());
  for (int i = 0; i < ct.lin_max().exprs_size(); ++i) {
    negated_exprs.push_back(
        NegationOf(mapping->GetExprFromProto(ct.lin_max().exprs(i))));
  }
  // TODO(user): Consider replacing the min propagator by max.
  AddIsEqualToMinOf(mapping->Literals(ct.enforcement_literal()),
                    NegationOf(max), negated_exprs, m);
}

void LoadNoOverlapConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  AddDisjunctive(mapping->Literals(ct.enforcement_literal()),
                 mapping->Intervals(ct.no_overlap().intervals()), m);
}

void LoadNoOverlap2dConstraint(const ConstraintProto& ct, Model* m) {
  if (ct.no_overlap_2d().x_intervals().empty()) return;
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const std::vector<IntervalVariable> x_intervals =
      mapping->Intervals(ct.no_overlap_2d().x_intervals());
  const std::vector<IntervalVariable> y_intervals =
      mapping->Intervals(ct.no_overlap_2d().y_intervals());
  AddNonOverlappingRectangles(enforcement_literals, x_intervals, y_intervals,
                              m);
}

void LoadCumulativeConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const std::vector<IntervalVariable> intervals =
      mapping->Intervals(ct.cumulative().intervals());
  const AffineExpression capacity = mapping->Affine(ct.cumulative().capacity());
  const std::vector<AffineExpression> demands =
      mapping->Affines(ct.cumulative().demands());
  AddCumulative(enforcement_literals, intervals, demands, capacity, m);
}

void LoadReservoirConstraint(const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  auto* trivial_literals = m->GetOrCreate<TrivialLiterals>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const std::vector<AffineExpression> times =
      mapping->Affines(ct.reservoir().time_exprs());
  const std::vector<AffineExpression> level_changes =
      mapping->Affines(ct.reservoir().level_changes());
  std::vector<Literal> presences;
  const int size = ct.reservoir().time_exprs().size();
  for (int i = 0; i < size; ++i) {
    if (!ct.reservoir().active_literals().empty()) {
      presences.push_back(mapping->Literal(ct.reservoir().active_literals(i)));
    } else {
      presences.push_back(trivial_literals->TrueLiteral());
    }
  }
  AddReservoirConstraint(enforcement_literals, times, level_changes, presences,
                         ct.reservoir().min_level(), ct.reservoir().max_level(),
                         m);
}

void LoadAutomatonConstraint(const CpModelProto& model_proto,
                             const ConstraintProto& ct, Model* m) {
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const std::vector<AffineExpression> exprs =
      mapping->Affines(ct.automaton().exprs());
  AddAutomatonConstraint(enforcement_literals, exprs, model_proto,
                         ct.automaton(), m);
}

void LoadCircuitConstraint(const ConstraintProto& ct, Model* m) {
  const auto& circuit = ct.circuit();
  if (circuit.tails().empty()) return;

  std::vector<int> tails(circuit.tails().begin(), circuit.tails().end());
  std::vector<int> heads(circuit.heads().begin(), circuit.heads().end());
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  const std::vector<Literal> literals = mapping->Literals(circuit.literals());
  const int num_nodes = ReindexArcs(&tails, &heads);
  LoadSubcircuitConstraint(num_nodes, tails, heads, enforcement_literals,
                           literals, m);
}

void LoadRoutesConstraint(const ConstraintProto& ct, Model* m) {
  const auto& routes = ct.routes();
  if (routes.tails().empty()) return;

  std::vector<int> tails(routes.tails().begin(), routes.tails().end());
  std::vector<int> heads(routes.heads().begin(), routes.heads().end());
  auto* mapping = m->GetOrCreate<CpModelMapping>();
  const std::vector<Literal> enforcement_literals =
      mapping->Literals(ct.enforcement_literal());
  std::vector<Literal> literals = mapping->Literals(routes.literals());
  const int num_nodes = ReindexArcs(&tails, &heads);
  LoadSubcircuitConstraint(num_nodes, tails, heads, enforcement_literals,
                           literals, m,
                           /*multiple_subcircuit_through_zero=*/true);
}

bool LoadConstraint(const CpModelProto& model_proto, const ConstraintProto& ct,
                    Model* m) {
  switch (ct.constraint_case()) {
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      return true;
    case ConstraintProto::ConstraintCase::kBoolOr:
      LoadBoolOrConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintCase::kBoolAnd:
      LoadBoolAndConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintCase::kAtMostOne:
      LoadAtMostOneConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintCase::kExactlyOne:
      LoadExactlyOneConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintCase::kBoolXor:
      LoadBoolXorConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kLinear:
      LoadLinearConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kAllDiff:
      LoadAllDiffConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kIntProd:
      LoadIntProdConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kIntDiv:
      LoadIntDivConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kIntMod:
      LoadIntModConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kLinMax:
      LoadLinMaxConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kInterval:
      // Already dealt with.
      return true;
    case ConstraintProto::ConstraintProto::kNoOverlap:
      LoadNoOverlapConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kNoOverlap2D:
      LoadNoOverlap2dConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kCumulative:
      LoadCumulativeConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kReservoir:
      LoadReservoirConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kCircuit:
      LoadCircuitConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kRoutes:
      LoadRoutesConstraint(ct, m);
      return true;
    case ConstraintProto::ConstraintProto::kAutomaton:
      LoadAutomatonConstraint(model_proto, ct, m);
      return true;
    default:
      return false;
  }
}

}  // namespace sat
}  // namespace operations_research
