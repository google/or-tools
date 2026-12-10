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

#include "ortools/sat/cp_model_symmetries.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "gtest/gtest.h"
#include "ortools/algorithms/sparse_permutation.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;

const char kBaseModel[] = R"pb(
  variables {
    name: 'x'
    domain: [ -5, 5 ]
  }
  variables {
    name: 'y'
    domain: [ 0, 10 ]
  }
  variables {
    name: 'z'
    domain: [ 0, 10 ]
  }
  constraints {
    linear {
      domain: [ 0, 10 ]
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 2, 2 ]
    }
  }
  constraints {
    linear {
      domain: [ 2, 12 ]
      vars: [ 0, 1, 2 ]
      coeffs: [ 3, 2, 2 ]
    }
  }
)pb";

TEST(FindCpModelSymmetries, FindsSymmetry) {
  const CpModelProto model = ParseTestProto(kBaseModel);

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  SolverLogger logger;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(1 2)");
}

TEST(FindCpModelSymmetries, NoSymmetryIfDifferentVariableBounds) {
  CpModelProto model = ParseTestProto(kBaseModel);
  model.mutable_variables(1)->set_domain(1, 20);

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  SolverLogger logger;

  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 0);
}

TEST(FindCpModelSymmetries, NoSymmetryIfDifferentConstraintCoefficients) {
  CpModelProto model = ParseTestProto(kBaseModel);
  model.mutable_constraints(1)->mutable_linear()->set_coeffs(1, 1);
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 0);
}

TEST(FindCpModelSymmetries, NoSymmetryIfDifferentObjectiveCoefficients) {
  CpModelProto model = ParseTestProto(kBaseModel);
  model.mutable_objective()->add_vars(1);
  model.mutable_objective()->add_coeffs(1);
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 0);
}

const char kConstraintSymmetryModel[] = R"pb(
  variables {
    name: 'x'
    domain: [ -5, 5 ]
  }
  variables {
    name: 'y'
    domain: [ 0, 10 ]
  }
  variables {
    name: 'z'
    domain: [ 0, 10 ]
  }
  constraints {
    linear {
      domain: [ 0, 10 ]
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 2, 3 ]
    }
  }
  constraints {
    linear {
      domain: [ 0, 10 ]
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 3, 2 ]
    }
  }
)pb";

TEST(FindCpModelSymmetries, FindsSymmetryIfSameConstraintBounds) {
  CpModelProto model = ParseTestProto(kConstraintSymmetryModel);
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(1 2)");

  // Make sure that if the constraint bounds are different, the symmetry is
  // broken.
  model.mutable_constraints(1)->mutable_linear()->set_domain(1, 20);
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 0);
}

TEST(FindCpModelSymmetries,
     NoSymmetryIfDifferentConstraintEnforcementLiterals) {
  CpModelProto model = ParseTestProto(kConstraintSymmetryModel);
  model.mutable_constraints(0)->add_enforcement_literal(0);
  model.mutable_constraints(1)->add_enforcement_literal(1);
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 0);
}

TEST(FindCpModelSymmetries, FindsSymmetryIfSameConstraintEnforcementLiterals) {
  CpModelProto model = ParseTestProto(kConstraintSymmetryModel);
  model.mutable_constraints(0)->add_enforcement_literal(0);
  model.mutable_constraints(1)->add_enforcement_literal(0);
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(1 2)");
}

TEST(FindCpModelSymmetries,
     FindsSymmetryIfSameNegativeConstraintEnforcementLiterals) {
  CpModelProto model = ParseTestProto(kConstraintSymmetryModel);
  model.mutable_constraints(0)->add_enforcement_literal(-1);
  model.mutable_constraints(1)->add_enforcement_literal(-1);
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(1 2)");
}

TEST(FindCpModelSymmetries, LinMaxConstraint) {
  CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1, coeffs: 2 }
        exprs { vars: 2, coeffs: 2 }
        exprs { vars: 3, coeffs: 3 }
      }
    }
  )pb");
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(1 2)");
}

TEST(FindCpModelSymmetries, CanMapLinearToItsNegation) {
  CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 2, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 1 ]
        coeffs: [ 1, -2 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  SolverLogger logger;

  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 1) (2 3)");
}

TEST(FindCpModelSymmetries, UnsupportedConstraintTypeReturnsNoGenerators) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBaseModel, R"pb(
    constraints { table {} }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 0);
}

