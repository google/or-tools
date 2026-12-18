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

#include "ortools/sat/presolve/cp_model_set_presolve.h"

#include <cstdint>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_constraint_presolve.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace {

CpModelProto PresolveForTest(
    const CpModelProto& initial_model, const SatParameters& extra_params,
    CpSolverStatus expected_status = CpSolverStatus::UNKNOWN) {
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> mapping;
  Model model;
  model.GetOrCreate<SolverLogger>()->EnableLogging(true);
  model.GetOrCreate<SolverLogger>()->SetLogToStdOut(true);
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_permute_variable_randomly(false);
  params->set_cp_model_probing_level(0);
  params->set_convert_intervals(false);
  params->MergeFrom(extra_params);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpModelPresolver presolver(&context, &mapping);
  EXPECT_EQ(presolver.Presolve(), expected_status);
  return presolved_model;
}

CpModelProto GetReducedDomains(const CpModelProto& initial_model) {
  const int num_vars = initial_model.variables().size();
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> mapping;
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_keep_all_feasible_solutions_in_presolve(true);
  params->set_permute_variable_randomly(false);
  params->set_cp_model_probing_level(0);
  params->set_convert_intervals(false);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpModelPresolver presolver(&context, &mapping);
  presolver.Presolve();

  mapping_model.clear_constraints();
  mapping_model.mutable_variables()->DeleteSubrange(
      num_vars, mapping_model.mutable_variables()->size() - num_vars);
  return mapping_model;
}

void ExpectInfeasibleDuringPresolve(const CpModelProto& initial_model) {
  PresolveForTest(initial_model, SatParameters(), CpSolverStatus::INFEASIBLE);
}

// Set intersections.
CpModelProto BuildSetIntersectionModel(int num_sets, int universe_size,
                                       int set_card, bool exact_intersection) {
  CpModelProto model;
  auto new_bool = [&]() {
    const int v = model.variables_size();
    auto* var = model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
    return v;
  };

  std::vector<std::vector<int>> x(num_sets, std::vector<int>(universe_size));
  for (int i = 0; i < num_sets; ++i) {
    auto* lin = model.add_constraints()->mutable_linear();
    for (int u = 0; u < universe_size; ++u) {
      x[i][u] = new_bool();
      lin->add_vars(x[i][u]);
      lin->add_coeffs(1);
    }
    lin->add_domain(set_card);
    lin->add_domain(set_card);
  }

  for (int i = 0; i < num_sets; ++i) {
    for (int j = i + 1; j < num_sets; ++j) {
      auto* inter_ct = model.add_constraints();
      auto* lits = exact_intersection
                       ? inter_ct->mutable_exactly_one()->mutable_literals()
                       : inter_ct->mutable_at_most_one()->mutable_literals();
      for (int u = 0; u < universe_size; ++u) {
        const int r = new_bool();
        lits->Add(r);

        auto* up = model.add_constraints();
        up->add_enforcement_literal(x[i][u]);
        up->add_enforcement_literal(x[j][u]);
        up->mutable_bool_and()->add_literals(r);

        auto* down1 = model.add_constraints();
        down1->add_enforcement_literal(r);
        down1->mutable_bool_and()->add_literals(x[i][u]);

        auto* down2 = model.add_constraints();
        down2->add_enforcement_literal(r);
        down2->mutable_bool_and()->add_literals(x[j][u]);
      }
    }
  }
  return model;
}

TEST(CpModelSetPresolveTest, SetIntersectionDegreeBoundUnsat) {
  // 8 sets of size 3 in universe of size 13 with pairwise intersection = 1.
  // Max sets without common element is 3^2 - 3 + 1 = 7, and max sets with
  // common element is floor((13 - 1) / (3 - 1)) = 6.
  const CpModelProto model =
      BuildSetIntersectionModel(/*num_sets=*/8, /*universe_size=*/13,
                                /*set_card=*/3, /*exact_intersection=*/true);
  ExpectInfeasibleDuringPresolve(model);
}