// We ignore variables that do not appear in any constraint.
TEST(FindCpModelSymmetries, FindsSymmetryIfNoConstraints) {
  CpModelProto model = ParseTestProto(R"pb(
    variables {
      name: 'x'
      domain: [ 0, 10 ]
    }
    variables {
      name: 'y'
      domain: [ -5, 5 ]
    }
    variables {
      name: 'z'
      domain: [ 0, 10 ]
    }
  )pb");

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);
  ASSERT_EQ(generators.size(), 0);
}

TEST(FindCpModelSymmetries, NoSymmetryIfDuplicateConstraints) {
  CpModelProto model = ParseTestProto(R"pb(
    variables {
      name: 'x'
      domain: [ -5, 5 ]
    }
    variables {
      name: 'y'
      domain: [ 0, 10 ]
    }
    variables {
      name: 'z'
      domain: [ -5, 10 ]
    }
    constraints {
      linear {
        domain: [ 0, 10 ]
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
      }
    }
    constraints {
      linear {
        domain: [ 0, 10 ]
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
      }
    }
  )pb");

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 0);
}

// a => not(b)
// not(a) => c >= 4
// not(b) => d >= 4
TEST(FindCpModelSymmetries, ImplicationTestThatUsedToFail) {
  CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 0
      bool_and { literals: [ -2 ] }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 4, 10 ]
      }
    }
    constraints {
      enforcement_literal: -2
      linear {
        vars: [ 3 ]
        coeffs: [ 1 ]
        domain: [ 4, 10 ]
      }
    }
  )pb");

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 1) (2 3)");
}

TEST(DetectAndAddSymmetryToProto, BasicTest) {
  // A model with one (0, 1) (2, 3) symmetry.
  CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 0
      bool_and { literals: [ -2 ] }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 4, 10 ]
      }
    }
    constraints {
      enforcement_literal: -2
      linear {
        vars: [ 3 ]
        coeffs: [ 1 ]
        domain: [ 4, 10 ]
      }
    }
  )pb");

  SolverLogger logger;
  SatParameters params;
  params.set_log_search_progress(true);
  TimeLimit time_limit;
  DetectAndAddSymmetryToProto(params, cp_model, cp_model.mutable_symmetry(),
                              &logger, &time_limit);

  // TODO(user): canonicalize the order in each cycle?
  const SymmetryProto expected = ParseTestProto(R"pb(
    permutations {
      support: [ 1, 0, 3, 2 ]
      cycle_sizes: [ 2, 2 ]
    }
  )pb");

  EXPECT_THAT(cp_model.symmetry(), testing::EqualsProto(expected));
}

const char kBooleanModel[] = R"pb(
  variables {
    name: 'x'
    domain: [ 0, 1 ]
  }
  variables {
    name: 'y'
    domain: [ 0, 1 ]
  }
  variables {
    name: 'z'
    domain: [ 0, 1 ]
  }
)pb";

TEST(FindCpModelSymmetries, FindsSymmetryInBoolOr) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints { bool_or { literals: [ 0, 1 ] } }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 1)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInNegatedBoolOr) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints { bool_or { literals: [ -1, -3 ] } }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 2)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInBoolOrWithEnforcementLiteral) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints {
      enforcement_literal: 1
      bool_or { literals: [ 0, 2 ] }
    }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 2)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInBoolXor) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints { bool_xor { literals: [ 0, 2 ] } }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 2)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInNegatedBoolXor) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints { bool_or { literals: [ -2, -3 ] } }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(1 2)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInBoolXorWithEnforcementLiteral) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints {
      enforcement_literal: 0
      bool_xor { literals: [ 1, 2 ] }
    }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(1 2)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInBoolAnd) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints {
      enforcement_literal: 1
      bool_and { literals: [ 0, 2 ] }
    }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 2)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInNegatedBoolAnd) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints {
      enforcement_literal: 2
      bool_and { literals: [ -1, -2 ] }
    }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 1)");
}

TEST(FindCpModelSymmetries, FindsSymmetryInBoolAndWithEnforcementLiteral) {
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints {
      enforcement_literal: 2
      bool_and { literals: [ 0, 1 ] }
    }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 1)");
}