TEST(CpModelSetPresolveTest, SetIntersectionColumnDegreeBoundUnsat) {
  // 10 sets of size 7 in universe of size 21 with pairwise intersection <= 1.
  // Max column degree is floor((21 - 1) / (7 - 1)) = 3, so total capacity is
  // 21 * 3 = 63 < 10 * 7 = 70.
  const CpModelProto model =
      BuildSetIntersectionModel(/*num_sets=*/10, /*universe_size=*/21,
                                /*set_card=*/7, /*exact_intersection=*/false);
  ExpectInfeasibleDuringPresolve(model);
}

TEST(CpModelSetPresolveTest, SetIntersectionFeasibleFanoPlane) {
  // 7 sets of size 3 in universe of size 7 with pairwise intersection = 1
  // (the Fano plane) is feasible.
  const CpModelProto model =
      BuildSetIntersectionModel(/*num_sets=*/7, /*universe_size=*/7,
                                /*set_card=*/3, /*exact_intersection=*/true);
  SatParameters params;
  const CpSolverResponse response = SolveWithParameters(model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(CpModelSetPresolveTest,
     SetIntersectionNegatedLiteralsAndContrapositiveUnsat) {
  // Same as SetIntersectionDegreeBoundUnsat (8 sets of size 3 in universe 13),
  // but with negated variables in rows (sum (1 - y[i][u]) == 3, i.e.,
  // sum -y[i][u] == -10) and contrapositive downward implications
  // (y[i][u] => ~r).
  const int num_sets = 8;
  const int universe_size = 13;
  const int set_card = 3;
  CpModelProto model;
  auto new_bool = [&]() {
    const int v = model.variables_size();
    auto* var = model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
    return v;
  };

  std::vector<std::vector<int>> y(num_sets, std::vector<int>(universe_size));
  for (int i = 0; i < num_sets; ++i) {
    auto* lin = model.add_constraints()->mutable_linear();
    for (int u = 0; u < universe_size; ++u) {
      y[i][u] = new_bool();
      lin->add_vars(y[i][u]);
      lin->add_coeffs(-1);
    }
    lin->add_domain(set_card - universe_size);
    lin->add_domain(set_card - universe_size);
  }

  for (int i = 0; i < num_sets; ++i) {
    for (int j = i + 1; j < num_sets; ++j) {
      auto* inter_ct = model.add_constraints();
      auto* lits = inter_ct->mutable_exactly_one()->mutable_literals();
      for (int u = 0; u < universe_size; ++u) {
        const int r = new_bool();
        lits->Add(r);

        auto* up = model.add_constraints();
        up->add_enforcement_literal(NegatedRef(y[i][u]));
        up->add_enforcement_literal(NegatedRef(y[j][u]));
        up->mutable_bool_and()->add_literals(r);

        auto* down1 = model.add_constraints();
        down1->add_enforcement_literal(y[i][u]);
        down1->mutable_bool_and()->add_literals(NegatedRef(r));

        auto* down2 = model.add_constraints();
        down2->add_enforcement_literal(y[j][u]);
        down2->mutable_bool_and()->add_literals(NegatedRef(r));
      }
    }
  }
  ExpectInfeasibleDuringPresolve(model);
}

TEST(CpModelSetPresolveTest, SetIntersectionLinearBoundJohnsonUnsat) {
  // 5 sets of size 4 in universe of size 6 with pairwise intersection <= 2.
  // Recursive Johnson bound gives max_col_degree = 3, and 5 * 4 = 20 > 6 * 3.
  const int num_sets = 5;
  const int universe_size = 6;
  const int set_card = 4;
  const int max_inter = 2;
  CpModelProto model;
  auto new_bool = [&]() {
    const int v = model.variables_size();
    auto* var = model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
    return v;
  };

  std::vector<std::vector<int>> x(num_sets, std::vector<int>(universe_size));
  for (int i = 0; i < num_sets; ++i) {
    auto* lin = model.add_constraints()->mutable_linear();
    for (int u = 0; u < universe_size; ++u) {
      x[i][u] = new_bool();
      lin->add_vars(x[i][u]);
      lin->add_coeffs(1);
    }
    lin->add_domain(set_card);
    lin->add_domain(set_card);
  }

  for (int i = 0; i < num_sets; ++i) {
    for (int j = i + 1; j < num_sets; ++j) {
      auto* lin = model.add_constraints()->mutable_linear();
      for (int u = 0; u < universe_size; ++u) {
        const int r = new_bool();
        lin->add_vars(r);
        lin->add_coeffs(1);

        auto* up = model.add_constraints();
        up->add_enforcement_literal(x[i][u]);
        up->add_enforcement_literal(x[j][u]);
        up->mutable_bool_and()->add_literals(r);

        auto* down1 = model.add_constraints();
        down1->add_enforcement_literal(r);
        down1->mutable_bool_and()->add_literals(x[i][u]);

        auto* down2 = model.add_constraints();
        down2->add_enforcement_literal(r);
        down2->mutable_bool_and()->add_literals(x[j][u]);
      }
      lin->add_domain(0);
      lin->add_domain(max_inter);
    }
  }
  ExpectInfeasibleDuringPresolve(model);
}

TEST(CpModelSetPresolveTest,
     SetIntersectionBoolAndExceedsRowBoundAndColumnChain) {
  // 7 sets of size 3 in universe of size 7 with pairwise intersection <= 1
  // (Fano plane: max_col_degree = 3, col_lb = 3).
  // Add empty_suffix[s] => (~x[s][0] & ... & ~x[s][4]) (5 negated literals >
  // 7 - 3 = 4 max false literals in row s), and (~empty_suffix[s] & x[s+1][0])
  // => x[s][0]. Fixing empty_suffix[s] = false enables the column 0 chain
  // x[0][0] >= x[1][0] >= ... >= x[6][0], which with col_lb = ub = 3 fixes
  // x[0..2][0] = 1 and x[3..6][0] = 0.
  const int num_sets = 7;
  const int universe_size = 7;
  const int set_card = 3;
  CpModelProto model =
      BuildSetIntersectionModel(num_sets, universe_size, set_card,
                                /*exact_intersection=*/false);
  auto new_bool = [&]() {
    const int v = model.variables_size();
    auto* var = model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
    return v;
  };

  for (int s = 0; s < num_sets; ++s) {
    const int empty_suffix = new_bool();
    auto* suffix_ct = model.add_constraints();
    suffix_ct->add_enforcement_literal(empty_suffix);
    for (int u = 0; u < 5; ++u) {
      suffix_ct->mutable_bool_and()->add_literals(
          NegatedRef(s * universe_size + u));
    }
    if (s + 1 < num_sets) {
      auto* chain_ct = model.add_constraints();
      chain_ct->add_enforcement_literal(NegatedRef(empty_suffix));
      chain_ct->add_enforcement_literal((s + 1) * universe_size);
      chain_ct->mutable_bool_and()->add_literals(s * universe_size);
    }
  }

  const CpModelProto reduced = GetReducedDomains(model);
  for (int s = 0; s < 3; ++s) {
    EXPECT_EQ(reduced.variables(s * universe_size).domain(0), 1);
    EXPECT_EQ(reduced.variables(s * universe_size).domain(1), 1);
  }
  for (int s = 3; s < num_sets; ++s) {
    EXPECT_EQ(reduced.variables(s * universe_size).domain(0), 0);
    EXPECT_EQ(reduced.variables(s * universe_size).domain(1), 0);
  }
}

TEST(CpModelSetPresolveTest,
     PairwiseDisjointSetsAndConflictingIntersectionUnsat) {
  auto build_pair_model = [](int universe_size, int card_a, int card_b,
                             bool require_nonempty_intersection) {
    CpModelProto model;
    auto new_bool = [&]() {
      const int v = model.variables_size();
      FillDomainInProto(Domain(0, 1), model.add_variables());
      return v;
    };
    std::vector<int> a(universe_size), b(universe_size);
    LinearConstraintProto* row_a = model.add_constraints()->mutable_linear();
    LinearConstraintProto* row_b = model.add_constraints()->mutable_linear();
    for (int u = 0; u < universe_size; ++u) {
      a[u] = new_bool();
      b[u] = new_bool();
      row_a->add_vars(a[u]);
      row_a->add_coeffs(1);
      row_b->add_vars(b[u]);
      row_b->add_coeffs(1);
      ConstraintProto* mutex = model.add_constraints();
      mutex->add_enforcement_literal(a[u]);
      mutex->mutable_bool_and()->add_literals(NegatedRef(b[u]));
    }
    row_a->add_domain(card_a);
    row_a->add_domain(card_a);
    row_b->add_domain(card_b);
    row_b->add_domain(card_b);

    if (require_nonempty_intersection) {
      ConstraintProto* exo = model.add_constraints();
      for (int u = 0; u < universe_size; ++u) {
        const int r = new_bool();
        exo->mutable_exactly_one()->add_literals(r);
        ConstraintProto* up = model.add_constraints();
        up->add_enforcement_literal(a[u]);
        up->add_enforcement_literal(b[u]);
        up->mutable_bool_and()->add_literals(r);
        ConstraintProto* d1 = model.add_constraints();
        d1->add_enforcement_literal(r);
        d1->mutable_bool_and()->add_literals(a[u]);
        ConstraintProto* d2 = model.add_constraints();
        d2->add_enforcement_literal(r);
        d2->mutable_bool_and()->add_literals(b[u]);
      }
    }
    return model;
  };

  // Two disjoint sets of size 3 in a universe of size 5: 3 + 3 = 6 > 5.
  ExpectInfeasibleDuringPresolve(build_pair_model(5, 3, 3, false));
  // Two disjoint sets of size 2 in a universe of size 5 with |A cap B| == 1.
  ExpectInfeasibleDuringPresolve(build_pair_model(5, 2, 2, true));
}

TEST(CpModelSetPresolveTest, BoolAndExceedingRowCardinalityBoundFixesEnfFalse) {
  CpModelProto model;
  for (int i = 0; i < 5; ++i) {
    FillDomainInProto(Domain(0, 1), model.add_variables());
  }
  LinearConstraintProto* row = model.add_constraints()->mutable_linear();
  for (int i = 0; i < 4; ++i) {
    row->add_vars(i);
    row->add_coeffs(1);
  }
  row->add_domain(0);
  row->add_domain(2);

  // var 4 => x_0 /\ x_1 /\ x_2 (3 literals > ub = 2).
  ConstraintProto* imp = model.add_constraints();
  imp->add_enforcement_literal(4);
  for (int i = 0; i < 3; ++i) {
    imp->mutable_bool_and()->add_literals(i);
  }
  model.add_constraints()->mutable_dummy_constraint()->add_vars(4);

  const CpModelProto reduced = GetReducedDomains(model);
  EXPECT_EQ(ReadDomainFromProto(reduced.variables(4)), Domain(0));
}

TEST(CpModelSetPresolveTest,
     DisjointSetsCliqueDetectsPigeonholeUnsatAndExactPartition) {
  auto build_disjoint_sets_model = [](int num_sets, int universe_size,
                                      int set_card) {
    CpModelProto model;
    std::vector<std::vector<int>> x(num_sets, std::vector<int>(universe_size));
    for (int i = 0; i < num_sets; ++i) {
      LinearConstraintProto* row = model.add_constraints()->mutable_linear();
      for (int u = 0; u < universe_size; ++u) {
        x[i][u] = model.variables_size();
        FillDomainInProto(Domain(0, 1), model.add_variables());
        row->add_vars(x[i][u]);
        row->add_coeffs(1);
      }
      row->add_domain(set_card);
      row->add_domain(set_card);
    }
    for (int i = 0; i < num_sets; ++i) {
      for (int j = i + 1; j < num_sets; ++j) {
        for (int u = 0; u < universe_size; ++u) {
          ConstraintProto* ct = model.add_constraints();
          ct->add_enforcement_literal(x[i][u]);
          ct->mutable_bool_and()->add_literals(NegatedRef(x[j][u]));
        }
      }
    }
    return std::make_pair(std::move(model), std::move(x));
  };

  // 4 pairwise disjoint sets of size 2 in universe of size 7: 4 * 2 = 8 > 7.
  auto [unsat_model, unused_x] = build_disjoint_sets_model(4, 7, 2);
  ExpectInfeasibleDuringPresolve(unsat_model);

  // 3 pairwise disjoint sets of size 2 in universe of size 6 partition the
  // universe (`col_lb = max_col_degree = 1` on every column), so
  // `w => ~x[i][0]` for all i fixes `w = 0` even with probing disabled (which
  // GetReducedDomains sets by default).
  auto [partition_model, x] = build_disjoint_sets_model(3, 6, 2);
  const int w = partition_model.variables_size();
  FillDomainInProto(Domain(0, 1), partition_model.add_variables());
  ConstraintProto* forbid_col0 = partition_model.add_constraints();
  forbid_col0->add_enforcement_literal(w);
  for (int i = 0; i < 3; ++i) {
    forbid_col0->mutable_bool_and()->add_literals(NegatedRef(x[i][0]));
  }
  partition_model.add_constraints()->mutable_dummy_constraint()->add_vars(w);

  const CpModelProto reduced = GetReducedDomains(partition_model);
  EXPECT_EQ(ReadDomainFromProto(reduced.variables(w)), Domain(0));
}

TEST(CpModelSetPresolveTest, DirectProcessSetIntersections) {
  CpModelProto model_proto =
      BuildSetIntersectionModel(/*num_sets=*/8, /*universe_size=*/13,
                                /*set_card=*/3, /*exact_intersection=*/true);
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  CpConstraintPresolver constraint_presolver(&context);

  EXPECT_EQ(ProcessSetIntersections(&context, &constraint_presolver), kUnsat);
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
}

TEST(CpModelSetPresolveTest, DirectEmptyModelIsNoOp) {
  CpModelProto empty_proto;
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &empty_proto, &mapping_model);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);

  CpConstraintPresolver constraint_presolver(&context);
  EXPECT_EQ(ProcessSetIntersections(&context, &constraint_presolver), kOk);
  EXPECT_EQ(context.NumConstraints(), 0);
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
}