TEST(FindCpModelSymmetries,
     FindsSymmetryInBoolOrsAndBoolAndWithEnforcementLiteral) {
  // The two BoolOrs and the BoolAnd are equivalent, so this should find a
  // symmetry between literals 0 and 1.
  CpModelProto model = ParseTestProto(absl::StrCat(kBooleanModel, R"pb(
    constraints { bool_or { literals: [ 2, 1 ] } }
    constraints { bool_or { literals: [ 0, 2 ] } }
    constraints {
      enforcement_literal: -3
      bool_and { literals: [ 0, 1 ] }
    }
  )pb"));

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 1)");
}

TEST(FindCpModelSymmetries, BasicSchedulingCase) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # start 1
    variables { domain: [ 0, 10 ] }  # start 2
    variables { domain: [ 0, 10 ] }  # start 3
    constraints {
      interval {
        start { vars: 0 coeffs: 1 offset: 0 }
        size { offset: 4 }
        end { vars: 0 coeffs: 1 offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 offset: 0 }
        size { offset: 5 }
        end { vars: 1 coeffs: 1 offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 offset: 0 }
        size { offset: 4 }
        end { vars: 2 coeffs: 1 offset: 4 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  // The two intervals with the same size can be swapped.
  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 2)");
}

// Assigning n items to b identical bins is an example of an orbitope since the
// bins can be freely permuted.
TEST(FindCpModelSymmetries, BinPacking) {
  constexpr int num_items = 10;
  constexpr int num_bins = 7;
  CpModelProto proto;

  // One Boolean per possible assignment.
  int item_to_bin[num_items][num_bins];
  for (int i = 0; i < num_items; ++i) {
    for (int b = 0; b < num_bins; ++b) {
      item_to_bin[i][b] = proto.variables().size();
      auto* var = proto.add_variables();
      var->add_domain(0);
      var->add_domain(1);
    }
  }

  // At most one per row.
  for (int i = 0; i < num_items; ++i) {
    auto* amo = proto.add_constraints()->mutable_at_most_one();
    for (int b = 0; b < num_bins; ++b) {
      amo->add_literals(item_to_bin[i][b]);
    }
  }

  // Simple capacity constraint.
  for (int b = 0; b < num_bins; ++b) {
    auto* linear = proto.add_constraints()->mutable_linear();
    for (int i = 0; i < num_items; ++i) {
      linear->add_vars(item_to_bin[i][b]);
      linear->add_coeffs(i + 1);
    }
    linear->add_domain(0);
    linear->add_domain(10);  // <= 10.
  }

  Model model;
  model.GetOrCreate<SolverLogger>()->EnableLogging(true);
  model.GetOrCreate<SolverLogger>()->SetLogToStdOut(true);
  PresolveContext context(&model, &proto, nullptr);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.ReadObjectiveFromProto();
  EXPECT_EQ(DetectAndExploitSymmetriesInPresolve(&context), kOk);
  context.LogInfo();

  // We have a 10 x 7 orbitope.
  // Note that here we do not do propagation, just fixing to zero according
  // to the orbitope and the at most ones. We should fix 6 on the first row,
  // and one fewer per row after that.
  for (int i = 0; i < num_items; ++i) {
    int num_fixed = 0;
    for (int b = 0; b < num_bins; ++b) {
      if (context.IsFixed(item_to_bin[i][b])) ++num_fixed;
    }
    CHECK_EQ(num_fixed, std::max(0, 6 - i)) << i;
  }
}

const char kBaseReservoirModel[] = R"pb(
  variables {
    name: 't0'
    domain: [ 0, 10 ]
  }
  variables {
    name: 't1'
    domain: [ 0, 10 ]
  }
  variables {
    name: 'act0'
    domain: [ 0, 1 ]
  }
  variables {
    name: 'act1'
    domain: [ 0, 1 ]
  }
  variables {
    name: 't2'
    domain: [ 0, 10 ]
  }
  variables {
    name: 't3'
    domain: [ 0, 10 ]
  }
  variables {
    name: 'act2'
    domain: [ 0, 1 ]
  }
  variables {
    name: 'act3'
    domain: [ 0, 1 ]
  }
  constraints {
    reservoir {
      min_level: 0
      max_level: 10
      time_exprs {
        vars: [ 0 ]
        coeffs: [ 1 ]
        offset: 0
      }
      time_exprs {
        vars: [ 1 ]
        coeffs: [ 1 ]
        offset: 0
      }
      level_changes { offset: 5 }
      level_changes { offset: 5 }
      active_literals: [ 2, 3 ]
    }
  }
  constraints {
    reservoir {
      min_level: 0
      max_level: 10
      time_exprs {
        vars: [ 4 ]
        coeffs: [ 1 ]
        offset: 0
      }
      time_exprs {
        vars: [ 5 ]
        coeffs: [ 1 ]
        offset: 0
      }
      level_changes { offset: 5 }
      level_changes { offset: 5 }
      active_literals: [ 6, 7 ]
    }
  }
)pb";

TEST(FindCpModelSymmetries, FindsSymmetryInReservoir) {
  CpModelProto model = ParseTestProto(kBaseReservoirModel);
  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  std::vector<std::string> generator_strs;
  for (const auto& gen : generators) {
    generator_strs.push_back(gen->DebugString());
  }
  EXPECT_THAT(generator_strs, testing::UnorderedElementsAre(
                                  "(4 5) (6 7)", "(0 4) (1 5) (2 6) (3 7)"));
}

TEST(FindCpModelSymmetries, ReservoirAsymmetricReservoirs) {
  CpModelProto model = ParseTestProto(kBaseReservoirModel);
  model.mutable_constraints(0)->mutable_reservoir()->set_max_level(8);

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  std::vector<std::string> generator_strs;
  for (const auto& gen : generators) {
    generator_strs.push_back(gen->DebugString());
  }
  EXPECT_THAT(generator_strs,
              testing::UnorderedElementsAre("(0 1) (2 3)", "(4 5) (6 7)"));
}

TEST(FindCpModelSymmetries, ReservoirActiveVariableAsymmetry) {
  CpModelProto model = ParseTestProto(kBaseReservoirModel);
  model.mutable_variables(2)->clear_domain();
  model.mutable_variables(2)->add_domain(1);
  model.mutable_variables(2)->add_domain(1);

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  std::vector<std::string> generator_strs;
  for (const auto& gen : generators) {
    generator_strs.push_back(gen->DebugString());
  }
  EXPECT_THAT(generator_strs, testing::UnorderedElementsAre("(4 5) (6 7)"));
}

TEST(FindCpModelSymmetries, ReservoirTimeVariableAsymmetry) {
  CpModelProto model = ParseTestProto(kBaseReservoirModel);
  model.mutable_variables(0)->clear_domain();
  model.mutable_variables(0)->add_domain(0);
  model.mutable_variables(0)->add_domain(8);

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  std::vector<std::string> generator_strs;
  for (const auto& gen : generators) {
    generator_strs.push_back(gen->DebugString());
  }
  EXPECT_THAT(generator_strs, testing::UnorderedElementsAre("(4 5) (6 7)"));
}

TEST(FindCpModelSymmetries, ReservoirLevelChangeAsymmetry) {
  CpModelProto model = ParseTestProto(kBaseReservoirModel);
  model.mutable_constraints(0)
      ->mutable_reservoir()
      ->mutable_level_changes(0)
      ->set_offset(4);

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  std::vector<std::string> generator_strs;
  for (const auto& gen : generators) {
    generator_strs.push_back(gen->DebugString());
  }
  EXPECT_THAT(generator_strs, testing::UnorderedElementsAre("(4 5) (6 7)"));
}

TEST(FindCpModelSymmetries, RoutesSymmetricNonDepotNodesAndNotDepot) {
  // Complete directed graph on 3 nodes {0, 1, 2} with self-loops on {1, 2}:
  // - var 0: 0 -> 1
  // - var 1: 1 -> 2
  // - var 2: 2 -> 0
  // - var 3: 0 -> 2
  // - var 4: 2 -> 1
  // - var 5: 1 -> 0
  // - var 6: 1 -> 1
  // - var 7: 2 -> 2
  // Node 0 is the depot and cannot be permuted with nodes 1 or 2. Only nodes 1
  // and 2 can be swapped, mapping (0 <-> 3)(1 <-> 4)(2 <-> 5)(6 <-> 7).
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      routes {
        tails: [ 0, 1, 2, 0, 2, 1, 1, 2 ]
        heads: [ 1, 2, 0, 2, 1, 0, 1, 2 ]
        literals: [ 0, 1, 2, 3, 4, 5, 6, 7 ]
      }
    }
  )pb");

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 3) (1 4) (2 5) (6 7)");
}