TEST(CpModelSetPresolveTest,
     DirectValidLargeOffsetsAndUncanonicalizedDuplicatesAreSafe) {
  CpModelProto model_proto;
  auto new_bool = [&]() {
    const int v = model_proto.variables_size();
    FillDomainInProto(Domain(0, 1), model_proto.add_variables());
    return v;
  };
  const int x0 = new_bool();
  const int x1 = new_bool();
  const int y0 = new_bool();
  const int y1 = new_bool();

  // Cancelling large fixed variables (-3 * 1e15 + 3 * 1e15 == 0) within valid
  // CP-SAT overflow bounds (partial sums in [-kint64max / 2, kint64max / 2]).
  constexpr int64_t kLarge = int64_t{1000000000000000};
  std::vector<int> pos_fixed, neg_fixed;
  for (int i = 0; i < 3; ++i) {
    pos_fixed.push_back(model_proto.variables_size());
    FillDomainInProto(Domain(kLarge), model_proto.add_variables());
  }
  for (int i = 0; i < 3; ++i) {
    neg_fixed.push_back(model_proto.variables_size());
    FillDomainInProto(Domain(kLarge), model_proto.add_variables());
  }
  {
    LinearConstraintProto* lin =
        model_proto.add_constraints()->mutable_linear();
    for (const int v : neg_fixed) {
      lin->add_vars(v);
      lin->add_coeffs(-1);
    }
    for (const int v : pos_fixed) {
      lin->add_vars(v);
      lin->add_coeffs(1);
    }
    lin->add_vars(x0);
    lin->add_coeffs(1);
    lin->add_vars(x1);
    lin->add_coeffs(1);
    lin->add_domain(1);
    lin->add_domain(1);
  }
  {
    LinearConstraintProto* lin =
        model_proto.add_constraints()->mutable_linear();
    lin->add_vars(y0);
    lin->add_coeffs(1);
    lin->add_vars(y1);
    lin->add_coeffs(1);
    lin->add_domain(1);
    lin->add_domain(1);
  }

  // Uncanonicalized linear constraint with duplicate variable `x0` and
  // `at_most_one` with complementary literals `x0, ~x0`.
  {
    LinearConstraintProto* dup_lin =
        model_proto.add_constraints()->mutable_linear();
    dup_lin->add_vars(x0);
    dup_lin->add_coeffs(1);
    dup_lin->add_vars(x0);
    dup_lin->add_coeffs(1);
    dup_lin->add_domain(0);
    dup_lin->add_domain(2);
  }
  {
    ConstraintProto* dup_amo = model_proto.add_constraints();
    dup_amo->mutable_at_most_one()->add_literals(x0);
    dup_amo->mutable_at_most_one()->add_literals(NegatedRef(x0));
  }

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  // Clear initial modified_domains so ProcessSetIntersections scans the raw,
  // uncanonicalized constraints directly without running PresolveLinear first.
  context.ResetModifiedDomains();
  CpConstraintPresolver constraint_presolver(&context);

  EXPECT_EQ(ProcessSetIntersections(&context, &constraint_presolver), kOk);
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
}