TEST(FindCpModelSymmetries, RoutesDirectedCycleHasNoSymmetry) {
  // Single directed cycle 0 -> 1 -> 2 -> 0:
  // In a circuit constraint, (0 1 2) would be a rotational symmetry, but in a
  // routes constraint, node 0 is fixed as the depot and arc direction prevents
  // swapping nodes 1 and 2.
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      routes {
        tails: [ 0, 1, 2 ]
        heads: [ 1, 2, 0 ]
        literals: [ 0, 1, 2 ]
      }
    }
  )pb");

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  EXPECT_TRUE(generators.empty());
}

TEST(FindCpModelSymmetries, RoutesWithEnforcementLiteral) {
  CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 4
      routes {
        tails: [ 0, 1 ]
        heads: [ 1, 0 ]
        literals: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: 5
      routes {
        tails: [ 0, 1 ]
        heads: [ 1, 0 ]
        literals: [ 2, 3 ]
      }
    }
  )pb");

  SolverLogger logger;
  std::vector<std::unique_ptr<SparsePermutation>> generators;
  TimeLimit time_limit;
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);

  ASSERT_EQ(generators.size(), 1);
  EXPECT_EQ(generators[0]->DebugString(), "(0 2) (1 3) (4 5)");

  // Fixing one of the enforcement literals breaks the symmetry between the two
  // routes constraints.
  model.mutable_variables(4)->set_domain(0, 1);
  FindCpModelSymmetries({}, model, &generators, &logger, &time_limit);
  EXPECT_TRUE(generators.empty());
}

TEST(DetectAndExploitSymmetriesInPresolveTest,
     SkipsUnusedNonRepresentativeAffineVariables) {
  // 3 symmetric columns j in {0, 1, 2}:
  // - vars 0..2: integer objective variables p_j in [0, 10]
  // - vars 3..5: Boolean indicator variables x_j in [0, 1] with x_j => p_j >= 5
  // - vars 6..8 and 9..11: two unused Boolean variables u_j, v_j per column
  //   that are affine-equal to x_j (u_j == x_j, v_j == x_j) and no longer
  //   appear in any working_model constraint.
  // Adding temporary affine equalities for u_j and v_j would attach twin
  // dangling leaves (u_j, v_j) to x_j and break 3-column orbitope extraction.
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ 3, 4, 5 ] } }
    constraints {
      enforcement_literal: [ 3 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 5, 10 ]
      }
    }
    constraints {
      enforcement_literal: [ 4 ]
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 5, 10 ]
      }
    }
    constraints {
      enforcement_literal: [ 5 ]
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 5, 10 ]
      }
    }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.ReadObjectiveFromProto();
  EXPECT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  for (int j = 0; j < 3; ++j) {
    ASSERT_EQ(context.StoreBooleanEqualityRelation(6 + j, 3 + j), kOk);
    ASSERT_EQ(context.StoreBooleanEqualityRelation(9 + j, 3 + j), kOk);
  }

  ASSERT_EQ(DetectAndExploitSymmetriesInPresolve(&context), kOk);
  // The 4 x 3 orbitope should be detected and order the objective row:
  // p_0 - p_1 >= 0 and p_1 - p_2 >= 0 (adding 2 linear constraints).
  ASSERT_EQ(working_model.constraints_size(), 6);
  EXPECT_THAT(working_model.constraints(4).linear().vars(),
              testing::ElementsAre(0, 1));
  EXPECT_THAT(working_model.constraints(4).linear().coeffs(),
              testing::ElementsAre(1, -1));
  EXPECT_EQ(working_model.constraints(4).linear().domain(0), 0);
  EXPECT_THAT(working_model.constraints(5).linear().vars(),
              testing::ElementsAre(1, 2));
  EXPECT_THAT(working_model.constraints(5).linear().coeffs(),
              testing::ElementsAre(1, -1));
  EXPECT_EQ(working_model.constraints(5).linear().domain(0), 0);
}