TEST(SetPresolveTest, DuplicateBoolAndLiteralsDoNotFalsifyEnforcement) {
  CpModelProto model_proto;
  auto add_bool = [&]() {
    const int idx = model_proto.variables_size();
    IntegerVariableProto* var = model_proto.add_variables();
    var->add_domain(0);
    var->add_domain(1);
    return idx;
  };
  const int x0 = add_bool();
  const int x1 = add_bool();
  const int x2 = add_bool();
  const int enf = add_bool();

  // Row: x0 + x1 + x2 <= 2.
  {
    LinearConstraintProto* lin =
        model_proto.add_constraints()->mutable_linear();
    lin->add_vars(x0);
    lin->add_coeffs(1);
    lin->add_vars(x1);
    lin->add_coeffs(1);
    lin->add_vars(x2);
    lin->add_coeffs(1);
    lin->add_domain(0);
    lin->add_domain(2);
  }
  // Uncanonicalized bool_and: enf => x0 /\ x0 /\ x0.
  // Contains only 1 distinct literal (<= 2), so enf must NOT be fixed to false.
  {
    ConstraintProto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(enf);
    ct->mutable_bool_and()->add_literals(x0);
    ct->mutable_bool_and()->add_literals(x0);
    ct->mutable_bool_and()->add_literals(x0);
  }

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.ResetModifiedDomains();
  CpConstraintPresolver constraint_presolver(&context);

  EXPECT_EQ(ProcessSetIntersections(&context, &constraint_presolver), kOk);
  EXPECT_FALSE(context.IsFixed(enf));
}