TEST(DetectAndExploitSymmetriesInPresolveTest,
     CanonicalizesAffineRelationsInConstraintsAndObjective) {
  // 3 symmetric columns j in {0, 1, 2}:
  // - vars 0..2: integer variables p_j in [0, 10]
  // - vars 3..5: Boolean indicator variables x_j in [0, 1] in bool_or
  // - vars 6..8: integer variables q_j in [1, 21] initially in the objective,
  //   linked via q_j == 2 * p_j + 1 without pre-canonicalizing the objective
  // - vars 9..11: Boolean variables u_j in [0, 1] initially enforcing
  //   u_j => p_j >= 5, linked via u_j == x_j without pre-canonicalizing
  //   constraints
  CpModelProto working_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 21 ] }
    variables { domain: [ 1, 21 ] }
    variables { domain: [ 1, 21 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ 3, 4, 5 ] } }
    constraints {
      enforcement_literal: [ 9 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 5, 10 ]
      }
    }
    constraints {
      enforcement_literal: [ 10 ]
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 5, 10 ]
      }
    }
    constraints {
      enforcement_literal: [ 11 ]
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 5, 10 ]
      }
    }
    objective {
      vars: [ 6, 7, 8 ]
      coeffs: [ 1, 1, 1 ]
    }
  )pb");
  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &working_model, &mapping_model);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  context.ReadObjectiveFromProto();
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  for (int j = 0; j < 3; ++j) {
    ASSERT_EQ(context.StoreAffineRelation(6 + j, j, /*coeff=*/2, /*offset=*/1),
              kOk);
    ASSERT_EQ(context.StoreBooleanEqualityRelation(9 + j, 3 + j), kOk);
  }

  ASSERT_EQ(DetectAndExploitSymmetriesInPresolve(&context), kOk);
  ASSERT_EQ(working_model.constraints_size(), 6);
  EXPECT_THAT(working_model.constraints(4).linear().vars(),
              testing::ElementsAre(0, 1));
  EXPECT_THAT(working_model.constraints(4).linear().coeffs(),
              testing::ElementsAre(1, -1));
  EXPECT_EQ(working_model.constraints(4).linear().domain(0), 0);
  EXPECT_THAT(working_model.constraints(5).linear().vars(),
              testing::ElementsAre(1, 2));
  EXPECT_THAT(working_model.constraints(5).linear().coeffs(),
              testing::ElementsAre(1, -1));
  EXPECT_EQ(working_model.constraints(5).linear().domain(0), 0);
}

TEST(DetectAndExploitSymmetriesInPresolveTest,
     AvoidsOverflowWhenOrderingLargeDomainOrbitopes) {
  // Single-row and multi-row orbitopes with symmetric domains [-2^60, 2^60]
  // (and [0, kint64max / 2]) at symmetry_level = 4 must never emit an
  // ordering inequality that violates PossibleIntegerOverflow().
  constexpr int64_t kSymBound = int64_t{1} << 60;
  CpModelProto working_model;
  auto add_var = [&](int64_t lb, int64_t ub) {
    IntegerVariableProto* v = working_model.add_variables();
    v->add_domain(lb);
    v->add_domain(ub);
  };
  for (int i = 0; i < 6; ++i) {
    add_var(-kSymBound, kSymBound);
  }
  // Third row with [0, kint64max / 2] bounds (valid per ValidateCpModel, yet
  // exceeding kint64max / 8 in BuildInequalityCoeffsForOrbitope).
  for (int i = 0; i < 3; ++i) {
    add_var(0, std::numeric_limits<int64_t>::max() / 2);
  }
  for (int j = 0; j < 3; ++j) {
    add_var(0, 1);
  }
  auto* clause = working_model.add_constraints()->mutable_bool_or();
  for (int j = 0; j < 3; ++j) clause->add_literals(9 + j);
  for (int j = 0; j < 3; ++j) {
    for (int row = 0; row < 3; ++row) {
      ConstraintProto* ct = working_model.add_constraints();
      ct->add_enforcement_literal(9 + j);
      ct->mutable_linear()->add_vars(row * 3 + j);
      ct->mutable_linear()->add_coeffs(1);
      ct->mutable_linear()->add_domain(0);
      ct->mutable_linear()->add_domain(kSymBound);
    }
  }

  const int initial_num_constraints = working_model.constraints_size();

  CpModelProto mapping_model;
  Model model;
  model.GetOrCreate<SatParameters>()->set_symmetry_level(4);
  PresolveContext context(&model, &working_model, &mapping_model);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  ASSERT_EQ(DetectAndExploitSymmetriesInPresolve(&context), kOk);
  EXPECT_GT(working_model.constraints_size(), initial_num_constraints);
  for (int c = initial_num_constraints; c < working_model.constraints_size();
       ++c) {
    const ConstraintProto& ct = working_model.constraints(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    EXPECT_FALSE(context.PossibleIntegerOverflow(ct.linear().vars(),
                                                 ct.linear().coeffs()));
  }
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