TEST(CpModelSetPresolveTest,
     OverlappingSizeTwoCliquesWithAffineRelationsDoNotCrash) {
  // Three sets X_0, X_1, X_2 over V = 2 elements, each with card(X_i) = 1.
  // X_0 is disjoint from X_1 and from X_2, forming two overlapping size-2
  // cliques (X_0, X_1) and (X_0, X_2) in the same connected component.
  // Clique 1 adds `x_{0,u} + x_{1,u} = 1` (creating affine relations via
  // PresolveOneConstraint) before Clique 2 runs on X_0 in the same pass.
  CpModelProto model_proto;
  auto new_bool = [&]() {
    const int v = model_proto.variables_size();
    FillDomainInProto(Domain(0, 1), model_proto.add_variables());
    return v;
  };
  int x[3][2];
  for (int i = 0; i < 3; ++i) {
    for (int u = 0; u < 2; ++u) x[i][u] = new_bool();
    LinearConstraintProto* lin =
        model_proto.add_constraints()->mutable_linear();
    lin->add_vars(x[i][0]);
    lin->add_coeffs(1);
    lin->add_vars(x[i][1]);
    lin->add_coeffs(1);
    lin->add_domain(1);
    lin->add_domain(1);
  }
  auto add_mutex = [&](int a, int b) {
    ConstraintProto* ct = model_proto.add_constraints();
    ct->add_enforcement_literal(a);
    ct->mutable_bool_and()->add_literals(NegatedRef(b));
  };
  for (int u = 0; u < 2; ++u) {
    add_mutex(x[0][u], x[1][u]);
    add_mutex(x[0][u], x[2][u]);
  }

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &model_proto, &mapping_model);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.ResetModifiedDomains();
  CpConstraintPresolver constraint_presolver(&context);

  EXPECT_EQ(ProcessSetIntersections(&context, &constraint_presolver), kOk);
  EXPECT_TRUE(context.ConstraintVariableUsageIsConsistent());
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
