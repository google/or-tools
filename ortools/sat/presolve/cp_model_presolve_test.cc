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
#include <cstdint>
#include <limits>
#include <numeric>
#include <random>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/random.h"
#include "google/protobuf/arena.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_parser.h"
#include "ortools/lp_data/proto_utils.h"
#include "ortools/port/proto_utils.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/lp_utils.h"
#include "ortools/sat/mip_model_wrapper.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_constraint_presolve.h"
#include "ortools/sat/presolve/cp_model_canonical_checker.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;
using ::testing::AllOf;
using ::testing::Each;
using ::testing::EqualsProto;
using ::testing::Ge;
using ::testing::IsEmpty;
using ::testing::Le;

MATCHER_P(ModelEqualsIgnoringConstraintsOrder, expected, "") {
  CpModelProto arg_no_ct = arg;
  arg_no_ct.clear_constraints();
  CpModelProto expected_no_ct = expected;
  expected_no_ct.clear_constraints();
  if (!ExplainMatchResult(EqualsProto(expected_no_ct), arg_no_ct,
                          result_listener)) {
    return false;
  }
  std::vector<testing::Matcher<ConstraintProto>> expected_constraints;
  for (const ConstraintProto& constraint : expected.constraints()) {
    expected_constraints.push_back(EqualsProto(constraint));
  }
  return ExplainMatchResult(
      testing::UnorderedElementsAreArray(expected_constraints),
      arg.constraints(), result_listener);
}

std::vector<int> RandomPermutation(int num_variables, absl::BitGenRef random) {
  std::vector<int> permutation(num_variables);
  std::iota(permutation.begin(), permutation.end(), 0);
  std::shuffle(permutation.begin(), permutation.end(), random);
  return permutation;
}

// Generate a triangular clause system with a known random solution, and fix the
// "singleton" variables so that the full solution can be found by pure
// propagation.
//
// TODO(user): do the same with a linear system.
CpModelProto RandomTrivialSatProblem(int num_variables,
                                     absl::BitGenRef random) {
  CpModelProto result;
  result.set_name("Random trivial SAT");
  std::vector<int> solution_literals;
  for (int i = 0; i < num_variables; ++i) {
    solution_literals.push_back(absl::Bernoulli(random, 1.0 / 2) ? i : -i - 1);
    IntegerVariableProto* var = result.add_variables();
    var->add_domain(0);
    var->add_domain(1);
  }
  const std::vector<int> perm_a = RandomPermutation(num_variables, random);
  const std::vector<int> perm_b = RandomPermutation(num_variables, random);
  for (int i = 0; i < num_variables; ++i) {
    ConstraintProto* ct = result.add_constraints();
    for (int j = 0; j <= perm_a[i]; ++j) {
      ct->mutable_bool_or()->add_literals(solution_literals[perm_b[j]]);
    }
  }
  return result;
}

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

// This expects the presolve to remove everything and return the mapping model.
CpModelProto GetMappingModel(const CpModelProto& initial_model,
                             const SatParameters& extra_params) {
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> mapping;
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_permute_variable_randomly(false);
  params->set_cp_model_probing_level(0);
  params->set_convert_intervals(false);
  params->MergeFrom(extra_params);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpModelPresolver presolver(&context, &mapping);
  presolver.Presolve();
  EXPECT_THAT(CpModelProto(), testing::EqualsProto(presolved_model));
  return mapping_model;
}

// Return a proto with reduced domain after presolve.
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

  // Only keep variable domain, and erase extra ones.
  mapping_model.clear_constraints();
  mapping_model.mutable_variables()->DeleteSubrange(
      num_vars, mapping_model.mutable_variables()->size() - num_vars);
  return mapping_model;
}

void ExpectInfeasibleDuringPresolve(const CpModelProto& initial_model) {
  PresolveForTest(initial_model, SatParameters(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, BoolAndWithDuplicate) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_and { literals: [ 2, 3, 4 ] }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_and { literals: [ 3, 4 ] }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BoolAndWithNegatedDuplicate) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 1, 2 ]
      bool_and { literals: [ -3, 3, 4 ] }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ -3, -2, -1 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, EmptyPresolvedProblem) {
  std::mt19937 random(12345);
  const CpModelProto initial_model = RandomTrivialSatProblem(100, random);
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  Model model;
  std::vector<int> mapping;
  PresolveContext context(&model, &presolved_model, &mapping_model);
  PresolveCpModel(&context, &mapping);
  EXPECT_EQ(presolved_model.variables_size(), 0);
  EXPECT_TRUE(mapping.empty());
  {
    Model tmp_model;
    tmp_model.Add(NewSatParameters("cp_model_presolve:false"));
    const CpSolverResponse r = SolveCpModel(presolved_model, &tmp_model);
    EXPECT_EQ(r.status(), CpSolverStatus::OPTIMAL);
  }

  model.Add(NewSatParameters("cp_model_presolve:false"));
  const CpSolverResponse response = SolveCpModel(mapping_model, &model);
  std::vector<int64_t> solution(response.solution().begin(),
                                response.solution().end());
  EXPECT_TRUE(SolutionIsFeasible(initial_model, solution));
}

TEST(PresolveCpModelTest, SimplifyRemovableConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    name: "celar"
    variables { domain: [ 16, 792 ] }
    variables { domain: [ 16, 792 ] }
    variables { domain: [ 16, 792 ] }
    variables { domain: [ -776, 776 ] }
    variables { domain: [ 0, 776 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -776, 776 ] }
    variables { domain: [ 0, 776 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -238, 238 ] }
    variables { domain: [ 238, 238 ] }
    constraints {
      name: "int_lin_eq"
      linear {
        vars: [ 0, 1, 3 ]
        coeffs: [ 1, -1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      name: "int_abs"
      lin_max {
        target: { vars: 4 coeffs: 1 }
        exprs: { vars: 3 coeffs: 1 }
        exprs: { vars: 3 coeffs: -1 }
      }
    }
    constraints {
      name: "int_le_reif"
      enforcement_literal: 5
      linear {
        vars: 4
        coeffs: 1
        domain: [ -9223372036854775808, 59 ]
      }
    }
    constraints {
      name: "int_le_reif (negated)"
      enforcement_literal: -6
      linear {
        vars: 4
        coeffs: 1
        domain: [ 60, 9223372036854775807 ]
      }
    }
    constraints {
      name: "int_lin_eq"
      linear {
        vars: [ 0, 2, 6 ]
        coeffs: [ 1, -1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      name: "int_abs"
      lin_max {
        target: { vars: 7 coeffs: 1 }
        exprs: { vars: 6 coeffs: 1 }
        exprs: { vars: 6 coeffs: -1 }
      }
    }
    constraints {
      name: "int_le_reif"
      enforcement_literal: 8
      linear {
        vars: 7
        coeffs: 1
        domain: [ -9223372036854775808, 186 ]
      }
    }
    constraints {
      name: "int_le_reif (negated)"
      enforcement_literal: -9
      linear {
        vars: 7
        coeffs: 1
        domain: [ 187, 9223372036854775807 ]
      }
    }
    constraints {
      name: "int_lin_eq"
      linear {
        vars: [ 1, 2, 9 ]
        coeffs: [ 1, -1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      name: "int_abs"
      lin_max {
        target: { vars: 10 coeffs: 1 }
        exprs: { vars: 9 coeffs: 1 }
        exprs: { vars: 9 coeffs: -1 }
      }
    }
  )pb");
  // This model is FEASIBLE, but before the CL, trying to solve it was crashing.
  // because of the encoding of the variable was created after the var was
  // marked as removable. It was then in both presolved and mapping models, and
  // the postsolve phase was failing.
  Model model;
  const CpSolverResponse response = SolveCpModel(initial_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, BasicLinearConstraintPresolve) {
  // NOTE(user): I tried a random small problem. Note that the conversion to LP
  // put artificial large bounds to x and y which allow to start the round of
  // propagations that reduces the domains of the variables.
  //
  // When removing z, this is: y = 3 + 2x, 0 <= x + y <= 2 and there is actually
  // only one solution (x = -1). The presolve simplify everything.
  const std::string text_lp =
      "y - 2 x + z = 6;"
      "x + y + z <= 5;"
      "x + y >= 0;"
      "z = 3 ;";
  glop::LinearProgram lp;
  CHECK(ParseLp(text_lp, &lp));
  MPModelProto mp_model;
  LinearProgramToMPModelProto(lp, &mp_model);
  CpModelProto initial_model;
  SolverLogger logger;
  MipModelProtoWrapper wrapper(std::move(mp_model));
  CHECK(ClampVariableBounds(SatParameters(), &wrapper, &logger));
  const std::vector<double> zero_errors(wrapper.num_variables(), 0.0);
  ConvertMPModelProtoToCpModelProto(SatParameters(), wrapper,
                                    /*num_clamped=*/0, zero_errors, zero_errors,
                                    &initial_model, &logger);

  const CpModelProto mapping_model =
      GetMappingModel(initial_model, SatParameters());

  // By default we clear the names.
  EXPECT_EQ(mapping_model.variables(1).name(), "");
  EXPECT_EQ(mapping_model.variables(1).domain(0), -1);
  EXPECT_EQ(mapping_model.variables(1).domain(1), -1);
}

// This test used to fail before CL 180337997.
TEST(PresolveCpModelTest, LinearConstraintCornerCasePresolve) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 0, 1, 2 ]
        coeffs: [ 1, -1, 1, 1 ]
        domain: [ 5, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, 2 ]
        domain: [ 3, 3 ]
      }
    }
  )pb");

  // This model is UNSAT, but before the CL, trying to solve it was crashing.
  // because of the duplicate singleton var 0 in the first constraint.
  Model model;
  const CpSolverResponse response = SolveCpModel(initial_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

// This test show how we extract simple bool => bound encoding from a big-M
// encoding.
TEST(PresolveCpModelTest, LinearConstraintSplitting) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 10, 1 ]
        domain: [ 3, 15 ]
      }
    }
  )pb");

  // The model is equivalent to    var0 => var1 <= 5
  //                          not(var0) => var1 >= 3
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      enforcement_literal: 0
      linear {
        vars: 1
        coeffs: [ 1 ]
        domain: [ 0, 5 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: 1
        coeffs: [ 1 ]
        domain: [ 3, 10 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest,
     ExtractEnforcementLiteralFromLinearConstraintPositiveMax) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, 7, 1 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: 2
        coeffs: 1
        domain: [ 0, 1 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest,
     ExtractEnforcementLiteralFromLinearConstraintNegativeMax) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, -3, 1 ]
        domain: [ -10, 1 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: -2
      linear {
        vars: 2
        coeffs: 1
        domain: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: -2
      bool_and { literals: -1 }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest,
     ExtractEnforcementLiteralFromLinearConstraintPositiveMin) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, 3, 1 ]
        domain: [ 3, 100 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: -2
      linear {
        vars: 2
        coeffs: 1
        domain: [ 1, 2 ]
      }
    }
    constraints {
      enforcement_literal: -2
      bool_and { literals: 0 }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest,
     ExtractEnforcementLiteralFromLinearConstraintNegativeMin) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, -3, 1 ]
        domain: [ 0, 100 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: 2
        coeffs: 1
        domain: [ 1, 2 ]
      }
    }
    constraints {
      enforcement_literal: -1
      bool_and { literals: -2 }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest,
     ExtractEnforcementLiteralFromLinearConstraintMultiple) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      name: "r0"
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, 3, 1 ]
        domain: [ 2, 100 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      name: "r0"
      enforcement_literal: [ -2, -1 ]
      linear {
        vars: 2
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BasicLinMaxPresolve) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 7, 12 ] }
    variables { domain: [ -2, 4 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2, 3 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 7, 12 ] }
    variables { domain: [ -2, 4 ] }
    variables { domain: [ 7, 12 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, MoreAdvancedPresolve) {
  // We can remove variable zero from the max since it does not change the
  // outcome.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 10, 12 ] }
    variables { domain: [ 10, 13 ] }
    variables { domain: [ 10, 20 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2, 3 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 10, 12 ] }
    variables { domain: [ 10, 13 ] }
    variables { domain: [ 10, 13 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ConvertToEquality) {
  // We can infer that the target is necessarily equal to the second variable.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -4, 0 ] }
    variables { domain: [ 0, 12 ] }
    variables { domain: [ -2, 0 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2, 3 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -4, 0 ] }
    variables { domain: [ 0, 12 ] }
    variables { domain: [ -2, 0 ] }
    variables { domain: [ 0, 12 ] }
    constraints {
      linear {
        vars: [ 1, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ConvertToEqualityDoNotWork) {
  // Compared to ConvertToEquality, here we can't because the min of that
  // variable is too low.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -4, 0 ] }
    variables { domain: [ -3, 12 ] }
    variables { domain: [ -2, 0 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2, 3 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -4, 0 ] }
    variables { domain: [ -3, 12 ] }
    variables { domain: [ -2, 0 ] }
    variables { domain: [ 0, 12 ] }
    constraints {
      lin_max {
        target: { vars: 3 coeffs: 1 }
        exprs: { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinMaxExprEqualTarget) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -16777224, 1 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: -1 }
        exprs { vars: 0 coeffs: -1 }
        exprs { vars: 0 coeffs: -10 offset: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BasicLinAbsPresolveVarToAbs) {
  // Note that we use duplicate constraints otherwise, the presolve will
  // solve the problem for us because m appear in only one constraint.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -2, 12 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
      }
    }
    constraints { dummy_constraint { vars: [ 1, 2, 3 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BasicLinAbsPresolveAbsToVar) {
  // Note that we use duplicate constraints otherwise, the presolve will
  // solve the problem for us because m appear in only one constraint.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -20, 20 ] }
    variables { domain: [ 0, 12 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
      }
    }
    constraints { dummy_constraint { vars: [ 1, 2, 3 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -12, 12 ] }
    variables { domain: [ 0, 12 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BasicLinAbsPresolveFixedTarget) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -20, 20 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ -10, 10 ] }
    constraints {
      lin_max {
        target { offset: 5 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
      }
    }
    constraints {
      lin_max {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      lin_max {
        target: { vars: 2 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs: { vars: 0 coeffs: 10 offset: -5 }
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, RemoveAbsFromUnaryLinear) {
  // Make sure we can only remove the variable 1 here.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -20, 20 ] }
    variables { domain: [ 0, 12 ] }
    variables { domain: [ 0, 1 ] }
    constraints { dummy_constraint { vars: [ 0, 2 ] } }
    constraints {
      lin_max {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
      }
    }
    constraints {
      enforcement_literal: 2
      linear {
        vars: 1
        coeffs: 1
        domain: [ 3, 5 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -12, 12 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: 0
        coeffs: 1
        domain: [ -5, -3, 3, 5 ]
      }
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinMaxBasicPresolveSingleVar) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 7, 12 ] }
    variables { domain: [ -2, 4 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 7, 12 ] }
    variables { domain: [ -2, 4 ] }
    variables { domain: [ 7, 12 ] }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlapRemovedRedundantIntervals) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 3, 5 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 1, 12 ] }
    variables { domain: [ 5, 10 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 6, 12 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 6 coeffs: 1 }
        size { vars: 7 coeffs: 1 }
        end { vars: 8 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 6, 7, 8 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 3, 5 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 4, 10 ] }
    variables { domain: [ 5, 10 ] }
    variables { domain: [ 1, 7 ] }
    variables { domain: [ 6, 12 ] }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 6 coeffs: 1 }
        size { vars: 7 coeffs: 1 }
        end { vars: 8 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 6, 7, 8 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints { no_overlap { intervals: [ 0, 1 ] } }
  )pb");

  SatParameters params;
  params.set_convert_intervals(true);
  params.set_cp_model_probing_level(2);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model,
              ModelEqualsIgnoringConstraintsOrder(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlapMergeFixedIntervals) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 3, 26 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 3, 26 ] }
    constraints {
      interval {
        start { offset: 0 }
        size { offset: 5 }
        end { offset: 5 }
      }
    }
    constraints {
      interval {
        start { offset: 6 }
        size { offset: 3 }
        end { offset: 9 }
      }
    }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2, 3 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 3, 26 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 3, 26 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start {}
        end { offset: 9 }
        size { offset: 9 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");
  SatParameters params;
  params.set_convert_intervals(true);
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);

  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlapNoMergingOfFixedIntervals) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 1, 6 ] }
    variables { domain: [ 1, 26 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 3, 26 ] }
    constraints {
      interval {
        start { offset: 0 }
        size { offset: 5 }
        end { offset: 5 }
      }
    }
    constraints {
      interval {
        start { offset: 6 }
        size { offset: 3 }
        end { offset: 9 }
      }
    }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2, 3 ] } }
  )pb");

  SatParameters params;
  params.set_convert_intervals(true);
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);

  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(initial_model));
}

TEST(PresolveCpModelTest, RemoveIsolatedFixedIntervalsBefore) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    constraints {
      interval {
        start { offset: 0 }
        size { offset: 5 }
        end { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1 ] } }
  )pb");
  SatParameters params;
  params.set_convert_intervals(true);
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);

  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, RemoveIsolatedFixedIntervalsAfter) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    constraints {
      interval {
        start { offset: 26 }
        size { offset: 5 }
        end { offset: 31 }
      }
    }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    variables { domain: [ 5, 20 ] }
    variables { domain: [ 3, 6 ] }
    variables { domain: [ 8, 26 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        size { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1 ] } }
  )pb");
  SatParameters params;
  params.set_convert_intervals(true);
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);

  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlapDuplicateNonZeroSizedInterval) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { offset: 1 }
        end { offset: 1 }
        size { vars: 0 coeffs: 5 offset: 3 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 0 ] } }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);

  PresolveForTest(initial_model, params, CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, NoOverlapDuplicatePossiblyZeroSizedInterval) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { offset: 1 }
        end { offset: 1 }
        size { vars: 0 coeffs: 5 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 0 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
  )pb");

  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlapDuplicateOptionalPossiblyZeroSizedInterval) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 1
      interval {
        start { offset: 1 }
        end { offset: 1 }
        size { vars: 0 coeffs: 5 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 0 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 1
      linear {
        vars: 0
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);

  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CumulativeWithNoInterval) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 5, 5 ] }
    constraints {
      cumulative {
        intervals: []
        demands: []
        capacity { offset: 0 }
      }
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_EQ(presolved_model.constraints_size(), 0);
}

TEST(PresolveCpModelTest, CumulativeWithUnperformedIntervals) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 1
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1 ]
        demands { offset: 2 }
        demands { offset: 3 }
        capacity { offset: 4 }
      }
    }
    constraints {
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: 2
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_EQ(presolved_model.constraints_size(), 0);
}

TEST(PresolveCpModelTest, SplitCumulative) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 13, 20 ] }
    variables { domain: [ 18, 22 ] }
    variables { domain: [ 16, 30 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2, 3, 4, 5 ],
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        capacity: { offset: 2 }
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 13, 20 ] }
    variables { domain: [ 18, 22 ] }
    variables { domain: [ 16, 30 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2 ],
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        capacity { offset: 2 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 3, 5, 4 ],
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        capacity: { offset: 2 }
      }
    }
  )pb");
  SatParameters params;

  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CumulativeZeroDemands) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 2, 4 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2 ],
        demands:
        [ { offset: 0 }
          , { offset: 2 }
          , { vars: 3 coeffs: 1 }],
        capacity: { offset: 4 }
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 2, 4 ] }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1 ],
        demands:
        [ { offset: 2 }
          , { vars: 3 coeffs: 1 }],
        capacity: { offset: 4 }
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CumulativeDemandsDoNotFit) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 2, 8 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      enforcement_literal: 4
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 3 }
        size { offset: 3 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1 ],
        demands:
        [ { vars: 2 coeffs: 1 }
          , { vars: 3 coeffs: 1 }],
        capacity: { offset: 4 }
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 4 ] }
    variables { domain: [ 2, 8 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      enforcement_literal: 4
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 3 }
        size { offset: 3 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1 ],
        demands:
        [ { vars: 2 coeffs: 1 }
          , { vars: 3 coeffs: 1 }],
        capacity: { offset: 4 }
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CumulativeDemandsDoNotFitSizeMinZero) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 3, 6, 0 ]
        coeffs: [ -1, 1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      interval {
        start {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
        end {
          vars: [ 3 ]
          coeffs: [ 1 ]
        }
        size {
          vars: [ 6 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints {
      linear {
        vars: [ 4, 7, 1 ]
        coeffs: [ -1, 1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      interval {
        start {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
        end {
          vars: [ 4 ]
          coeffs: [ 1 ]
        }
        size {
          vars: [ 7 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints {
      linear {
        vars: [ 5, 8, 2 ]
        coeffs: [ -1, 1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      interval {
        start {
          vars: [ 2 ]
          coeffs: [ 1 ]
        }
        end {
          vars: [ 5 ]
          coeffs: [ 1 ]
        }
        size {
          vars: [ 8 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 1 }
        intervals: [ 1, 3, 5 ]
        demands { offset: 1 }
        demands { offset: 5 }
        demands { offset: 1 }
      }
    }
  )pb");

  EXPECT_EQ(Solve(initial_model).status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, CumulativeRemoveIncompativeDemands) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 4 ] }
    variables { domain: [ 5, 8 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      enforcement_literal: 5
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 3 }
        size { offset: 3 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2 ],
        demands: { vars: 3 coeffs: 1 }
        demands: { vars: 3 coeffs: 1 }
        demands: { vars: 4 coeffs: 1 }
        capacity: { offset: 4 }
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 4 ] }
    variables { domain: [ 5, 8 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1 ],
        demands: { vars: 3 coeffs: 1 }
        demands: { vars: 3 coeffs: 1 }
        capacity: { offset: 4 }
      }
    }
  )pb");
  SatParameters params;
  // This will force all variables to be kept, even if unused.
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CumulativeGcdDemands) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 7 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 3 }
        size { offset: 3 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2 ],
        demands: { offset: 2 }
        demands: { offset: 2 }
        demands: { offset: 2 }
        capacity: { offset: 4 }
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 1, 9 ] }
    variables { domain: [ 2, 7 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 4 }
        size { offset: 4 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 3 }
        size { offset: 3 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      cumulative {
        intervals: [ 0, 1, 2 ],
        demands: { offset: 1 }
        demands: { offset: 1 }
        demands: { offset: 1 }
        capacity: { offset: 2 }
      }
    }
  )pb");
  SatParameters params;

  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlap2DOneBox) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 5, 5 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 5, 5 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 1 coeffs: 1 }
        size { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 4 coeffs: 1 }
        size { vars: 5 coeffs: 1 }
      }
    }
    constraints { no_overlap_2d { x_intervals: 0 y_intervals: 1 } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 5, 5 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 5, 5 ] }
  )pb");

  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlap2DRemoveInactiveBoxes) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 0 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 1 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 3 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      enforcement_literal: 6
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2 ]
        y_intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 1 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 3 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1 ]
        y_intervals: [ 0, 1 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlap2DNoRemoveNullAreaBoxes) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 1 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 3 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 5 coeffs: 1 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 6 coeffs: 1 }
        end { vars: 7 coeffs: 1 }
        size {}
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2 ]
        y_intervals: [ 0, 1, 3 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(initial_model));
}

TEST(PresolveCpModelTest, NoOverlap2DSplitBoxes) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }   # 0: start 0
    variables { domain: [ 2, 4 ] }   # 3: start 1
    variables { domain: [ 8, 12 ] }  # 6: start 2
    variables { domain: [ 9, 13 ] }  # 9: start 3
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 3 ]
        y_intervals: [ 0, 1, 2, 3 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 2, 4 ] }
    variables { domain: [ 8, 12 ] }
    variables { domain: [ 9, 13 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1 ]
        y_intervals: [ 0, 1 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 2, 3 ]
        y_intervals: [ 2, 3 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlap2DSplitSingletonBoxes) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 2, 4 ] }
    variables { domain: [ 8, 12 ] }  # Disjoint from the other two
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2 ]
        y_intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 2, 4 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1 ]
        y_intervals: [ 0, 1 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlap2DMerge) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 3 ]
        y_intervals: [ 0, 1, 2, 3 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 4, 5 ]
        y_intervals: [ 0, 1, 4, 5 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 2, 3, 4, 5 ]
        y_intervals: [ 2, 3, 4, 5 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 3, 5, 4 ]
        y_intervals: [ 0, 1, 2, 3, 5, 4 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlap2DMergeMoreRectanglesThanConstraints) {
  // 20 intervals + 3 no_overlap_2d constraints = 23 constraints, but 26
  // distinct (x_interval, y_interval) rectangle pairs forming a single 26-box
  // clique. Sizing the local Trail and BinaryImplicationGraph in
  // MergeCliqueConstraintsHelper() by NumConstraints() instead of the max
  // clique variable overflows them.
  CpModelProto initial_model;
  for (int i = 0; i < 20; ++i) {
    IntegerVariableProto* var = initial_model.add_variables();
    var->add_domain(0);
    var->add_domain(100);
    IntervalConstraintProto* iv =
        initial_model.add_constraints()->mutable_interval();
    iv->mutable_start()->add_vars(i);
    iv->mutable_start()->add_coeffs(1);
    iv->mutable_size()->set_offset(2);
    iv->mutable_end()->add_vars(i);
    iv->mutable_end()->add_coeffs(1);
    iv->mutable_end()->set_offset(2);
  }
  NoOverlap2DConstraintProto* ct1 =
      initial_model.add_constraints()->mutable_no_overlap_2d();
  NoOverlap2DConstraintProto* ct2 =
      initial_model.add_constraints()->mutable_no_overlap_2d();
  NoOverlap2DConstraintProto* ct3 =
      initial_model.add_constraints()->mutable_no_overlap_2d();
  for (int x = 0; x < 5; ++x) {
    for (int y = 10; y < 15; ++y) {
      ct1->add_x_intervals(x);
      ct1->add_y_intervals(y);
      if (x == 4 && y == 14) {
        ct2->add_x_intervals(5);
        ct2->add_y_intervals(15);
      } else {
        ct2->add_x_intervals(x);
        ct2->add_y_intervals(y);
      }
    }
  }
  ct3->add_x_intervals(4);
  ct3->add_y_intervals(14);
  ct3->add_x_intervals(5);
  ct3->add_y_intervals(15);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(
      ValidateCpModel(presolved_model, CpModelValidationMode::kPresolvedModel),
      "");
  int num_no_overlap_2d = 0;
  int merged_size = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kNoOverlap2D) {
      ++num_no_overlap_2d;
      merged_size = ct.no_overlap_2d().x_intervals_size();
    }
  }
  EXPECT_EQ(num_no_overlap_2d, 1);
  EXPECT_EQ(merged_size, 26);
}

TEST(PresolveCpModelTest,
     NoOverlap2DMergeMoreRectanglesThanConstraintsWithDuplicatePair) {
  // Same > NumConstraints() rectangle count, plus a duplicated (x, y) pair
  // inside one no_overlap_2d constraint (with variable size in [0, 2] so the
  // model stays feasible). CleanUpAndAddAtMostOnes() calls FixLiteral() on the
  // duplicated rectangle variable, which previously wrote out of bounds into
  // the undersized local Trail.
  CpModelProto initial_model;
  for (int i = 0; i < 20; ++i) {
    IntegerVariableProto* var = initial_model.add_variables();
    var->add_domain(0);
    var->add_domain(100);
  }
  const int size_var = initial_model.variables_size();
  IntegerVariableProto* sv = initial_model.add_variables();
  sv->add_domain(0);
  sv->add_domain(2);
  const int end_var = initial_model.variables_size();
  IntegerVariableProto* ev = initial_model.add_variables();
  ev->add_domain(0);
  ev->add_domain(102);

  for (int i = 0; i < 20; ++i) {
    IntervalConstraintProto* iv =
        initial_model.add_constraints()->mutable_interval();
    iv->mutable_start()->add_vars(i);
    iv->mutable_start()->add_coeffs(1);
    if (i == 5) {
      iv->mutable_size()->add_vars(size_var);
      iv->mutable_size()->add_coeffs(1);
      iv->mutable_end()->add_vars(end_var);
      iv->mutable_end()->add_coeffs(1);
    } else {
      iv->mutable_size()->set_offset(2);
      iv->mutable_end()->add_vars(i);
      iv->mutable_end()->add_coeffs(1);
      iv->mutable_end()->set_offset(2);
    }
  }
  NoOverlap2DConstraintProto* ct1 =
      initial_model.add_constraints()->mutable_no_overlap_2d();
  NoOverlap2DConstraintProto* ct2 =
      initial_model.add_constraints()->mutable_no_overlap_2d();
  for (int x = 0; x < 5; ++x) {
    for (int y = 10; y < 15; ++y) {
      ct1->add_x_intervals(x);
      ct1->add_y_intervals(y);
      if (x == 4 && y == 14) {
        // Add rectangle (5, 15) twice so CleanUpAndAddAtMostOnes() calls
        // FixLiteral() on rectangle index 25 (>= NumConstraints() == 22).
        ct2->add_x_intervals(5);
        ct2->add_y_intervals(15);
        ct2->add_x_intervals(5);
        ct2->add_y_intervals(15);
      } else {
        ct2->add_x_intervals(x);
        ct2->add_y_intervals(y);
      }
    }
  }
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(
      ValidateCpModel(presolved_model, CpModelValidationMode::kPresolvedModel),
      "");
  const CpSolverResponse response = Solve(initial_model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
}

TEST(PresolveCpModelTest, NoOverlap2DMergePartial) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 3, 4 ]
        y_intervals: [ 0, 1, 2, 3, 4 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 3, 4, 5 ]
        y_intervals: [ 0, 1, 3, 4, 5 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 1, 3, 4, 5 ]
        y_intervals: [ 1, 3, 4, 5 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 3, 4 ]
        y_intervals: [ 0, 1, 2, 3, 4 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 3, 4, 5 ]
        y_intervals: [ 0, 1, 3, 4, 5 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoOverlap2DMergeWithOverlaps) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 3, 4 ]
        y_intervals: [ 0, 1, 2, 3, 4 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 4, 5 ]
        y_intervals: [ 0, 1, 2, 4, 5 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 1, 3, 4, 5 ]
        y_intervals: [ 1, 3, 4, 5 ]
      }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 5 }
        size { offset: 5 }
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1, 2, 3, 4, 5 ]
        y_intervals: [ 0, 1, 2, 3, 4, 5 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdWithXEqualTwoX) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 20 ] }
    variables { domain: [ 2, 2 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");

  const CpModelProto mapping_model =
      GetMappingModel(initial_model, SatParameters());
  const CpModelProto expected_mapping_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 2, 2 ] }
  )pb");
  EXPECT_THAT(expected_mapping_model, testing::EqualsProto(mapping_model));
}

TEST(PresolveCpModelTest, IntProdSquareWithConstantFactor) {
  // Regression test for https://github.com/google/or-tools/issues/5700.
  const auto solve = [](int64_t lb, int64_t ub, int64_t constant) {
    CpModelProto model;
    IntegerVariableProto* var = model.add_variables();
    var->add_domain(lb);
    var->add_domain(ub);
    ConstraintProto* ct = model.add_constraints();
    LinearArgumentProto* prod = ct->mutable_int_prod();
    prod->mutable_target()->add_vars(0);
    prod->mutable_target()->add_coeffs(1);
    prod->add_exprs()->set_offset(constant);
    LinearExpressionProto* e1 = prod->add_exprs();
    e1->add_vars(0);
    e1->add_coeffs(1);
    LinearExpressionProto* e2 = prod->add_exprs();
    e2->add_vars(0);
    e2->add_coeffs(1);
    Model m;
    const CpSolverResponse response = SolveCpModel(model, &m);
    EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(response.solution_size(), 1);
    EXPECT_EQ(response.solution(0), 0);
  };
  solve(0, 3, 3);
  solve(-3, 0, -3);
  solve(-2, 0, -2);
  solve(-4, 0, -4);
  solve(0, 6, 3);
  solve(-3, 3, 3);
}

TEST(PresolveCpModelTest, IntProdWithConstantProduct) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2000 ] }
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 5, 5 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");

  const CpModelProto mapping_model =
      GetMappingModel(initial_model, SatParameters());
  const CpModelProto expected_mapping_model = ParseTestProto(R"pb(
    variables { domain: [ 10, 10 ] }
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 5, 5 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { offset: 2 }
        exprs { offset: 5 }
      }
    }
  )pb");
  EXPECT_THAT(expected_mapping_model, testing::EqualsProto(mapping_model));
}

TEST(PresolveCpModelTest, AlwaysFalseIntProd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 20, 30 ] }
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 5, 5 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  PresolveForTest(initial_model, SatParameters(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, EnforcedAlwaysFalseIntProd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 20, 30 ] }
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 5, 5 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model;
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdWithOverflow) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -100000000000, 100000000000 ] }
    variables { domain: [ 0, 0, 100000000000, 100000000000 ] }
    variables { domain: [ 0, 0, 100000000000, 100000000000 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 0, 100000000000, 100000000000 ] }
    variables { domain: [ 0, 0, 100000000000, 100000000000 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      bool_and { literals: -5 }
    }
    constraints {
      linear {
        vars: [ 1, 3 ]
        coeffs: [ 1, -100000000000 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 4 ]
        coeffs: [ 1, -100000000000 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdWithOverflowLargeConstantFactor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 266 ] }
    constraints {
      int_prod {
        target { offset: 1862270976 }
        exprs { offset: 1862270975 }
        exprs { vars: 0 coeffs: 250970374144 offset: 1 }
      }
    }
  )pb");

  EXPECT_EQ(Solve(initial_model).status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, IntProdWithOverflowLargeNegativeConstantFactor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 266 ] }
    constraints {
      int_prod {
        target { offset: -1862270976 }
        exprs { offset: -1862270975 }
        exprs { vars: 0 coeffs: 250970374144 offset: 1 }
      }
    }
  )pb");

  EXPECT_EQ(Solve(initial_model).status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, IntProdWithIdentity) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 20 ] }
    variables { domain: [ 1, 1 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto mapping_model =
      GetMappingModel(initial_model, SatParameters());
  const CpModelProto expected_mapping_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 1, 1 ] }
  )pb");
  EXPECT_THAT(mapping_model, testing::EqualsProto(expected_mapping_model));
}

TEST(PresolveCpModelTest, IntProdWithAffineRelation) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 20 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 0, 3, 3, 6, 6, 9, 9 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    # Add this just to avoid triggering the rule of unused target variable.
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
    }
  )pb");

  // The variable 2 is detected to be of the form 3 * new_var1. Subsequently,
  // the product target is detected to be a multiple of 3, so its target is
  // replaced by new_var2. The domain are computed accordingly.
  CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  presolved_model.clear_objective();
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 6 ] }  # This is old_var_0 / 3.
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 3 ] }  # This is old_var_2 / 3.
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntProdGlobalGcd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 9 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 0, 200 ] }
    constraints {
      int_prod {
        target { vars: 2 coeffs: 9 offset: 18 }
        exprs { vars: 0 coeffs: 2 offset: 4 }
        exprs { vars: 1 coeffs: 6 offset: -6 }
      }
    }
  )pb");

  // The gcd is 12 !
  // So we have 9 * target + 18 is a multiple of 12, so target can be for
  // instance written 4 * new_target + 2.
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 9 ] }
    variables { domain: [ 1, 10 ] }
    variables {
      domain: [ 0, 10, 12, 14, 16, 16, 18, 20, 22, 22, 25, 25, 28, 28, 31, 31 ]
    }  # We divide by 4
    constraints {
      int_prod {
        target { vars: 2 coeffs: 3 offset: 6 }
        exprs { vars: 0 coeffs: 1 offset: 2 }
        exprs { vars: 1 coeffs: 1 offset: -1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NullProduct) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 20 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 0 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 5 ] }  # Many possible values here.
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, EnforcedNullProduct) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 20 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 20 ] }
    variables { domain: [ 0, 5 ] }  # Many possible values here.
    variables { domain: [ 0, 0 ] }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, BooleanProduct) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 5
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: -1 offset: 1 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: -1 offset: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 0, 5 ]
      bool_and { literals: [ -5, -3, 1, 3 ] }
    }
    constraints { bool_or { literals: [ -6, -4, -2, 0, 2, 4 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_permute_variable_randomly(false);
  params.set_cp_model_probing_level(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, AffineBooleanProduct) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 30 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 2 offset: 3 }
        exprs { vars: 2 coeffs: 3 offset: 2 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 6, 6, 10, 10, 15, 15, 24, 25 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: -2
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -9 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      enforcement_literal: 1
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -15 ]
        domain: [ 10, 10 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_permute_variable_randomly(false);
  params.set_cp_model_probing_level(0);
  params.set_max_domain_size_for_linear2_expansion(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, EnforcedAffineBooleanProduct) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 30 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 2 offset: 3 }
        exprs { vars: 2 coeffs: 3 offset: 2 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 30 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ -2, 3 ]
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -9 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      enforcement_literal: [ 1, 3 ]
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -15 ]
        domain: [ 10, 10 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_permute_variable_randomly(false);
  params.set_cp_model_probing_level(0);
  params.set_max_domain_size_for_linear2_expansion(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntDivSimplification) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 20 ] }
    variables { domain: [ -5, 5 ] }
    constraints {
      int_div {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 20 ] }
    variables { domain: [ 1, 1 ] }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntDivSingleVariable) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    constraints {
      int_div {
        target { vars: 0 coeffs: -6 offset: 12 }
        exprs { offset: 12 }
        exprs { vars: 0 coeffs: 1 offset: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntDivSimplificationOpp) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 20 ] }
    variables { domain: [ -5, 5 ] }
    constraints {
      int_div {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 20 ] }
    variables { domain: [ -1, -1 ] }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, PositiveFixedTargetAndPositiveDivisor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { offset: 3 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 5 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 15, 19 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ZeroFixedTargetAndPositiveDivisor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { offset: 0 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 5 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -4, 4 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NegativeFixedTargetAndPositiveDivisor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { offset: -3 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 5 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -19, -15 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, PositiveFixedTargetAndNegativeDivisor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { offset: 3 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: -5 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -19, -15 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ZeroFixedTargetAndNegativeDivisor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { offset: 0 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: -5 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -4, 4 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NegativeFixedTargetAndNegativeDivisor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { offset: -3 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: -5 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 15, 19 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, TargetFixedToPositiveValue) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 210, 288 ] }
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 100 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 210, 288 ] }
    variables { domain: [ 2, 2 ] }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, TargetFixedToZeroValue) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -55, 75 ] }
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 100 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ -55, 75 ] }
    variables { domain: [ 0, 0 ] }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, TargetFixedToNegativeValue) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 210, 288 ] }
    variables { domain: [ -30, 30 ] }
    constraints {
      int_div {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: -100 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 210, 288 ] }
    variables { domain: [ -2, -2 ] }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, TargetFixedThenExprPropagated) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 110, 288 ] }
    variables { domain: [ 2, 30 ] }
    constraints {
      int_div {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 100 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 200, 288 ] }
    variables { domain: [ 2, 2 ] }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntModFixesTargetToZero) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 20 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ -3, 0 ] }
    constraints {
      int_mod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 20 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      int_div {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      int_prod {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntModReduceTargetDomain) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 0, 8 ] }
    constraints {
      int_mod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 2, 7 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 20 ] }
    constraints {
      int_div {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      int_prod {
        target { vars: 4 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 2, 4 ]
        coeffs: [ 1, -1, -1 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IntModFixedTargetAndMod) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 20 ] }
    variables { domain: [ -5, 11 ] }
    variables { domain: [ -17, 8 ] }
    constraints {
      int_mod {
        target { offset: 2 }
        exprs { vars: 0 coeffs: 1 }
        exprs { offset: 5 }
      }
    }
    constraints {
      int_mod {
        target { offset: 2 }
        exprs { vars: 1 coeffs: 1 }
        exprs { offset: 5 }
      }
    }
    constraints {
      int_mod {
        target { offset: -2 }
        exprs { vars: 2 coeffs: 1 }
        exprs { offset: 5 }
      }
    })pb");

  // We get a representative for each int_mod.
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinearConstraintWithGcd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 100, 200 ]
        domain: [ 320, 999 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  EXPECT_EQ(presolved_model.variables_size(), 2);
  ASSERT_EQ(1, presolved_model.constraints_size());
  const LinearConstraintProto& lin = presolved_model.constraints(0).linear();
  EXPECT_EQ(0, lin.vars(0));
  EXPECT_EQ(1, lin.vars(1));
  EXPECT_EQ(1, lin.coeffs(0));
  EXPECT_EQ(2, lin.coeffs(1));
  EXPECT_EQ(4, lin.domain(0));
  EXPECT_EQ(9, lin.domain(1));
}

TEST(PresolveCpModelTest, LinearConstraintWithGcdInfeasible) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 4, 4 ]
        domain: [ 9, 9 ]
      }
    }
  )pb");

  EXPECT_EQ(Solve(initial_model).status(), CpSolverStatus::INFEASIBLE);
}

// TODO(user): really stop testing the full presolve, we always have to add
// irrelevant constraint so that stuff are not presolved away.
TEST(PresolveCpModelTest, BasicIntervalPresolve) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 3, 10 ] }
    variables { domain: [ 0, 20 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 3, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 1 coeffs: 1 }
        size { vars: 2 coeffs: 1 }
      }
    }

    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 4 coeffs: 1 }
        size { vars: 5 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, -1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 1, -1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1 ]
        y_intervals: [ 0, 1 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 12 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 3, 10 ] }
    variables { domain: [ 0, 12 ] }
    variables { domain: [ 5, 15 ] }
    variables { domain: [ 3, 10 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 1 coeffs: 1 }
        size { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 4 coeffs: 1 }
        size { vars: 5 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, -1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 1, -1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1 ]
        y_intervals: [ 0, 1 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ExpandMinimizeObjective) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -1152921504606846975, 1152921504606846975 ] }
    constraints { dummy_constraint { vars: [ 0, 1 ] } }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ -10, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, -1 ]
        domain: [ 3, 3 ]
      }
    }
    objective { vars: 2 coeffs: 2 offset: 1 }
  )pb");

  // We both expand the objective and merge it with other parallel constraint.
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 2 ]
      offset: -2.5
      scaling_factor: 2
      integer_before_offset: -3
      integer_scaling_factor: 2
      domain: [ -10, 10 ]
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, ExpandMinimizeObjectiveWithOppositeCoeff) {
  // The domain of x2 is such that the objective 2 * x2 passes
  // PossibleIntegerOverflow() (2 * (2 * 1152921504606846975) <= kint64max / 2).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -1152921504606846975, 1152921504606846975 ] }
    constraints { dummy_constraint { vars: [ 0, 1 ] } }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ -10, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 1 ]
        domain: [ 3, 3 ]
      }
    }
    objective { vars: 2 coeffs: 2 offset: 1 }
  )pb");
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ -10, 10 ]
      }
    }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ -1, -2 ]
      offset: 3.5
      scaling_factor: 2
      integer_before_offset: 3
      integer_scaling_factor: 2
      domain: [ -30, 30 ]
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, ExpandMaximizeObjective) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -1152921504606846975, 1152921504606846975 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -10, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, -1 ]
        domain: [ 3, 3 ]
      }
    }
    objective { vars: 2 coeffs: -2 scaling_factor: -1 offset: 1 }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(2, presolved_model.objective().vars_size());
  EXPECT_EQ(0, presolved_model.objective().vars(0));
  EXPECT_EQ(-1, presolved_model.objective().coeffs(0));
  EXPECT_EQ(1, presolved_model.objective().vars(1));
  EXPECT_EQ(-2, presolved_model.objective().coeffs(1));
  EXPECT_EQ(3.5, presolved_model.objective().offset());
  EXPECT_EQ(-2, presolved_model.objective().scaling_factor());
}

TEST(PresolveCpModelTest, ExpandMaximizeObjectiveWithOppositeCoeff) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -1152921504606846975, 1152921504606846975 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -10, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 1 ]
        domain: [ 3, 3 ]
      }
    }
    objective { vars: 2 coeffs: -2 scaling_factor: -1 offset: 1 }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(2, presolved_model.objective().vars_size());
  EXPECT_EQ(0, presolved_model.objective().vars(0));
  EXPECT_EQ(1, presolved_model.objective().coeffs(0));
  EXPECT_EQ(1, presolved_model.objective().vars(1));
  EXPECT_EQ(2, presolved_model.objective().coeffs(1));
  EXPECT_EQ(-2.5, presolved_model.objective().offset());
  EXPECT_EQ(-2, presolved_model.objective().scaling_factor());
}

TEST(PresolveCpModelTest, ExpandMinimizeObjectiveWithLimitingLinearEquation) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -8, 7 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -10, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, -1 ]
        domain: [ 3, 3 ]
      }
    }
    objective { vars: 2 coeffs: 2 offset: 1 }
  )pb");

  // The objective domain without offset above (and after moving the coeff to
  // the scaling) is [-8, 7], and when doing the transformation new_expression =
  // old_obj + 3, the domain of the new expression is [-5, 10].
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 9 ] }
    variables { domain: [ -7, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -10, 10 ]
      }
    }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 2 ]
      offset: -2.5
      scaling_factor: 2
      integer_before_offset: -3
      integer_scaling_factor: 2
      domain: [ -5, 10 ]
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, ExpandMinimizeObjectiveWithLimitingLinearEquation2) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -8, 7 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -10, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 1 ]
        domain: [ 3, 3 ]
      }
    }
    objective { vars: 2 coeffs: 2 offset: 1 }
  )pb");

  // This time, we have new_obj = old_obj - 3.
  // Note that the variable #2 is removed, but this does not remove any feasible
  // solution since its value will be uniquely determined via the removed
  // constraint x0 + 2x1 + x2 = 3. The objective domain constrains x0 + 2x1
  // to take feasible values for x3.
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -7, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -10, 10 ]
      }
    }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ -1, -2 ]
      offset: 3.5
      scaling_factor: 2
      integer_before_offset: 3
      integer_scaling_factor: 2
      domain: [ -11, 4 ]
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, ExpandObjectiveInfeasible) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ -10, 10 ]
      }
    }
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
      domain: [ 30, 40 ]
    }
  )pb");

  Model tmp_model;
  EXPECT_EQ(SolveCpModel(initial_model, &tmp_model).status(),
            CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, ExpandObjectiveWithLimitedPresolve) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ -1, 1 ]
        domain: [ -1, -1 ]
      }
    }
    objective { vars: 1 coeffs: 1 })pb");

  SatParameters params;
  params.set_max_presolve_iterations(0);
  params.set_log_search_progress(true);
  EXPECT_EQ(SolveWithParameters(initial_model, params).status(),
            CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, ExpandObjectiveMidScanExactlyOneFalseInfeasible) {
  // Feasible solution: a=0, b=1, c=0, d=1, x=1, y=0, w=0 (objective = 1).
  // Regression test: ExpandObjective() must not mutate variable domains
  // mid-scan while constructing index_graph, otherwise earlier and later linear
  // constraints would mix stale and updated bounds and close a bogus SCC cycle.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables {
      name: "a"
      domain: [ 0, 1 ]
    }
    variables {
      name: "b"
      domain: [ 0, 1 ]
    }
    variables {
      name: "c"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x"
      domain: [ 0, 1 ]
    }
    variables {
      name: "y"
      domain: [ 0, 1 ]
    }
    variables {
      name: "w"
      domain: [ 0, 1 ]
    }
    constraints {
      linear {
        vars: [ 0, 4, 5 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints { exactly_one { literals: [ 0, 1 ] } }
    constraints { exactly_one { literals: [ 1, 2 ] } }
    constraints { exactly_one { literals: [ 0, 2, 3 ] } }
    constraints {
      linear {
        vars: [ 0, 4, 6 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints { bool_or { literals: [ 0, 4 ] } }
    objective { vars: 4 coeffs: 1 }
  )pb");

  SatParameters params;
  params.set_max_presolve_iterations(0);
  const CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 1.0);
}

TEST(PresolveCpModelTest,
     ExpandObjectiveMidScanExactlyOneNonRepresentativeCrash) {
  // Regression test: ExpandObjective() must not store affine relations mid-scan
  // on size-2 exactly_one constraints without re-canonicalizing later linear
  // constraints, which would pass a non-representative variable into
  // SubstituteVariableInObjective().
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables {
      name: "x0"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x1"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x2"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x3"
      domain: [ 0, 2 ]
    }
    constraints { exactly_one { literals: [ 0, 1 ] } }
    constraints {
      linear {
        vars: [ 1, 2, 3 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints { bool_or { literals: [ 0, 2 ] } }
    objective { vars: 3 coeffs: 1 }
  )pb");

  SatParameters params;
  params.set_max_presolve_iterations(0);
  const CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 0.0);
}

TEST(PresolveCpModelTest, ExpandObjectiveRecanonicalizesAfterObjectiveFixing) {
  // CanonicalizeConstraintsLazily() fixes u = 0, then CanonicalizeObjective()
  // collapses objective x + 2*u in [1, 2] to singleton x in [1, 1] and fixes
  // x = 1. ExpandObjective() must re-canonicalize the exactly_one constraints
  // before building index_graph, otherwise the newly fixed variable produces a
  // bogus SCC cycle and false INFEASIBLE (feasible solution: x=1, y=0, w=1,
  // u=0, objective = 1).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables {
      name: "x"
      domain: [ 0, 1 ]
    }
    variables {
      name: "y"
      domain: [ 0, 1 ]
    }
    variables {
      name: "w"
      domain: [ 0, 1 ]
    }
    variables {
      name: "u"
      domain: [ 0, 1 ]
    }
    constraints { exactly_one { literals: [ -4 ] } }
    constraints { exactly_one { literals: [ 0, 1 ] } }
    constraints { exactly_one { literals: [ -1, 2 ] } }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    objective {
      vars: [ 0, 3 ]
      coeffs: [ 1, 2 ]
      domain: [ 1, 2 ]
    }
  )pb");

  SatParameters params;
  params.set_max_presolve_iterations(0);
  const CpSolverResponse response = SolveWithParameters(initial_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 1.0);
}

TEST(PresolveCpModelTest, CircuitConstraint) {
  // A rho shape.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: 0
        heads: 0
        literals: 0  # needed not to be unsat.
        tails: 0
        heads: 1
        literals: 1
        tails: 1
        heads: 2
        literals: 2
        tails: 2
        heads: 3
        literals: 3
        tails: 3
        heads: 1
        literals: 4
      }
    }
  )pb");

  // There is just one possible solution, detected by the presolve.
  const CpModelProto mapping_model =
      GetMappingModel(initial_model, SatParameters());
  const CpModelProto expected_mapping_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
  )pb");
  EXPECT_THAT(expected_mapping_model, testing::EqualsProto(mapping_model));
}

// Fully specified circuit. This used to remove the constraint instead of
// detecting infeasibility since some mandatory nodes are not in the 0 <-> 1
// circuit.
TEST(PresolveCpModelTest, FixedButIncompleteCircuitConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: [ 0, 1, 1, 2, 1, 3, 2, 3 ]
        heads: [ 1, 0, 2, 1, 3, 1, 3, 2 ]
        literals: [ 0, 1, 2, 3, 4, 5, 6, 7 ]
      }
    }
  )pb");
  ExpectInfeasibleDuringPresolve(initial_model);
}

TEST(PresolveCpModelTest, CircuitConstraintWithDuplicateLiteral) {
  // A rho shape.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: 0
        heads: 0
        literals: 0  # set at true
        tails: 0
        heads: 1
        literals: 1  # will be false

        tails: 1
        heads: 2
        literals: 2
        tails: 2
        heads: 3
        literals: 3
        tails: 3
        heads: 1
        literals: 4

        tails: 1
        heads: 1
        literals: 1
        tails: 2
        heads: 2
        literals: 1
        tails: 3
        heads: 3
        literals: 1
      }
    }
  )pb");

  // There is just one possible solution, detected by the presolve.
  SatParameters params;
  params.set_max_presolve_iterations(1);
  const CpModelProto mapping_model =
      GetMappingModel(initial_model, SatParameters());
  const CpModelProto expected_mapping_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
  )pb");
  EXPECT_THAT(expected_mapping_model, testing::EqualsProto(mapping_model));
}

TEST(PresolveCpModelTest, RouteConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      routes {
        tails: [ 0, 0, 1, 1, 2, 2 ]
        heads: [ 1, 2, 0, 2, 1, 0 ]
        literals: [ 0, 1, 2, 3, 4, 5 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  // The fixed arcs uniquely force the single route 0 -> 1 -> 2 -> 0 (literals
  // 0, 3, 5 true and 1, 2, 4 false), so PresolveRoutes() clears the
  // fully-specified constraint and all now-unused variables are removed.
  EXPECT_THAT(presolved_model, testing::EqualsProto(CpModelProto()));
}

// The presolve used to fail by removing all arcs incident to node 2 and thus
// node 2 was no longer considered as unreachable.
TEST(PresolveCpModelTest, RouteConstraintWithUnreachableNode) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 0 ] }
    constraints {
      routes {
        tails: [ 0, 0, 2, 1 ]
        heads: [ 1, 2, 1, 0 ]
        literals: [ 0, 1, 1, 0 ]
      }
    }
  )pb");
  ExpectInfeasibleDuringPresolve(initial_model);
}

TEST(PresolveCpModelTest, CircuitConstraintWithDegree2) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: 0
        heads: 0
        literals: 0
        tails: 1
        heads: 1
        literals: 1
        tails: 0
        heads: 1
        literals: 2
        tails: 1
        heads: 0
        literals: 3
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: 0
        heads: 1
        literals: -1
        tails: 1
        heads: 0
        literals: -1
        tails: 0
        heads: 0
        literals: 0
        tails: 1
        heads: 1
        literals: 0
      }
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, UsedToCrash) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 2, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 1, 0 ]
        coeffs: [ 1, -1 ]
        domain: [ 1, 9223372036854775807 ]
      }
    }
    constraints {
      linear {
        vars: 1
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
  )pb");
  ExpectInfeasibleDuringPresolve(initial_model);
}

TEST(PresolveCpModelTest, FixedAllDifferent) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 50 ] }
    variables { domain: [ 3, 3 ] }
    variables { domain: [ 1, 50 ] }
    variables { domain: [ 1, 50 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 2, 4, 50 ] }
    variables { domain: [ 1, 2, 4, 50 ] }
    variables { domain: [ 1, 2, 4, 50 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");

  SatParameters extra_params;
  extra_params.set_symmetry_level(0);
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, extra_params);
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, AllDifferentWithExpressionsSharingVariable) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 50 ] }
    variables { domain: [ 2, 20 ] }
    variables { domain: [ 1, 50 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
        exprs { vars: 1 coeffs: 2 offset: -3 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 50 ] }
    variables { domain: [ 2, 2, 4, 20 ] }
    variables { domain: [ 1, 50 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: -1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 2 offset: -3 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, DetectDifferentVariablesAndAddNoOverlap) {
  CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 91, 905 ] }
    variables { domain: [ 638, 937 ] }
    variables { domain: [ 0, 69 ] }
    variables { domain: [ 575, 930 ] }
    constraints {
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -863, -506 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 569, 909 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -846, -32 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 3 ]
        coeffs: [ -1, 1 ]
        domain: [ -868, -22 ]
      }
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 1, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -839, -300 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 1, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ 310, 330 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 2, 4 ]
        coeffs: [ -1, 1 ]
        domain: [ 275, 292 ]
      }
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 2, 4 ]
        coeffs: [ -1, 1 ]
        domain: [ -362, -123 ]
      }
    }
    solution_hint {
      vars: [ 0, 1, 2, 3, 4 ]
      values: [ 1, 397, 836, 69, 713 ]
    }
  )pb");
  ASSERT_TRUE(SolutionIsFeasible(cp_model, cp_model.solution_hint().values()));

  Model model;
  CpModelProto mapping_model;
  PresolveContext context(&model, &cp_model, &mapping_model);
  std::vector<int> mapping;
  CpModelPresolver presolver(&context, &mapping);
  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.DetectDifferentVariables(), kOk);
  context.WriteVariableDomainsToProto();

  bool has_no_overlap_constraint = false;
  for (const ConstraintProto& constraint : cp_model.constraints()) {
    if (constraint.has_no_overlap()) {
      has_no_overlap_constraint = true;
      break;
    }
  }
  EXPECT_FALSE(has_no_overlap_constraint);
  EXPECT_TRUE(SolutionIsFeasible(cp_model, cp_model.solution_hint().values()));
  EXPECT_EQ(Solve(cp_model).status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, PermutationMandatoryValues) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 1, 4 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
  )pb");

  Model model;
  model.GetOrCreate<SatParameters>()->set_expand_alldiff_constraints(false);
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> mapping;
  PresolveContext context(&model, &presolved_model, &mapping_model);
  PresolveCpModel(&context, &mapping);

  const IntegerVariableProto expected_var = ParseTestProto(R"pb(
    domain: [ 4, 4 ])pb");
  EXPECT_THAT(expected_var, testing::EqualsProto(mapping_model.variables(3)));
}

TEST(PresolveCpModelTest, CircuitCornerCase1) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: [ 1, 2, 0 ]
        heads: [ 2, 0, 1 ]
        literals: [ 0, 1, 2 ]
      }
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_EQ(0, presolved_model.constraints_size());
}

TEST(PresolveCpModelTest, CircuitCornerCase2) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: 0
        heads: 1
        literals: 0
        tails: 1
        heads: 1
        literals: 1
        tails: 0
        heads: 2
        literals: 2
        tails: 2
        heads: 2
        literals: 3
      }
    }
  )pb");

  Model tmp_model;
  EXPECT_EQ(SolveCpModel(initial_model, &tmp_model).status(),
            CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, ObjectiveWithLargeCoefficient) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective: {
      vars: [ 0, 1, 2 ]
      scaling_factor: -1.0
      coeffs: [ -194833170077, -3656800, -19394221124 ]
    }
  )pb");
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective: {
      vars: [ 0, 1, 2 ]
      scaling_factor: -1.0
      coeffs: [ -194833170077, -3656800, -19394221124 ]

      # We simplify the domain.
      domain: [ -214231048001, 0 ]
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, MipSimplificationExample) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 4 ]
        domain: [ 4, 4 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 4 ]
        domain: [ 4, 4 ]
      }
    }
  )pb");
  const CpModelProto mapping_model =
      GetMappingModel(initial_model, SatParameters());
  const CpModelProto expected_mapping_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 1, 1 ] }
  )pb");
  EXPECT_THAT(expected_mapping_model, testing::EqualsProto(mapping_model));
}

TEST(PresolveCpModelTest, TriviallyUnsatCumulative) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 2, 2 ] }  # size
    variables { domain: [ 0, 9 ] }  # end
    variables { domain: [ 2, 2 ] }  # capacity
    variables { domain: [ 5, 5 ] }  # demand
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { vars: 1 coeffs: 1 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      cumulative {
        capacity: { offset: 2 }
        demands: { offset: 5 }
        intervals: [ 0 ]
      }
    }
  )pb");
  ExpectInfeasibleDuringPresolve(initial_model);
}

TEST(PresolveCpModelTest, ZeroDemandCumulative) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 2 }
        demands { offset: 1 }
        demands { offset: 2 }
        demands { offset: 0 }
        intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 2 }
        demands { offset: 1 }
        demands { offset: 2 }
        intervals: [ 0, 1 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CapacityExceedsDemands) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 1 ] }  # optional literal
    variables { domain: [ 7, 8 ] }  # capacity
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { vars: 4 coeffs: 1 }
        demands { offset: 1 }
        demands { offset: 2 }
        demands { offset: 4 }
        intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 1 ] }  # optional literal
    variables { domain: [ 0, 1 ] }  # capacity representative
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CumulativeDivideByGcd) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 1 ] }  # optional literal
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 13 }
        demands { offset: 3 }
        demands { offset: 6 }
        demands { offset: 9 }
        intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 1 ] }  # optional literal
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 4 }
        demands { offset: 1 }
        demands { offset: 2 }
        demands { offset: 3 }
        intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, CumulativeDivideByGcdBug) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    name: "Multi-device peak-memory minimization."
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 13 ] }
    variables { domain: [ 13, 13 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 1 }
        size { offset: 1 }
      }
    }
    constraints {
      enforcement_literal: 3
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 1 }
        size { offset: 1 }
      }
    }
    constraints {
      enforcement_literal: 7
      interval {
        start { vars: 8 coeffs: 1 }
        end { vars: 10 coeffs: 1 }
        size { vars: 9 coeffs: 1 }
      }
    }
    constraints {
      enforcement_literal: 7
      linear {
        vars: [ 8, 9, 10 ]
        coeffs: [ 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: 3
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 7 ]
        coeffs: [ 1, -1 ]
        domain: [ -9223372036854775808, 0 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 8, 0 ]
        coeffs: [ 1, -1 ]
        domain: [ -9223372036854775808, 0 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 11, 10 ]
        coeffs: [ 1, -1 ]
        domain: [ -9223372036854775808, 0 ]
      }
    }
    constraints {
      enforcement_literal: 7
      linear {
        vars: [ 8, 11 ]
        coeffs: [ 1, -1 ]
        domain: [ -9223372036854775808, -1 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 8, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -9223372036854775808, 0 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 6, 10 ]
        coeffs: [ 1, -1 ]
        domain: [ -9223372036854775808, 0 ]
      }
    }
    constraints {
      cumulative {
        capacity { vars: 12 coeffs: 1 }
        intervals: 2
        demands { vars: 13 coeffs: 1 }
      }
    }
    objective { vars: 12 coeffs: 1 }
  )pb");
  const CpSolverResponse response = Solve(initial_model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(13.0, response.objective_value());
}

TEST(PresolveCpModelTest, NonConflictingDemands) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }   # start 0
    variables { domain: [ 2, 6 ] }   # start 1
    variables { domain: [ 4, 8 ] }   # start 2
    variables { domain: [ 8, 10 ] }  # start 3
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      # Fixed interval that creates the potential overload.
      interval {
        start { offset: 5 }
        end { offset: 7 }
        size { offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 2 }
        demands: { offset: 1 }
        demands: { offset: 1 }
        demands: { offset: 1 }
        demands: { offset: 1 }
        demands: { offset: 1 }
        intervals: [ 0, 1, 2, 3, 4 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 2, 6 ] }
    variables { domain: [ 4, 8 ] }
    variables { domain: [ 8, 10 ] }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { offset: 5 }
        end { offset: 7 }
        size { offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 2 }
        intervals: [ 0, 1, 2 ]
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NonConflictingDemandsInTheMiddle) {
  // Initially, all intervals are connected through overlap.
  // Then interval 3 should be removed as it can never cause an overlap.
  // Then the cumulative should be split in 2.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }    # start 0
    variables { domain: [ 0, 4 ] }    # start 1
    variables { domain: [ 0, 5 ] }    # start 2
    variables { domain: [ 6, 9 ] }    # start 3
    variables { domain: [ 10, 15 ] }  # start 4
    variables { domain: [ 11, 15 ] }  # start 5
    variables { domain: [ 11, 15 ] }  # start 6
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 3 coeffs: 1 }
        end { vars: 3 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 6 coeffs: 1 }
        end { vars: 6 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 2 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
        intervals: [ 0, 1, 2, 3, 4, 5, 6 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 6, 9 ] }
    variables { domain: [ 10, 15 ] }
    variables { domain: [ 11, 15 ] }
    variables { domain: [ 11, 15 ] }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        end { vars: 0 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        end { vars: 1 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        end { vars: 2 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 4 coeffs: 1 }
        end { vars: 4 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 5 coeffs: 1 }
        end { vars: 5 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 6 coeffs: 1 }
        end { vars: 6 coeffs: 1 offset: 2 }
        size { offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 2 }
        intervals: [ 0, 1, 2 ]
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
      }
    }
    constraints {
      cumulative {
        capacity { offset: 2 }
        intervals: [ 3, 4, 5 ]
        demands { offset: 1 }
        demands { offset: 1 }
        demands { offset: 1 }
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ConvertToNoOverlap) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 7 ] }  # capacity
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { vars: 3 coeffs: 1 }
        demands { offset: 4 }
        demands { offset: 4 }
        demands { offset: 4 }
        intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 4, 7 ] }  # capacity
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ConvertToNoOverlapVariableDemand) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 4, 6 ] }  # variable demand
    variables { domain: [ 0, 7 ] }  # capacity
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { vars: 4 coeffs: 1 }
        demands { vars: 3 coeffs: 1 }
        demands { vars: 3 coeffs: 1 }
        demands { vars: 3 coeffs: 1 }
        intervals: [ 0, 1, 2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_enumerate_all_solutions(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 4, 6 ] }  # variable demand
    variables { domain: [ 4, 7 ] }  # capacity
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      linear {
        vars: [ 3, 4 ]
        coeffs: [ 1, -1 ]
        domain: [ -3, 0 ]
      }
    }
    constraints { no_overlap { intervals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, NoConvertToNoOverlap) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 7, 8 ] }  # capacity
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { vars: 3 coeffs: 1 }
        demands { offset: 4 }
        demands { offset: 4 }
        demands { offset: 4 }
        intervals: [ 0, 1, 2 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, -1 ]
        domain: [ 7, 17 ]
      }
    }
  )pb");
  SatParameters extra_params;
  extra_params.set_symmetry_level(0);
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, extra_params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 9 ] }  # start
    variables { domain: [ 0, 1 ] }  # capacity
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 2 }
        end { vars: 0 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 1 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      interval {
        start { vars: 2 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 offset: 2 }
      }
    }
    constraints {
      cumulative {
        capacity { vars: 3 coeffs: 1 offset: 7 }
        demands { offset: 4 }
        demands { offset: 4 }
        demands { offset: 4 }
        intervals: [ 0, 1, 2 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, -1 ]
        domain: [ 14, 24 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, ConversionToBoolOr) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 1, 100 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 0, 2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
      domain: [ 0, 3 ]
      scaling_factor: 1
    }
    constraints { bool_or { literals: [ 0, 1, 2 ] } }
    constraints { bool_or { literals: [ -3, -2, -1 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, ConversionToAtMostOnePositive) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, 2, 3 ]
        domain: [ 0, 3 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
      domain: [ 0, 3 ]
      scaling_factor: 1
    }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, ConversionToAtMostOneNegative) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 2, 3 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  // Note that the order of the literal in the constraint do not change.
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
      domain: [ 0, 3 ]
      scaling_factor: 1
    }
    constraints { at_most_one { literals: [ -3, -2, -1 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, ExtractAtMostOne) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 3, 2, 1 ]
        domain: [ 1, 3 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 1, 1, 1 ]
      domain: [ 0, 5 ]
      scaling_factor: 1
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 3, 2, 1 ]
        domain: [ 1, 3 ]
      }
    }
    constraints {
      enforcement_literal: 0
      bool_and { literals: -2 }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, DuplicateLiteralsBoolOr) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
    constraints { bool_or { literals: [ 0, 1, 0, 2 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { exactly_one { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, FalseLiteralBoolXor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2, 3 ] } }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, TrueLiteralBoolXor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2, 3 ] } }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ -1, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, TwoTrueLiteralBoolXor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2, 3, 4 ] } }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, OneActiveLiteralToFalseBoolXor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1 ] } }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 0 ] }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, OneActiveLiteralToTrueBoolXor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2 ] } }
  )pb");
  const CpModelProto presolved_model = GetReducedDomains(initial_model);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1 ] }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, TwoActiveLiteralsAndTrueBoolXor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2 ] } }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, TwoActiveLiteralsAndFalseBoolXor) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2 ] } }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, SetPPCRedundentConstraints) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
    constraints { bool_or { literals: [ 0, 1, 2 ] } }
    constraints { bool_or { literals: [ 0, 1, 2 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { exactly_one { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, SetPPCDominatedConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
    constraints { at_most_one { literals: [ 0, 1, 2, 3 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2, 3 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, LinearRedundantUnderKnapsack) {
  // With sum(x) <= 3, the max activity of the second constraint is 3 * 13 = 39
  // which is below its rhs, so it is redundant. This cannot be detected by
  // looking at the variable domains only (max activity 3 * 46 = 138).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 10, 11, 12, 13 ]
        domain: [ 0, 40 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, LinearNotRedundantUnderKnapsack) {
  // Same as above, but with a smaller rhs. Note that the domain of x3 will be
  // reduced to [0, 2] first, and the max activity under sum(x) <= 3 is then
  // 13 * 2 + 12 = 38 > 37.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 10, 11, 12, 13 ]
        domain: [ 0, 37 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(presolved_model.constraints_size(), 2);
}

TEST(PresolveCpModelTest, LinearWithHoleInRhsNotRedundantUnderKnapsack) {
  // Eliminating singleton variable y (var 4) with domain [0, 10] U [40, 50]
  // leaves a linear constraint with a hole (10, 40) in its rhs. Under
  // sum(x) <= 3, the activity is in [0, 39], which fits inside [rhs.Min(),
  // rhs.Max()] = [0, 50] but spans the hole (10, 40), so the constraint is NOT
  // redundant (deleting it makes postsolve fail when activity is e.g. 39).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 10, 40, 50 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 10, 11, 12, 13, -1 ]
        domain: [ 0, 0 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ -10, -11, -12, -13 ]
    }
  )pb");
  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), -10.0);
  EXPECT_EQ(response.solution(4), 10);
  EXPECT_TRUE(SolutionIsFeasible(
      initial_model, std::vector<int64_t>(response.solution().begin(),
                                          response.solution().end())));
}

TEST(PresolveCpModelTest, LinearWithHoleInRhsRedundantUnderKnapsack) {
  // Even though min_activity == rhs.Min() == 0 and max_activity == rhs.Max() ==
  // 138, rhs has a hole (40, 60). Under sum(x) <= 3, the activity is in
  // [0, 39], which lies completely inside the first interval [0, 40] of rhs, so
  // the second constraint is redundant.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 10, 11, 12, 13 ]
        domain: [ 0, 40, 60, 138 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinearWithMiddleIntervalInRhsUnderKnapsack) {
  // Under 2 <= sum(x) <= 3, the activity of 10*x0 + 11*x1 + 12*x2 + 13*x3 is
  // bounded in [20, 39]. It is redundant when [20, 39] lies inside a middle
  // interval of rhs, and not redundant when 20 falls in a hole.
  const CpModelProto redundant_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 2, 3 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 10, 11, 12, 13 ]
        domain: [ 0, 5, 20, 39, 60, 138 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 2, 3 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveForTest(redundant_model, params),
              EqualsProto(expected_presolved_model));

  CpModelProto non_redundant_model = redundant_model;
  non_redundant_model.mutable_constraints(1)->mutable_linear()->set_domain(2,
                                                                           21);
  EXPECT_GT(PresolveForTest(non_redundant_model, params).constraints_size(), 1);
}

TEST(PresolveCpModelTest,
     LinearRedundantUnderSparsifiedKnapsackInSameIteration) {
  // DetectDominatedLinearConstraints subtracts x0 + x1 + x2 == 2 from
  // x0 + x1 + x2 - 2*x3 - 2*x4 - 2*x5 in [-4, 100], leaving -2*x3 - 2*x4 - 2*x5
  // in [-6, 98] (negative leading coeff and GCD 2). Lazy canonicalization on
  // entry to DetectLinearRedundantUnderKnapsack normalizes it to
  // x3 + x4 + x5 in [0, 3], allowing 10*x3 + 11*x4 + 12*x5 <= 37 (max activity
  // 3 * 12 = 36) to be eliminated in the same presolve iteration.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 2, 2 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5 ]
        coeffs: [ 1, 1, 1, -2, -2, -2 ]
        domain: [ -4, 100 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 10, 11, 12 ]
        domain: [ 0, 37 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_max_presolve_iterations(1);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 2, 2 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
  )pb");
  EXPECT_THAT(PresolveForTest(initial_model, params),
              EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinearRedundantUnderMixedSignFractionalKnapsack) {
  // Knapsack K: 2*x0 + 3*x1 + 2*x2 - 2*x3 - 3*x4 + x5 in [-5, 5], x_i in [0,3].
  //
  // Target C1 (same-sign overlap with K, including equal ratios 5/2 and 9/3):
  //   5*x0 + 9*x1 + 5*x2 - 4*x3 - 9*x4
  // Free activity is [-39, 57]; under K in [-5, 5] the continuous relaxation
  // tightens it to [-25, 20].
  //
  // Target C2 (mixed same-sign and opposite-sign overlap with K):
  //   x0 - 5*x1 - 4*x2 + 4*x3 + 9*x4
  // Free activity is [-27, 42]; under K in [-5, 5] the continuous relaxation
  // tightens it to [-10, 41].
  const CpModelProto base_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5 ]
        coeffs: [ 2, 3, 2, -2, -3, 1 ]
        domain: [ -5, 5 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 5, 9, 5, -4, -9 ]
        domain: [ -25, 20 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1, -5, -4, 4, 9 ]
        domain: [ -10, 41 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);

  // Both C1 and C2 are redundant at the exact fractional bounds.
  EXPECT_EQ(PresolveForTest(base_model, params).constraints_size(), 1);

  // Tightening any of the four bounds by 1 makes that constraint non-redundant.
  {
    CpModelProto m = base_model;
    m.mutable_constraints(1)->mutable_linear()->set_domain(1, 19);
    EXPECT_EQ(PresolveForTest(m, params).constraints_size(), 2);
  }
  {
    CpModelProto m = base_model;
    m.mutable_constraints(1)->mutable_linear()->set_domain(0, -24);
    EXPECT_EQ(PresolveForTest(m, params).constraints_size(), 2);
  }
  {
    CpModelProto m = base_model;
    m.mutable_constraints(2)->mutable_linear()->set_domain(1, 40);
    EXPECT_EQ(PresolveForTest(m, params).constraints_size(), 2);
  }
  {
    CpModelProto m = base_model;
    m.mutable_constraints(2)->mutable_linear()->set_domain(0, -9);
    EXPECT_EQ(PresolveForTest(m, params).constraints_size(), 2);
  }
}

TEST(PresolveCpModelTest, SetPPCFixVariables) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ 0, 1, 2 ] } }
    constraints { at_most_one { literals: [ 0, 1, 2, 3 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { exactly_one { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, DuplicateInAtMostOne) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2, 3, 2 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, CanonicalBinaryVarAndTable) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ -1, -1, 1, 1 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, -1, 1, -1, 2, -1, 2, 1 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 0, 1, 0, 2, 0, 2, 1 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, DuplicateVariablesInTable) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [
          0, 0, 0, 0, 1, -1, 0, 0, 1, 0, 0, 0, 1, -1, 1, 1, 2, -2, 2, 2
        ]
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        values: [ 0, 0, 1, 0, 1, 1, 2, 2 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, CanonicalAffineVar) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0, 2, 2, 4, 4 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 2 ]
        domain: [ 3, 1000 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 1, 10 ] }
    constraints {
      linear {
        vars: [ 1, 0 ]
        coeffs: [ 1, 1 ]
        domain: [ 2, 12 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, IdempotentElement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1, 3, 4 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 5, 5 ]
      }
    }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 0 coeffs: 1 }
        exprs { offset: 1 }
        exprs { offset: 1 }
        exprs { offset: 3 }
        exprs { offset: 3 }
        exprs { offset: 4 }
        exprs { offset: 12 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, AffineElement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 7 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 1 }
        exprs { offset: 2 }
        exprs { offset: 3 }
        exprs { offset: 4 }
        exprs { offset: 5 }
        exprs { offset: 6 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 1, 6 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ -1, -1 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, AffineElementWithScaledBooleanIndex) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0, 3, 3 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 2 }
        exprs { offset: 0 }
        exprs { offset: 0 }
        exprs { offset: 0 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0, 3, 3 ] }
    variables { domain: [ 0, 0, 2, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, -3 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, 2 ]
        domain: [ 2, 2 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, AffineElementWithNonIntegerSlope) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 6 ] }
    variables { domain: [ -2, 2 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 2 }
        exprs { offset: 5 }
        exprs { offset: 6 }
        exprs { offset: 0 }
        exprs { offset: 7 }
        exprs { offset: 8 }
        exprs { offset: -2 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 0, 3, 3, 6, 6 ] }
    variables { domain: [ -2, -2, 0, 0, 2, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 2 ]
        coeffs: [ 1, 3 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -2 ]
        domain: [ -2, -2 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, ReduceDomainsInAutomaton) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1, 3, 3, 6, 10 ] }
    variables { domain: [ 1, 1, 3, 3, 6, 6 ] }
    variables { domain: [ 1, 3, 6, 6 ] }
    constraints {
      automaton {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        transition_tail: [ 4, 1, 1, 1, 2, 3, 4 ]
        transition_head: [ 4, 2, 3, 4, 2, 3, 4 ]
        transition_label: [ 4, 1, 3, 6, 1, 3, 6 ]
        starting_state: 1
        final_states: [ 2, 3, 4 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1, 3, 3, 6, 6 ] }
    variables { domain: [ 1, 1, 3, 3, 6, 6 ] }
    variables { domain: [ 1, 1, 3, 3, 6, 6 ] }
    constraints {
      automaton {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        transition_tail: [ 4, 1, 1, 1, 2, 3, 4 ]
        transition_head: [ 4, 2, 3, 4, 2, 3, 4 ]
        transition_label: [ 4, 1, 3, 6, 1, 3, 6 ]
        starting_state: 1
        final_states: [ 2, 3, 4 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, ReduceDomainsInLargeAutomaton) {
  // Same as ReduceDomainsInAutomaton, but filtered on the compiled automaton,
  // and with a domain that only supports one path, so all variables are fixed
  // to 1 and removed.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 1, 1, 3, 3, 6, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      automaton {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        transition_tail: [ 4, 1, 1, 1, 2, 3, 4 ]
        transition_head: [ 4, 2, 3, 4, 2, 3, 4 ]
        transition_label: [ 4, 1, 3, 6, 1, 3, 6 ]
        starting_state: 1
        final_states: [ 2, 3, 4 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  params.set_max_automaton_size_for_expansion(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    constraints {
      automaton {
        exprs { offset: 1 }
        exprs { offset: 1 }
        exprs { offset: 1 }
        transition_tail: [ 4, 1, 1, 1, 2, 3, 4 ]
        transition_head: [ 4, 2, 3, 4, 2, 3, 4 ]
        transition_label: [ 4, 1, 3, 6, 1, 3, 6 ]
        starting_state: 1
        final_states: [ 2, 3, 4 ]
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, UnsatIntegerLinearConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 7, 6, 5 ]
        domain: [ 1, 4 ]
      }
    }
  )pb");
  ExpectInfeasibleDuringPresolve(initial_model);
}

TEST(PresolveCpModelTest, LinMaxCanBeRemoved) {
  // The target variable is not constraining after simple propagation and not
  // used anywhere else.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -15, 8 ] }
    variables { domain: [ -2, 7 ] }
    variables { domain: [ -4, 11 ] }
    constraints {
      lin_max {
        target: { vars: 0 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs: { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 1, 2 ] } }
  )pb");
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> mapping;
  Model model;
  auto* params = model.GetOrCreate<SatParameters>();
  params->set_permute_variable_randomly(false);
  params->set_cp_model_probing_level(0);
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpModelPresolver presolver(&context, &mapping);
  presolver.Presolve();

  const CpModelProto expected_mapping_model = ParseTestProto(R"pb(
    variables { domain: [ -2, 8 ] }
    variables { domain: [ -2, 7 ] }
    variables { domain: [ -4, 8 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(expected_mapping_model, testing::EqualsProto(mapping_model));
}

TEST(PresolveCpModelTest, LinMaxCannotBeRemoved) {
  // Almost the same as above, but the target of the int_max might constraint
  // the other variable via its lower bound, so we cannot remove it.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ -2, 7 ] }
    variables { domain: [ -4, 11 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ -2, 7 ] }
    variables { domain: [ -4, 8 ] }
    constraints {
      lin_max {
        target: { vars: 0 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs: { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, LinMaxCannotBeRemovedWithHoles) {
  // Almost the same as above, but the target does not contains the inferred
  // domain.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -4, 2, 5, 11 ] }
    variables { domain: [ 0, 2, 4, 8 ] }
    variables { domain: [ -2, 1, 4, 7 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2, 5, 8 ] }
    variables { domain: [ 0, 2, 4, 8 ] }
    variables { domain: [ -2, 1, 4, 7 ] }
    constraints {
      lin_max {
        target: { vars: 0 coeffs: 1 }
        exprs: { vars: 1 coeffs: 1 }
        exprs: { vars: 2 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, DetectVarValueEncoding) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 3 ] }
    constraints {
      enforcement_literal: 0
      linear {
        vars: 1
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: 1
        coeffs: 1
        domain: [ 1, 1, 3, 3 ]
      }
    }
  )pb");
  Model model;
  model.GetOrCreate<SatParameters>()
      ->set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  PresolveContext context(&model, &presolved_model, &mapping_model);
  CpConstraintPresolver presolver(&context);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(0), kOk);
  EXPECT_EQ(presolver.PresolveOneConstraint(1), kOk);
  int encoding_literal = -1;
  EXPECT_TRUE(context.HasVarValueEncoding(1, int64_t{2}, &encoding_literal));
  EXPECT_EQ(encoding_literal, 0);

  std::vector<int> mapping;
  EXPECT_EQ(PresolveCpModel(&context, &mapping), CpSolverStatus::UNKNOWN);
}

TEST(FindDuplicateConstraintsTest, BasicTest) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ -2, 7 ] }
    variables { domain: [ -4, 11 ] }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 2 }
      }
    }
    constraints {
      name: "name are ignored"
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 2 }
      }
    }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 2 }
      }
    }
    constraints {
      lin_max {
        target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 2 }
      }
    }
  )pb");

  TimeLimit time_limit;
  std::vector<std::pair<int, int>> duplicates =
      FindDuplicateConstraints(model, false, true, false, &time_limit);
  EXPECT_THAT(duplicates,
              ::testing::ElementsAre(std::make_pair(1, 0), std::make_pair(2, 0),
                                     std::make_pair(3, 0)));
}

TEST(FindDuplicateConstraintsTest, LinearConstraintParallelToObjective) {
  const CpModelProto model = ParseTestProto(R"pb(
    constraints {
      name: "name are ignored"
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 3, 3, 7 ]
      }
    }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 3, 3, 7 ]
    }
  )pb");

  TimeLimit time_limit;
  std::vector<std::pair<int, int>> duplicates =
      FindDuplicateConstraints(model, false, true, false, &time_limit);
  EXPECT_THAT(duplicates,
              ::testing::ElementsAre(std::make_pair(0, kObjectiveConstraint)));
}

TEST(DetectDuplicateConstraintsTest, DifferentRedundantEnforcement) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 4 ]
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 3, 4, 1 ]
        domain: [ 0, 6 ]
      }
    }
    constraints {
      enforcement_literal: [ 5 ]
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 3, 4, 1 ]
        domain: [ 0, 6 ]
      }
    }
    constraints {
      enforcement_literal: [ 4, 5 ]
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 3, 4, 1 ]
        domain: [ 0, 6 ]
      }
    }
    constraints { bool_or { literals: [ -5, 5 ] } }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 5 ]
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 3, 4, 1 ]
        domain: [ 0, 6 ]
      }
    }
    constraints {
      enforcement_literal: -6
      bool_and { literals: -5 }
    })pb");

  SatParameters params;
  params.set_cp_model_probing_level(2);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);

  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(DetectDuplicateConstraintsTest,
     DifferentEnforcementsSkipsMutatedRepresentative) {
  // Regression test where SAT presolve narrows variable 0 from [1, 4] to [2, 4]
  // without fixing it, and DetectDuplicateConstraintsWithDifferentEnforcements
  // processes four (dup, rep) pairs:
  //   (1, 0): clears enforcement on rep=0, setting NeedsCanonicalization()=true
  //   (3, 2): canonicalizes rep=2 (v0 == 1) into an unenforced bool_or
  //   (4, 0): canonicalizes dup=4 and rep=0, resetting NeedsCanonicalization()
  //   (5, 2): AreEqualIgnoringEnforcement() sees rep=2 is no longer a duplicate
  //           of dup=5 and skips the pair instead of dropping dup=5.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 4 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 4 ]
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 5 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 5 ]
      }
    }
    constraints {
      enforcement_literal: [ 6, 7 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 8, 9 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 5 ]
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 5 ]
      }
    }
    constraints {
      enforcement_literal: [ 10, 11 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ -13 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 2, 4 ]
      }
    }
    constraints { bool_or { literals: [ 4, 5, 12 ] } }
    constraints { bool_or { literals: [ -13, 13, 14 ] } }
    constraints { bool_or { literals: [ -13, 13, -15 ] } }
    constraints { bool_or { literals: [ -13, -14, 14 ] } }
    constraints { bool_or { literals: [ -13, -14, -15 ] } }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 3, 8 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2, 3 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 1, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 4, 5, 6, 7, 8, 9 ]
        coeffs: [ 2, 3, 2, 3, 2, 3 ]
        domain: [ 3, 12 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 10, 11 ]
        coeffs: [ 2, 3, 4 ]
        domain: [ 2, 8 ]
      }
    }
    objective {
      vars: [ 10, 11 ]
      coeffs: [ -2, -1 ]
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  for (const bool keep_symmetry : {false, true}) {
    SCOPED_TRACE(keep_symmetry);
    SatParameters params;
    params.set_cp_model_probing_level(0);
    params.set_symmetry_level(0);
    params.set_keep_symmetry_in_presolve(keep_symmetry);
    const CpSolverResponse response =
        SolveWithParameters(initial_model, params);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
    EXPECT_EQ(response.objective_value(), -2.0);
  }
}

TEST(DetectDuplicateConstraintsTest,
     DifferentEnforcementsRecanonicalizesAfterLoopMutation) {
  // Three enforced copies of v0 == 1:
  //   c0 (rep):  v3 => v0 == 1
  //   c1 (dup1): ~v3 => v0 == 1  (literal -4)
  //   c2 (dup2): v4 => v0 == 1
  // Pair (1, 0) clears enforcement on rep=0, leaving an unenforced unary linear
  // constraint (v0 == 1 while v0 has domain [0, 2]), which must be
  // re-canonicalized before pair (2, 0) is inspected.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 3 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ -4 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 4 ]
      linear {
        vars: [ 0 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 4 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 2, 3, 2 ]
        domain: [ 1, 6 ]
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  SatParameters params;
  params.set_cp_model_probing_level(0);
  params.set_keep_symmetry_in_presolve(true);
  const CpSolverResponse response = SolveWithParameters(initial_model, params);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
  EXPECT_EQ(response.solution(0), 1);
}

TEST(PresolveCpModelTest, EncodingIssue) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0, 2, 2 ] }
    variables { domain: [ 0, 0, 3, 3 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target: { offset: 1 }
        exprs { offset: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 1, 2, 3 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 4 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
        exprs { offset: 2 }
        exprs { offset: 0 }
        exprs { offset: 0 }
      }
    }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 5 coeffs: 1 }
        exprs { vars: 5 coeffs: 1 }
        exprs { offset: 0 }
        exprs { offset: 3 }
        exprs { offset: 0 }
      }
    }
  )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  const CpSolverResponse response = SolveWithParameters(model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

// This test was failing with the wrong optimal.
TEST(PresolveCpModelTest, FailedRandomTest) {
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 7, 7 ] }
    variables { domain: [ -5, 8 ] }
    variables { domain: [ -6, -2 ] }
    variables { domain: [ -8, -2 ] }
    variables { domain: [ -7, -4 ] }
    variables { domain: [ -4, 7 ] }
    constraints {
      linear {
        vars: [ 0, 2, 4, 5 ]
        coeffs: [ -8, 7, -35, 80 ]
        domain: [ -42, -21 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 2, 4, 5 ]
        coeffs: [ 40, -35, 175, -400 ]
        domain: [
          105, 105, 110, 110, 115, 115, 120, 120, 125, 125, 130,
          130, 135, 135, 140, 140, 145, 145, 150, 150, 155, 155,
          160, 160, 165, 165, 170, 170, 175, 175, 180, 180, 185,
          185, 190, 190, 195, 195, 200, 200, 205, 205, 210, 210
        ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 2, 4, 5 ]
        coeffs: [ -8, 7, -35, 80 ]
        domain: [ -42, -21 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 2, 4, 5 ]
        coeffs: [ 40, -35, 175, -400 ]
        domain: [
          105, 105, 110, 110, 115, 115, 120, 120, 125, 125, 130,
          130, 135, 135, 140, 140, 145, 145, 150, 150, 155, 155,
          160, 160, 165, 165, 170, 170, 175, 175, 180, 180, 185,
          185, 190, 190, 195, 195, 200, 200, 205, 205, 210, 210
        ]
      }
    }
    objective {
      vars: [ 3, 1, 2 ]
      coeffs: [ 37, -18, -7 ]
    }
  )pb");
  SatParameters params;
  params.set_log_search_progress(true);
  const CpSolverResponse response = SolveWithParameters(model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), -419);
}

TEST(PresolveCpModelTest, DetectDuplicateVarEqValueEncoding) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 9 ] }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 0, 5, 7, 9 ]
      }
    }
    constraints {
      enforcement_literal: 1
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      enforcement_literal: -2
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 0, 5, 7, 9 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 9 ] }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 6, 6 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 0, 5, 7, 9 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, EqualityWithOnlyTwoOddBooleans) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 99 ] }
    variables { domain: [ 0, 99 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 1, 3, 4, 4 ]
        domain: [ 60, 60 ]
      }
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 15 ] }
    variables { domain: [ 0, 15 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 15, 15 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, DualEquality) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 99 ] }
    variables { domain: [ 0, 99 ] }
    constraints {
      enforcement_literal: 0
      bool_and { literals: 1 }
    }
    # Anything that we don't know how to presolve.
    # TODO(user): could be nice to had a "unknown" constraint for this purpose.
    constraints {
      all_diff {
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ -1, 1, 1, 1 ]
    }
  )pb");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 99 ] }
    variables { domain: [ 0, 99 ] }
    constraints {
      all_diff {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    objective {
      vars: [ 1, 2 ]
      coeffs: [ 1, 1 ]
      scaling_factor: 1
      domain: [ 0, 198 ]
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, EmptyProduct) {
  // A rho shape.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    constraints { int_prod { target: { vars: 0 coeffs: 1 } } }
    constraints { dummy_constraint { vars: [ 0 ] } }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1 ] }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, ElementWithTargetEqualIndex) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 1, 1 ] }  # 0
    variables { domain: [ 0, 4 ] }  # 1 - ok
    variables { domain: [ 3, 7 ] }  # 2
    variables { domain: [ 3, 3 ] }  # 3 - ok
    variables { domain: [ 4, 9 ] }  # 4 - ok
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
        exprs { vars: 5 coeffs: 1 }
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1, 3, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 3, 7 ] }
    variables { domain: [ 4, 9 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 0 coeffs: 1 }
        exprs {}
        exprs { vars: 1 coeffs: 1 }
        exprs {}
        exprs { offset: 3 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, ReduceDomainsInInverse) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      inverse {
        f_expr_direct: { vars: 0 coeffs: 1 }
        f_expr_direct: { vars: 1 coeffs: 1 }
        f_expr_direct: { vars: 2 coeffs: 1 }
        f_expr_inverse: { vars: 3 coeffs: 1 }
        f_expr_inverse: { vars: 4 coeffs: 1 }
        f_expr_inverse: { vars: 5 coeffs: 1 }
      }
    }
  )pb");
  const CpModelProto domains = GetReducedDomains(initial_model);
  const CpModelProto expected_domains = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 0, 2, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
  )pb");
  EXPECT_THAT(expected_domains, testing::EqualsProto(domains));
}

TEST(PresolveCpModelTest, RemoveZeroEventsFromReservoir) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 11 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 10
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        time_exprs { vars: 3 coeffs: 1 }
        active_literals: [ 4, 4, 5, 6 ]
        level_changes: { offset: 3 }
        level_changes: { offset: 0 }
        level_changes: { offset: 3 }
        level_changes: { offset: -2 }
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 11 ] }
    variables { domain: [ 1, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 6
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        active_literals: [ 3, 4, 5 ]
        level_changes: { offset: 3 }
        level_changes: { offset: 3 }
        level_changes: { offset: -2 }
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, RemoveInactiveEventsFromReservoir) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 11 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 10
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        time_exprs { vars: 2 coeffs: 1 }
        time_exprs { vars: 3 coeffs: 1 }
        active_literals: [ 4, 4, 5, 6 ]
        level_changes: { offset: 3 }
        level_changes: { offset: -1 }
        level_changes: { offset: 3 }
        level_changes: { offset: -2 }
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 11 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      reservoir {
        min_level: 0
        max_level: 3
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        active_literals: [ 2, 3 ]
        level_changes: { offset: 3 }
        level_changes: { offset: -2 }
      }
    }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, ReservoirVariableDemandAlwaysFeasible) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 1, 3 ] }
    variables { domain: [ -3, -1 ] }
    constraints { dummy_constraint { vars: [ 0, 1, 2, 3 ] } }
    constraints {
      reservoir {
        min_level: -3
        max_level: 3
        time_exprs { vars: 0 coeffs: 1 }
        time_exprs { vars: 1 coeffs: 1 }
        level_changes { vars: 2 coeffs: 1 }
        level_changes { vars: 3 coeffs: 1 }
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  params.set_cp_model_probing_level(0);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    EXPECT_FALSE(ct.has_reservoir());
  }
}

TEST(PresolveCpModelTest, ReservoirVariableDemandTightensLevelsAndPropagates) {
  // Tighten min_level to reachable sum (-4) while max_level (7) constrains.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 5 ] }
      variables { domain: [ 3, 5 ] }
      variables { domain: [ 3, 5 ] }
      constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
      constraints {
        reservoir {
          min_level: -10
          max_level: 7
          time_exprs { offset: 0 }
          time_exprs { vars: 0 coeffs: 1 }
          time_exprs { offset: 2 }
          level_changes { vars: 1 coeffs: 1 }
          level_changes { vars: 2 coeffs: 1 }
          level_changes { offset: -4 }
        }
      }
    )pb");
    SatParameters params;
    params.set_disable_constraint_expansion(true);
    params.set_cp_model_probing_level(0);
    const CpModelProto presolved_model = PresolveForTest(initial_model, params);
    const ConstraintProto* reservoir_ct = nullptr;
    for (const ConstraintProto& ct : presolved_model.constraints()) {
      if (ct.has_reservoir()) reservoir_ct = &ct;
    }
    ASSERT_NE(reservoir_ct, nullptr);
    EXPECT_EQ(reservoir_ct->reservoir().min_level(), -4);
    EXPECT_EQ(reservoir_ct->reservoir().max_level(), 7);
  }
  // Tighten max_level to reachable sum (10) while min_level (-3) constrains.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 5 ] }
      variables { domain: [ 3, 5 ] }
      variables { domain: [ 3, 5 ] }
      constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
      constraints {
        reservoir {
          min_level: -3
          max_level: 20
          time_exprs { offset: 0 }
          time_exprs { vars: 0 coeffs: 1 }
          time_exprs { offset: 2 }
          level_changes { vars: 1 coeffs: 1 }
          level_changes { vars: 2 coeffs: 1 }
          level_changes { offset: -4 }
        }
      }
    )pb");
    SatParameters params;
    params.set_disable_constraint_expansion(true);
    params.set_cp_model_probing_level(0);
    const CpModelProto presolved_model = PresolveForTest(initial_model, params);
    const ConstraintProto* reservoir_ct = nullptr;
    for (const ConstraintProto& ct : presolved_model.constraints()) {
      if (ct.has_reservoir()) reservoir_ct = &ct;
    }
    ASSERT_NE(reservoir_ct, nullptr);
    EXPECT_EQ(reservoir_ct->reservoir().min_level(), -3);
    EXPECT_EQ(reservoir_ct->reservoir().max_level(), 10);
  }
  // With max_level = 5 and d0, d1 in [3, 5], at t <= 1 level >= 3 + 3 = 6 > 5,
  // so RunPropagatorsForConstraint pushes t1 >= 2.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 5 ] }
      variables { domain: [ 3, 5 ] }
      variables { domain: [ 3, 5 ] }
      constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
      constraints {
        reservoir {
          min_level: -4
          max_level: 5
          time_exprs { offset: 0 }
          time_exprs { vars: 0 coeffs: 1 }
          time_exprs { offset: 2 }
          level_changes { vars: 1 coeffs: 1 }
          level_changes { vars: 2 coeffs: 1 }
          level_changes { offset: -4 }
        }
      }
    )pb");
    SatParameters params;
    params.set_disable_constraint_expansion(true);
    params.set_cp_model_probing_level(0);
    const CpModelProto presolved_model = PresolveForTest(initial_model, params);
    EXPECT_EQ(presolved_model.variables(0).domain(0), 2);
    EXPECT_EQ(presolved_model.variables(0).domain(1), 5);
  }
}

TEST(PresolveCpModelTest, RemoveUnusedEncoding) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 3 ] }
    constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
    constraints {
      enforcement_literal: 0
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: 1
      linear {
        vars: 3
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: 2
      linear {
        vars: 3
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, RemoveUnusedEncodingWithObjective) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    objective {
      vars: [ 3 ]
      coeffs: [ 1 ]
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
    constraints {
      enforcement_literal: 0
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: 1
      linear {
        vars: 3
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: 2
      linear {
        vars: 3
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_use_sat_presolve(false);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { exactly_one { literals: [ 3, 4, 5 ] } }
    constraints {
      enforcement_literal: -4
      bool_and { literals: -1 }
    }
    constraints {
      enforcement_literal: -5
      bool_and { literals: -2 }
    }
    constraints {
      enforcement_literal: -6
      bool_and { literals: -3 }
    }
    objective: {
      vars: [ 3, 5 ]
      coeffs: [ -1, 1 ]
      scaling_factor: 1
      offset: 1
      integer_before_offset: 1
      domain: [ -1, 1 ]
    }
  )pb");
  EXPECT_THAT(presolved_model,
              ModelEqualsIgnoringConstraintsOrder(expected_presolved_model));
}

TEST(PresolveCpModelTest, RemovableEnforcementLiteral) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints { dummy_constraint { vars: [ 1, 2, 3 ] } }
    constraints {
      enforcement_literal: 0
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 5 ]
      }
    }
    constraints {
      enforcement_literal: -1
      linear {
        vars: 1
        coeffs: 1
        domain: [ 4, 7 ]
      }
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 7 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
  )pb");
  EXPECT_THAT(expected_presolved_model, testing::EqualsProto(presolved_model));
}

TEST(PresolveCpModelTest, LinearAndExactlyOne) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 5 ] }
    constraints { exactly_one { literals: [ 0, 1, 2 ] } }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 3, 4, 1 ]
        domain: [ 0, 6 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 4 ] }
    constraints { exactly_one { literals: [ 0, 1, 2 ] } }
    constraints {
      linear {
        vars: [ 1, 2, 3 ]
        coeffs: [ 1, 2, 1 ]
        domain: [ 0, 4 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinearAndAtMostOnePropagation) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 50 ] }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 3, 4, -1 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  // Not only we need to consider the pair of constraint to know that the
  // last variable is <= 4, but once we know that, we can extract the variable
  // with coefficient 4 as an enforcement literal.
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      enforcement_literal: -3
      linear {
        vars: [ 0, 1, 3 ]
        coeffs: [ 2, 3, -1 ]
        domain: [ 0, 5 ]
      }
    }
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, LinMaxWithBoolean) {
  const int num_vars = 5;
  const int max_value = 4;
  absl::BitGen random;

  for (int runs = 0; runs < 1000; ++runs) {
    // Create num_vars variable that are either fixed or have two values.
    CpModelProto cp_model;
    for (int i = 0; i < num_vars; ++i) {
      FillDomainInProto(
          Domain::FromValues({absl::Uniform<int>(random, 0, max_value + 1),
                              absl::Uniform<int>(random, 0, max_value + 1)}),
          cp_model.add_variables());
    }

    // We randomize the variable to have duplicates.
    LinearArgumentProto* lin_max =
        cp_model.add_constraints()->mutable_lin_max();
    lin_max->mutable_target()->add_vars(
        absl::Uniform<int>(random, 0, num_vars));
    lin_max->mutable_target()->add_coeffs(1);
    for (int i = 0; i < absl::Uniform<int>(random, 0, num_vars); ++i) {
      LinearExpressionProto* expr = lin_max->add_exprs();
      expr->add_vars(absl::Uniform<int>(random, 0, num_vars));
      expr->add_coeffs(1);
    }

    int num_solutions_without_presolve = 0;
    {
      Model model;
      SatParameters parameters;
      parameters.set_enumerate_all_solutions(true);
      parameters.set_keep_all_feasible_solutions_in_presolve(true);
      parameters.set_cp_model_presolve(false);
      parameters.set_log_search_progress(true);
      model.Add(NewSatParameters(parameters));
      model.Add(NewFeasibleSolutionObserver(
          [&](const CpSolverResponse&) { num_solutions_without_presolve++; }));
      SolveCpModel(cp_model, &model);
    }

    int num_solutions_with_presolve = 0;
    {
      Model model;
      SatParameters parameters;
      parameters.set_enumerate_all_solutions(true);
      parameters.set_keep_all_feasible_solutions_in_presolve(true);
      parameters.set_log_search_progress(true);
      model.Add(NewSatParameters(parameters));
      model.Add(NewFeasibleSolutionObserver(
          [&](const CpSolverResponse&) { num_solutions_with_presolve++; }));
      SolveCpModel(cp_model, &model);
    }

    // Note that the solution are checked by the checker, so there is not really
    // any need to compare that we get exactly the same ones.
    ASSERT_EQ(num_solutions_with_presolve, num_solutions_without_presolve)
        << ProtobufDebugString(cp_model);
  }
}

TEST(PresolveCpModelTest, Bug174584992) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -288230376151711744, 262144 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      name: "T"
      linear {
        vars: [ 1, 0 ]
        coeffs: [ 1, 2 ]
      }
    }
  )pb");

  Model tmp_model;
  EXPECT_EQ(SolveCpModel(initial_model, &tmp_model).status(),
            CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, DetectInfeasibilityDuringMerging) {
  ExpectInfeasibleDuringPresolve(ParseTestProto(R"pb(
    variables { domain: [ -100, 100 ] }
    variables { domain: [ -100, 100 ] }
    variables { domain: [ -100, 100 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 2, 3 ]
        domain: [ 11, 20 ]
      }
    }
  )pb"));
}

TEST(PresolveCpModelTest, DetectEncodingFromLinear) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -100, 100 ] }
    constraints { exactly_one { literals: [ 0, 1, 2, 3, 4 ] } }
    constraints {
      linear {
        vars: [ 0, 1, 3, 4, 5 ]
        coeffs: [ 1, 7, -2, 4, 1 ]
        domain: [ 10, 10 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  IntegerVariableProto expected_proto;
  FillDomainInProto(Domain::FromValues({3, 6, 9, 10, 12}), &expected_proto);
  // The values are 10, 10-1, 10-7, 10+2, and 10-4.
  EXPECT_THAT(presolved_model.variables(),
              testing::Contains(testing::EqualsProto(expected_proto)));
}

TEST(PresolveCpModelTest, ReplaceNonEqual) {
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 2, 4, 6 ]
      }
    }
  )pb");
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      linear {
        vars: 0
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: -3
      linear {
        vars: 0
        coeffs: 1
        domain: [ 1, 3 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: 1
        coeffs: 1
        domain: [ 3, 3 ]
      }
    }
    constraints {
      enforcement_literal: -4
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 2 ]
      }
    }
    constraints {
      enforcement_literal: 4
      linear {
        vars: 0
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: -5
      linear {
        vars: 0
        coeffs: 1
        domain: [ 0, 0, 2, 3 ]
      }
    }
    constraints {
      enforcement_literal: 5
      linear {
        vars: 1
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
    constraints {
      enforcement_literal: -6
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 1, 3, 3 ]
      }
    }
    constraints {
      enforcement_literal: 6
      linear {
        vars: 0
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
    constraints {
      enforcement_literal: -7
      linear {
        vars: 0
        coeffs: 1
        domain: [ 0, 1, 3, 3 ]
      }
    }
    constraints {
      enforcement_literal: 7
      linear {
        vars: 1
        coeffs: 1
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: -8
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 0, 2, 3 ]
      }
    }
    constraints {
      enforcement_literal: 8
      linear {
        vars: 0
        coeffs: 1
        domain: [ 3, 3 ]
      }
    }
    constraints {
      enforcement_literal: -9
      linear {
        vars: 0
        coeffs: 1
        domain: [ 0, 2 ]
      }
    }
    constraints {
      enforcement_literal: 9
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: -10
      linear {
        vars: 1
        coeffs: 1
        domain: [ 1, 3 ]
      }
    }
    constraints {
      enforcement_literal: 2
      bool_and { literals: -4 }
    }
    constraints {
      enforcement_literal: 4
      bool_and { literals: -6 }
    }
    constraints {
      enforcement_literal: 6
      bool_and { literals: -8 }
    }
    constraints {
      enforcement_literal: 8
      bool_and { literals: -10 }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, OrToolsIssue2924) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1000 ] }  # This lower bound caused issues.
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 0, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 80, 100, 120, -1 ]
        domain: [ 95, 95 ]
      }
    }
    objective {
      vars: [ 3 ]
      coeffs: [ 1 ]
    }
  )pb");
  SatParameters params;
  params.set_log_search_progress(true);
  EXPECT_EQ(SolveWithParameters(initial_model, params).status(),
            CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, AtMostOneAndLinear) {
  // Using the at most one, the linear constraint will be always true.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 4 ] }  # variable 4
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 4 ]
        coeffs: [ 1, 1, 1, 1 ]
        domain: [ 0, 5 ]
      }
    }
    constraints { at_most_one { literals: [ 0, 1, 2, 5 ] } }
  )pb");

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 0, 1, 2, 5 ] } }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest,
     AtMostOneAndLinearExtractsAndKeepsMultiEnforcedIntsGrouped) {
  // With AMO(x0..x7), setting any x_i = 1 makes 2*b0 + 3*b1 + 2*y0 + 3*y1 +
  // 4*y2 + 5*y3 - 33*sum(x_i) <= 0 trivially satisfied (max positive activity
  // is 5 + 2*(2 + 3 + 4 + 5) = 33). ProcessAtMostOneAndLinear extracts
  // [~x0..~x7] as enforcement literals, and PropagateDomainsInLinear keeps all
  // 6 remaining variables grouped in a single normalized linear equality
  // instead of splitting across 8 enforcement literals.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13 ]
        coeffs: [ -33, -33, -33, -33, -33, -33, -33, -33, 2, 3, 2, 3, 4, 5 ]
        domain: [ -264, 0 ]
      }
    }
    constraints { at_most_one { literals: [ 0, 1, 2, 3, 4, 5, 6, 7 ] } }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  int num_grouped_int_linears = 0;
  int num_linear1 = 0;
  int num_bool_and = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kBoolAnd) ++num_bool_and;
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    if (ct.linear().vars_size() == 1) ++num_linear1;
    if (ct.linear().vars_size() == 6) {
      ++num_grouped_int_linears;
      EXPECT_EQ(ct.enforcement_literal_size(), 8);
      EXPECT_THAT(ct.linear().coeffs(), testing::ElementsAre(1, 1, 1, 1, 1, 1));
      EXPECT_THAT(ct.linear().domain(), testing::ElementsAre(0, 0));
    }
  }
  EXPECT_EQ(num_bool_and, 0);
  EXPECT_EQ(num_linear1, 0);
  EXPECT_EQ(num_grouped_int_linears, 1);

  int num_solutions_without_presolve = 0;
  {
    Model model;
    SatParameters solve_params = params;
    solve_params.set_enumerate_all_solutions(true);
    solve_params.set_cp_model_presolve(false);
    model.Add(NewSatParameters(solve_params));
    model.Add(NewFeasibleSolutionObserver(
        [&](const CpSolverResponse&) { ++num_solutions_without_presolve; }));
    SolveCpModel(initial_model, &model);
  }
  int num_solutions_with_presolve = 0;
  {
    Model model;
    SatParameters solve_params = params;
    solve_params.set_enumerate_all_solutions(true);
    model.Add(NewSatParameters(solve_params));
    model.Add(NewFeasibleSolutionObserver(
        [&](const CpSolverResponse&) { ++num_solutions_with_presolve; }));
    SolveCpModel(initial_model, &model);
  }
  EXPECT_EQ(num_solutions_without_presolve, 2593);
  EXPECT_EQ(num_solutions_with_presolve, num_solutions_without_presolve);
}

TEST(PresolveCpModelTest, AtMostOneAndLinearExtractsWhenCollapsingToClause) {
  // 3*x0 + 3*x1 + y0 + y1 + y2 - z0 - z1 - z2 >= 2 with AMO(y0, y1, y2) and
  // AMO(z0, z1, z2): without the AMOs neither extraction nor infeasibility is
  // visible, whereas with the AMOs x0 = 1 or x1 = 1 makes min activity >= 2
  // (trivial) and x0 = x1 = 0 makes max activity <= 1 < 2 (infeasible), so the
  // linear constraint collapses to the single clause x0 OR x1.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4, 5, 6, 7 ]
        coeffs: [ 3, 3, 1, 1, 1, -1, -1, -1 ]
        domain: [ 2, 9 ]
      }
    }
    constraints { at_most_one { literals: [ 2, 3, 4 ] } }
    constraints { at_most_one { literals: [ 5, 6, 7 ] } }
  )pb");

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 2, 3, 4 ] } }
    constraints { at_most_one { literals: [ 5, 6, 7 ] } }
    constraints {
      enforcement_literal: -2
      bool_and { literals: [ 0 ] }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest,
     AtMostOneAndLinearCanonicalizesSubstitutedVarBeforeExtractingLiteral) {
  // Within a single ProcessAtMostOneAndLinear pass:
  // 1. With AMO(b0, b1, b2), 2*(b0 + b1 + b2) - x >= 2 tightens x from [-1, 1]
  //    to [-1, 0].
  // 2. b0 => b1 + x + w != 2 simplifies via AMO(b0, b1, b2) (b0 => b1 = 0) to
  //    the size-2 disequality b0 => x + w != 2, whose PresolveSmallLinear call
  //    canonicalizes x[-1, 0] = y[0, 1] - 1 (offset = -1).
  // 3. 2*(b0 + b1 + b2) + x >= 2 then fixes x to 0 (and y to 1), making
  //    CanBeUsedAsLiteral(x) true while x is no longer its own representative.
  // 4. Lazy canonicalization must substitute x out of
  //    b0 + b1 + b2 + 2*x + z <= 3 before ProcessOneLinearWithAmo can extract x
  //    as an enforcement literal.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }   # 0: b0
    variables { domain: [ 0, 1 ] }   # 1: b1
    variables { domain: [ 0, 1 ] }   # 2: b2
    variables { domain: [ -1, 1 ] }  # 3: x
    variables { domain: [ 0, 2 ] }   # 4: w
    variables { domain: [ 0, 2 ] }   # 5: z
    constraints { at_most_one { literals: [ 0, 1, 2 ] } }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 2, 2, -1 ]
        domain: [ 2, 7 ]
      }
    }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: [ 1, 3, 4 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ -2, 1, 3, 4 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 2, 2, 1 ]
        domain: [ 2, 7 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 5 ]
        coeffs: [ 1, 1, 1, 2, 1 ]
        domain: [ -10, 3 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");

  Model no_presolve_model;
  SatParameters no_presolve_params = params;
  no_presolve_params.set_enumerate_all_solutions(true);
  no_presolve_params.set_cp_model_presolve(false);
  int num_solutions_without_presolve = 0;
  no_presolve_model.Add(NewSatParameters(no_presolve_params));
  no_presolve_model.Add(NewFeasibleSolutionObserver(
      [&](const CpSolverResponse&) { ++num_solutions_without_presolve; }));
  SolveCpModel(initial_model, &no_presolve_model);

  Model model;
  SatParameters solve_params = params;
  solve_params.set_enumerate_all_solutions(true);
  int num_solutions_with_presolve = 0;
  model.Add(NewSatParameters(solve_params));
  model.Add(NewFeasibleSolutionObserver(
      [&](const CpSolverResponse&) { ++num_solutions_with_presolve; }));
  SolveCpModel(initial_model, &model);

  EXPECT_GT(num_solutions_without_presolve, 0);
  EXPECT_EQ(num_solutions_with_presolve, num_solutions_without_presolve);
}

TEST(PresolveCpModelTest, AtMostOneWithSingleton) {
  // Using the at most one, the linear constraint will be always true.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 100 ] }
    variables { domain: [ 0, 100 ] }
    variables { domain: [ 0, 100 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1534, 5646, 4564, 145, 178 ]
        domain: [ 47888, 53888 ]
      }
    }
    constraints { at_most_one { literals: [ 3, 4, 5 ] } }
    objective {
      vars: [ 0, 1, 2, 3, 4, 5 ]
      coeffs: [ 1534, 5646, 4564, -878, -787, -874 ]
    }
  )pb");

  // We transform the at most one to exactly one and then shift the cost to
  // the other variable so we can remove a singleton.
  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 32 ] }
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 11 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1534, 5646, 4564, 145, 178 ]
        domain: [ 47888, 53888 ]
      }
    }
    constraints {
      enforcement_literal: 3
      bool_and { literals: [ -5 ] }
    }
    objective {
      scaling_factor: 1
      offset: -874
      integer_before_offset: -874
      vars: [ 0, 1, 2, 3, 4 ]
      coeffs: [ 1534, 5646, 4564, -4, 87 ]
      domain: [ -4, 150193 ]
    }
  )pb");

  SatParameters params;
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, PresolveDiophantinePreservesSolutionHint) {
  // Diophantine equation: https://miplib.zib.de/instance_details_ej.html.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 10000000 ] }
    variables { domain: [ 0, 10000000 ] }
    variables { domain: [ 0, 10000000 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 31013, -41014, -51015 ]
        domain: [ 0, 0 ]
      }
    }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
    }
    solution_hint {
      vars: [ 0, 1, 2 ]
      values: [ 25508, 1, 15506 ]
    }
  )pb");

  SatParameters params;
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  ASSERT_EQ(presolved_model.solution_hint().vars_size(),
            presolved_model.variables_size());
  std::vector<int64_t> solution_hint(presolved_model.variables_size());
  for (int i = 0; i < presolved_model.solution_hint().vars_size(); ++i) {
    solution_hint[presolved_model.solution_hint().vars(i)] =
        presolved_model.solution_hint().values(i);
  }
  EXPECT_TRUE(SolutionIsFeasible(presolved_model, solution_hint));
}

TEST(PresolveCpModelTest, SolveDiophantine) {
  // Diophantine equation: https://miplib.zib.de/instance_details_ej.html.
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 10000000 ] }
    variables { domain: [ 0, 10000000 ] }
    variables { domain: [ 0, 10000000 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 31013, -41014, -51015 ]
        domain: [ 0, 0 ]
      }
    }
    objective {
      vars: [ 0 ]
      coeffs: [ 1 ]
    }
  )pb");

  SatParameters params;
  params.set_cp_model_presolve(true);
  params.set_num_workers(1);
  // Should solve in < .01 second. Note that deterministic time is not
  // completely accurate.
  params.set_max_deterministic_time(.001);
  const CpSolverResponse response_with =
      SolveWithParameters(model_proto, params);

  EXPECT_EQ(response_with.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response_with.solution(0), 25508);

  // Does not solve without presolving.
  params.set_cp_model_presolve(false);
  const CpSolverResponse response_without =
      SolveWithParameters(model_proto, params);
  EXPECT_NE(response_without.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, IncompatibleLinear) {
  // a <=> x <= y
  // b <=> x >= y
  // a => not(b)
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 6 ] }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ -6, 0 ]
      }
    }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 1, 6 ]
      }
    }
    constraints {
      enforcement_literal: [ 1 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 6 ]
      }
    }
    constraints {
      enforcement_literal: [ -2 ]
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ -6, -1 ]
      }
    }
    constraints {
      enforcement_literal: 0
      bool_and { literals: [ -2 ] }
    }
  )pb");

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 6 ] }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ -6, -1 ]
      }
    }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ 1, 6 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, SearchStrategySurvivePresolve) {
  const CpModelProto proto = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }  # x
    variables { domain: [ 3, 8 ] }   # y
    search_strategy {
      exprs: { vars: 1 coeffs: 1 }
      exprs: { vars: 0 coeffs: -1 }
      domain_reduction_strategy: SELECT_MAX_VALUE
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(proto, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(proto));
}

TEST(PresolveCpModelTest, AmoRectangle) {
  // We need a large rectangle, so we generate this by hand.
  CpModelProto model;
  for (int i = 0; i < 100; ++i) {
    auto* var = model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
  }
  for (int i = 0; i < 10; ++i) {
    auto* var = model.add_variables();
    var->add_domain(0);
    var->add_domain(5);
  }
  {
    auto* amo = model.add_constraints()->mutable_at_most_one();
    for (int i = 0; i < 100; ++i) amo->add_literals(i);
  }
  {
    auto* linear = model.add_constraints()->mutable_linear();
    for (int i = 0; i < 100; ++i) {
      linear->add_vars(i);
      linear->add_coeffs(1);
    }
    linear->add_vars(100);
    linear->add_coeffs(1);
    linear->add_vars(101);
    linear->add_coeffs(1);
    linear->add_domain(0);
    linear->add_domain(5);
  }
  {
    auto* linear = model.add_constraints()->mutable_linear();
    for (int i = 0; i < 100; ++i) {
      linear->add_vars(i);
      linear->add_coeffs(3);
    }
    linear->add_vars(102);
    linear->add_coeffs(1);
    linear->add_vars(103);
    linear->add_coeffs(1);
    linear->add_domain(0);
    linear->add_domain(5);
  }
  {
    auto* linear = model.add_constraints()->mutable_linear();
    for (int i = 0; i < 100; ++i) {
      linear->add_vars(i);
      linear->add_coeffs(-2);
    }
    linear->add_vars(104);
    linear->add_coeffs(1);
    linear->add_vars(105);
    linear->add_coeffs(1);
    linear->add_domain(0);
    linear->add_domain(5);
  }

  CpModelProto expected_presolved_model;
  for (int i = 0; i < 100; ++i) {
    auto* var = expected_presolved_model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
  }
  for (int i = 0; i < 10; ++i) {
    auto* var = expected_presolved_model.add_variables();
    var->add_domain(0);
    var->add_domain(5);
  }
  {
    // New new variable.
    auto* var = expected_presolved_model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
  }
  {
    auto* linear = expected_presolved_model.add_constraints()->mutable_linear();
    linear->add_vars(100);
    linear->add_coeffs(1);
    linear->add_vars(101);
    linear->add_coeffs(1);
    linear->add_vars(110);
    linear->add_coeffs(1);
    linear->add_domain(0);
    linear->add_domain(5);
  }
  {
    auto* linear = expected_presolved_model.add_constraints()->mutable_linear();
    linear->add_vars(102);
    linear->add_coeffs(1);
    linear->add_vars(103);
    linear->add_coeffs(1);
    linear->add_vars(110);
    linear->add_coeffs(3);
    linear->add_domain(0);
    linear->add_domain(5);
  }
  {
    auto* linear = expected_presolved_model.add_constraints()->mutable_linear();
    linear->add_vars(104);
    linear->add_coeffs(1);
    linear->add_vars(105);
    linear->add_coeffs(1);
    linear->add_vars(110);
    linear->add_coeffs(-2);
    linear->add_domain(0);
    linear->add_domain(5);
  }
  {
    auto* exo =
        expected_presolved_model.add_constraints()->mutable_exactly_one();
    exo->add_literals(NegatedRef(110));
    for (int i = 0; i < 100; ++i) exo->add_literals(i);
  }

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_presolved_model));
}

TEST(PresolveCpModelTest, PreserveHints) {
  const CpModelProto input_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 1, 4, 4 ] }
    variables { domain: [ 0, 0, 3, 3, 9, 9 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 10 ]
      }
    }
    solution_hint {
      vars: [ 0, 1 ]
      values: [ 1, 9 ]
    }
  )pb");

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1, 3, 3 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 2
      linear {
        vars: 1
        coeffs: 1
        domain: [ 3, 3 ]
      }
    }
    constraints {
      enforcement_literal: -3
      linear {
        vars: 1
        coeffs: 1
        domain: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: 0
      bool_and { literals: -3 }
    }
    solution_hint {
      vars: [ 0, 1, 2 ]
      values: [ 0, 3, 1 ]
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  CpModelProto presolved_model = PresolveForTest(input_model, params);
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, DuplicateColumns) {
  CpModelProto presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 1, 2, 3 ] } }
    constraints {
      linear {
        vars: [ 0, 2, 3 ]
        coeffs: [ 1, 2, 2 ]
        domain: [ 1, 10 ]
      }
    }
  )pb");

  Model model;
  CpModelProto mapping_model;
  PresolveContext context(&model, &presolved_model, &mapping_model);
  std::vector<int> mapping;
  CpModelPresolver presolver(&context, &mapping);

  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  EXPECT_EQ(presolver.DetectDuplicateColumns(), kOk);
  context.WriteVariableDomainsToProto();

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { at_most_one { literals: [ 1, 4 ] } }
    constraints {
      linear {
        vars: [ 0, 4 ]
        coeffs: [ 1, 2 ]
        domain: [ 1, 10 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, DuplicateColumnsWithObjectiveAndUniqueColumns) {
  CpModelProto presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 2, 2, 2, 3 ]
        domain: [ 1, 20 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3 ]
      coeffs: [ 5, 5, 6, 5 ]
    }
  )pb");

  Model model;
  CpModelProto mapping_model;
  PresolveContext context(&model, &presolved_model, &mapping_model);
  std::vector<int> mapping;
  CpModelPresolver presolver(&context, &mapping);

  EXPECT_EQ(context.InitializeNewDomains(), kOk);
  context.ReadObjectiveFromProto();
  EXPECT_EQ(presolver.DetectDuplicateColumns(), kOk);
  context.WriteVariableDomainsToProto();
  context.WriteObjectiveToProto();

  const CpModelProto expected_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 2, 3, 4 ]
        coeffs: [ 2, 3, 2 ]
        domain: [ 1, 20 ]
      }
    }
    objective {
      vars: [ 2, 3, 4 ]
      coeffs: [ 6, 5, 5 ]
      scaling_factor: 1
      domain: [ -9223372036854775808, 9223372036854775807 ]
    }
  )pb");
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));

  // Running again finds no duplicates and takes the early-exit path.
  EXPECT_EQ(presolver.DetectDuplicateColumns(), kOk);
  context.WriteVariableDomainsToProto();
  context.WriteObjectiveToProto();
  EXPECT_THAT(presolved_model, testing::EqualsProto(expected_model));
}

TEST(PresolveCpModelTest, TrivialAfterPresolveWithVariousOffsets) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 0 ] }
    variables { domain: [ 1, 1 ] }
    floating_point_objective {
      vars: [ 0, 2 ]
      coeffs: [ 1, 1 ]
      maximize: true
    }
  )pb");

  const CpSolverResponse response = Solve(initial_model);

  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 2);
}

TEST(PresolveCpModelTest, EmptyDomain) {
  // The model checker doesn't allow empty domains, but we still might generate
  // them in LNS.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [] }
  )pb");

  PresolveForTest(initial_model, SatParameters(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveCpModelTest, CanonicalizeAndRemapRoutesConstraintNodeVariables) {
  // A complete graph with 3 nodes and the following arcs:
  // 0 --l0-> 1 --l2-> 2 --l4-> 0
  // 0 <-l1-- 1 <-l3-- 2 <-l5-- 0
  //
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    # unused, should be removed.
    variables { domain: [ 0, 0 ] }
    # fixed value, should be removed.
    variables { domain: [ 5, 5 ] }
    variables { domain: [ 0, 10 ] }
    # should be replaced with an affine representative in [0, 4]
    variables { domain: [ 0, 0, 2, 2, 4, 4, 6, 6, 8, 8 ] }
    constraints {
      routes {
        tails: [ 0, 1, 1, 2, 2, 0 ]
        heads: [ 1, 0, 2, 1, 0, 2 ]
        literals: [ 0, 1, 2, 3, 4, 5 ]
        dimensions: {
          exprs {
            vars: [ 7 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 8 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 9 ]
            coeffs: [ 1 ]
          }
        }
      }
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: [ 7, 8 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      enforcement_literal: 1
      linear {
        vars: [ 8, 7 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      enforcement_literal: 2
      linear {
        vars: [ 8, 9 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 9, 8 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      enforcement_literal: 4
      linear {
        vars: [ 9, 7 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 10 ]
      }
    }
    constraints {
      enforcement_literal: 5
      linear {
        vars: [ 7, 9 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 10 ]
      }
    }
  )pb");

  SatParameters params;
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 8 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      routes {
        tails: [ 1, 2, 0, 2, 0, 1 ]
        heads: [ 2, 1, 1, 0, 2, 0 ]
        literals: [ -2, -1, 0, 0, 1, 1 ]
        dimensions: {
          exprs { offset: 5 }
          exprs {
            vars: [ 2 ]
            coeffs: [ 1 ]
          }
          exprs {
            vars: [ 3 ]
            coeffs: [ 2 ]
          }
        }
      }
    }
    # ... more constraints (omitted) ...
  )pb");
  EXPECT_THAT(presolved_model.variables(),
              testing::Pointwise(testing::EqualsProto(),
                                 expected_presolved_model.variables()));
  EXPECT_THAT(presolved_model.constraints(0),
              testing::EqualsProto(expected_presolved_model.constraints(0)));
}

TEST(PresolveCpModelTest, InnerObjectiveLowerBound) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ -1647, 504, 3054, 3054 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 2, 1 ]
        domain: [ 10, 10 ]
      }
    }
    objective {
      vars: 1
      coeffs: 2
      domain: [ 8, 10 ]
    }
  )pb");

  const CpSolverResponse r = Solve(initial_model);
  EXPECT_EQ(r.inner_objective_lower_bound(), 8);
}

TEST(PresolveCpModelTest, ModelWithoutVariables) {
  const CpModelProto cp_model = ParseTestProto(
      R"pb(
        constraints {
          all_diff {
            exprs { offset: 1 }
            exprs { offset: 2 }
          }
        }
      )pb");

  SatParameters params;
  params.set_log_search_progress(true);
  params.set_debug_crash_if_presolve_breaks_hint(true);
  params.set_cp_model_presolve(false);

  CpSolverResponse response = SolveWithParameters(cp_model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveCpModelTest, SetUnionChainWithEmptySetsCollapsesInOneLoop) {
  for (const bool reverse_implication_order : {false, true}) {
    CpModelProto model;
    auto new_bool = [&]() {
      const int v = model.variables_size();
      auto* var = model.add_variables();
      var->add_domain(0);
      var->add_domain(1);
      return v;
    };
    const int false_var = model.variables_size();
    {
      auto* var = model.add_variables();
      var->add_domain(0);
      var->add_domain(0);
    }

    constexpr int kChainLength = 50;
    int prev_u = new_bool();
    for (int t = 0; t < kChainLength; ++t) {
      const int next_u = new_bool();
      if (reverse_implication_order) {
        // [~prev_u, ~false_var] => ~next_u
        auto* c3 = model.add_constraints();
        c3->add_enforcement_literal(NegatedRef(prev_u));
        c3->add_enforcement_literal(NegatedRef(false_var));
        c3->mutable_bool_and()->add_literals(NegatedRef(next_u));
      }
      // prev_u => next_u
      auto* c1 = model.add_constraints();
      c1->add_enforcement_literal(prev_u);
      c1->mutable_bool_and()->add_literals(next_u);
      // false_var => next_u
      auto* c2 = model.add_constraints();
      c2->add_enforcement_literal(false_var);
      c2->mutable_bool_and()->add_literals(next_u);
      if (!reverse_implication_order) {
        // [~prev_u, ~false_var] => ~next_u
        auto* c3 = model.add_constraints();
        c3->add_enforcement_literal(NegatedRef(prev_u));
        c3->add_enforcement_literal(NegatedRef(false_var));
        c3->mutable_bool_and()->add_literals(NegatedRef(next_u));
      }
      prev_u = next_u;
    }
    model.mutable_objective()->add_vars(prev_u);
    model.mutable_objective()->add_coeffs(1);

    SatParameters params;
    params.set_cp_model_probing_level(0);
    const CpModelProto presolved = PresolveForTest(model, params);
    EXPECT_EQ(presolved.variables_size(), 0);
  }
}

TEST(PresolveCpModelTest, BoolAndPairwiseDuplicateAndContrapositive) {
  for (const bool contrapositive : {false, true}) {
    for (const bool multi_literal_other : {false, true}) {
      CpModelProto model;
      auto new_bool = [&]() {
        const int v = model.variables_size();
        auto* var = model.add_variables();
        var->add_domain(0);
        var->add_domain(1);
        return v;
      };
      const int a = new_bool();
      const int b = new_bool();
      const int c = new_bool();
      const int d = new_bool();

      // Keep variables non-singleton via bool_xor constraints.
      auto* xor1 = model.add_constraints()->mutable_bool_xor();
      xor1->add_literals(a);
      xor1->add_literals(c);
      xor1->add_literals(d);
      auto* xor2 = model.add_constraints()->mutable_bool_xor();
      xor2->add_literals(b);
      xor2->add_literals(c);
      xor2->add_literals(d);

      // a => b
      auto* c1 = model.add_constraints();
      c1->add_enforcement_literal(a);
      c1->mutable_bool_and()->add_literals(b);

      // Duplicate (a => b) or contrapositive (~b => ~a), optionally with an
      // extra RHS literal.
      auto* c2 = model.add_constraints();
      if (contrapositive) {
        c2->add_enforcement_literal(NegatedRef(b));
        c2->mutable_bool_and()->add_literals(NegatedRef(a));
      } else {
        c2->add_enforcement_literal(a);
        c2->mutable_bool_and()->add_literals(b);
      }
      if (multi_literal_other) {
        c2->mutable_bool_and()->add_literals(d);
      }

      SatParameters params;
      params.set_cp_model_probing_level(0);
      params.set_max_presolve_iterations(1);
      const CpModelProto presolved = PresolveForTest(model, params);
      int num_bool_and = 0;
      for (const ConstraintProto& ct : presolved.constraints()) {
        if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
          ++num_bool_and;
        }
      }
      if (!multi_literal_other) {
        EXPECT_EQ(num_bool_and, 1) << "contrapositive=" << contrapositive;
      } else if (contrapositive) {
        EXPECT_LE(num_bool_and, 2);
      }
    }
  }
}

TEST(PresolveCpModelTest,
     BoolAndPairwiseContradictoryRhsFixesEnforcementFalse) {
  for (const bool contrapositive : {false, true}) {
    for (const bool multi_literal_other : {false, true}) {
      CpModelProto model;
      auto new_bool = [&]() {
        const int v = model.variables_size();
        auto* var = model.add_variables();
        var->add_domain(0);
        var->add_domain(1);
        return v;
      };
      const int a = new_bool();
      const int b = new_bool();
      const int c = new_bool();
      const int d = new_bool();
      const int e = new_bool();
      const int f = new_bool();

      // Keep variables non-singleton via bool_xor constraints.
      auto* xor1 = model.add_constraints()->mutable_bool_xor();
      xor1->add_literals(a);
      xor1->add_literals(c);
      xor1->add_literals(d);
      auto* xor2 = model.add_constraints()->mutable_bool_xor();
      xor2->add_literals(b);
      xor2->add_literals(c);
      xor2->add_literals(e);
      auto* xor3 = model.add_constraints()->mutable_bool_xor();
      xor3->add_literals(d);
      xor3->add_literals(e);
      xor3->add_literals(f);

      // a => b
      auto* c1 = model.add_constraints();
      c1->add_enforcement_literal(a);
      c1->mutable_bool_and()->add_literals(b);

      // a => ~b or b => ~a (both force a = false).
      auto* c2 = model.add_constraints();
      if (contrapositive) {
        c2->add_enforcement_literal(b);
        c2->mutable_bool_and()->add_literals(NegatedRef(a));
      } else {
        c2->add_enforcement_literal(a);
        c2->mutable_bool_and()->add_literals(NegatedRef(b));
      }
      if (multi_literal_other) {
        c2->mutable_bool_and()->add_literals(d);
      }

      SatParameters params;
      params.set_cp_model_probing_level(0);
      params.set_max_presolve_iterations(1);
      const CpModelProto presolved = PresolveForTest(model, params);
      // `a` must be fixed to false and eliminated.
      EXPECT_LT(presolved.variables_size(), model.variables_size())
          << "contrapositive=" << contrapositive
          << " multi_literal_other=" << multi_literal_other;
    }
  }
}

TEST(PresolveCpModelTest, BoolAndPairwiseForcedConsequenceFixesRhsTrue) {
  for (const bool contrapositive : {false, true}) {
    for (const bool multi_literal_other : {false, true}) {
      CpModelProto model;
      auto new_bool = [&]() {
        const int v = model.variables_size();
        auto* var = model.add_variables();
        var->add_domain(0);
        var->add_domain(1);
        return v;
      };
      const int a = new_bool();
      const int b = new_bool();
      const int c = new_bool();
      const int d = new_bool();
      const int e = new_bool();
      const int f = new_bool();

      // Keep variables non-singleton via bool_xor constraints.
      auto* xor1 = model.add_constraints()->mutable_bool_xor();
      xor1->add_literals(a);
      xor1->add_literals(c);
      xor1->add_literals(d);
      auto* xor2 = model.add_constraints()->mutable_bool_xor();
      xor2->add_literals(b);
      xor2->add_literals(c);
      xor2->add_literals(e);
      auto* xor3 = model.add_constraints()->mutable_bool_xor();
      xor3->add_literals(d);
      xor3->add_literals(e);
      xor3->add_literals(f);

      // a => b
      auto* c1 = model.add_constraints();
      c1->add_enforcement_literal(a);
      c1->mutable_bool_and()->add_literals(b);

      // ~a => b or ~b => a (both force b = true).
      auto* c2 = model.add_constraints();
      if (contrapositive) {
        c2->add_enforcement_literal(NegatedRef(b));
        c2->mutable_bool_and()->add_literals(a);
      } else {
        c2->add_enforcement_literal(NegatedRef(a));
        c2->mutable_bool_and()->add_literals(b);
      }
      if (multi_literal_other) {
        c2->mutable_bool_and()->add_literals(d);
      }

      SatParameters params;
      params.set_cp_model_probing_level(0);
      params.set_max_presolve_iterations(1);
      const CpModelProto presolved = PresolveForTest(model, params);
      // `b` must be fixed to true and eliminated.
      EXPECT_LT(presolved.variables_size(), model.variables_size())
          << "contrapositive=" << contrapositive
          << " multi_literal_other=" << multi_literal_other;
    }
  }
}

TEST(PresolveCpModelTest, BoolAndPairwiseOppositeImplicationsMergeEquality) {
  for (const bool contrapositive : {false, true}) {
    for (const bool multi_literal_other : {false, true}) {
      CpModelProto model;
      auto new_bool = [&]() {
        const int v = model.variables_size();
        auto* var = model.add_variables();
        var->add_domain(0);
        var->add_domain(1);
        return v;
      };
      const int a = new_bool();
      const int b = new_bool();
      const int c = new_bool();
      const int d = new_bool();
      const int e = new_bool();
      const int f = new_bool();

      // Keep variables non-singleton via bool_xor constraints.
      auto* xor1 = model.add_constraints()->mutable_bool_xor();
      xor1->add_literals(a);
      xor1->add_literals(c);
      xor1->add_literals(d);
      auto* xor2 = model.add_constraints()->mutable_bool_xor();
      xor2->add_literals(b);
      xor2->add_literals(c);
      xor2->add_literals(e);
      auto* xor3 = model.add_constraints()->mutable_bool_xor();
      xor3->add_literals(d);
      xor3->add_literals(e);
      xor3->add_literals(f);

      // a => b
      auto* c1 = model.add_constraints();
      c1->add_enforcement_literal(a);
      c1->mutable_bool_and()->add_literals(b);

      // b => a or ~a => ~b (both imply a == b).
      auto* c2 = model.add_constraints();
      if (contrapositive) {
        c2->add_enforcement_literal(NegatedRef(a));
        c2->mutable_bool_and()->add_literals(NegatedRef(b));
      } else {
        c2->add_enforcement_literal(b);
        c2->mutable_bool_and()->add_literals(a);
      }
      if (multi_literal_other) {
        c2->mutable_bool_and()->add_literals(d);
      }

      SatParameters params;
      params.set_cp_model_probing_level(0);
      params.set_max_presolve_iterations(1);
      const CpModelProto presolved = PresolveForTest(model, params);
      // `a` and `b` must be merged into one variable.
      EXPECT_LT(presolved.variables_size(), model.variables_size())
          << "contrapositive=" << contrapositive
          << " multi_literal_other=" << multi_literal_other;
    }
  }
}

// This mimics the structure of bab5.mps.gz: a few dense linear constraints
// in which large groups of Booleans share the same coefficient. Each group
// should be replaced by a single integer variable (its sum).
//
// Each Boolean also appears in a small cardinality constraint with 5 other
// members of its group. Intersecting the common part with these used to split
// each group into many small blocks.
//
// The first two Booleans have a "rare" coefficient pattern which coincides with
// the one of the first group on half of the dense constraints only. Starting
// the greedy search from them must not create a block mixing this group with
// these two variables on just these constraints.
TEST(PresolveCpModelTest, FindBigVerticalLinearOverlapWithRareColumns) {
  constexpr int kNumGroups = 3;
  constexpr int kGroupSize = 36;
  constexpr int kSmallSize = 6;
  constexpr int kNumRare = 2;
  constexpr int kNumConstraints = 10;
  constexpr int kNumVars = kNumRare + kNumGroups * kGroupSize;

  for (int seed = 0; seed < 5; ++seed) {
    CpModelProto initial_model;
    for (int v = 0; v < kNumVars; ++v) {
      IntegerVariableProto* var = initial_model.add_variables();
      var->add_domain(0);
      var->add_domain(1);
    }
    for (int c = 0; c < kNumConstraints; ++c) {
      LinearConstraintProto* linear =
          initial_model.add_constraints()->mutable_linear();
      int64_t max_activity = 0;
      const auto add_term = [&](int var, int64_t coeff) {
        linear->add_vars(var);
        linear->add_coeffs(coeff);
        max_activity += coeff;
      };
      // Group g has coefficient 3 * (c + 1) + g, so the ratio between two
      // constraints is different for each group.
      for (int v = 0; v < kNumRare; ++v) {
        add_term(v, c < kNumConstraints / 2 ? 3 * (c + 1) : 7 * (c + 1));
      }
      for (int g = 0; g < kNumGroups; ++g) {
        for (int i = 0; i < kGroupSize; ++i) {
          add_term(kNumRare + g * kGroupSize + i, 3 * (c + 1) + g);
        }
      }
      linear->add_domain(0);
      linear->add_domain(max_activity / 2);
    }
    for (int g = 0; g < kNumGroups; ++g) {
      for (int start = 0; start < kGroupSize; start += kSmallSize) {
        LinearConstraintProto* linear =
            initial_model.add_constraints()->mutable_linear();
        for (int i = start; i < start + kSmallSize; ++i) {
          linear->add_vars(kNumRare + g * kGroupSize + i);
          linear->add_coeffs(1);
        }
        linear->add_domain(0);
        linear->add_domain(kSmallSize / 2);
      }
    }

    SatParameters params;
    params.set_random_seed(seed);
    params.set_keep_all_feasible_solutions_in_presolve(true);
    const CpModelProto presolved_model = PresolveForTest(initial_model, params);

    // We should have exactly 3 new variables, one per group. Note that the
    // upper bound of their domain can be reduced by propagation.
    int num_integers = 0;
    for (const IntegerVariableProto& var : presolved_model.variables()) {
      if (var.domain(0) == 0 && var.domain(1) == 1) continue;
      ++num_integers;
      EXPECT_EQ(var.domain(0), 0) << "seed=" << seed;
      EXPECT_GT(var.domain(1), kSmallSize) << "seed=" << seed;
      EXPECT_LE(var.domain(1), kGroupSize) << "seed=" << seed;
    }
    EXPECT_EQ(num_integers, kNumGroups) << "seed=" << seed;

    // And the dense constraints should now only contain the 3 sums and the 2
    // rare variables. Note that the definitions of the sums are the only
    // remaining constraints with more than kSmallSize terms.
    int num_dense = 0;
    for (const ConstraintProto& ct : presolved_model.constraints()) {
      if (ct.constraint_case() != ConstraintProto::kLinear) continue;
      if (ct.linear().domain(0) == 0 && ct.linear().domain(1) == 0) {
        EXPECT_EQ(ct.linear().vars_size(), kGroupSize + 1) << "seed=" << seed;
        continue;
      }
      EXPECT_LE(ct.linear().vars_size(), kSmallSize) << "seed=" << seed;
      if (ct.linear().vars_size() == kNumGroups + kNumRare) ++num_dense;
    }
    EXPECT_EQ(num_dense, kNumConstraints) << "seed=" << seed;
  }
}

TEST(PresolveTest, MaxAndMinPairReplacedWithLinearEquality) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      lin_max {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      lin_max {
        target { vars: 3 coeffs: -1 }
        exprs { vars: 0 coeffs: -1 }
        exprs { vars: 1 coeffs: -1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2, 3 ] } }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  int num_lin_max = 0;
  int num_linear = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kLinMax) ++num_lin_max;
    if (ct.constraint_case() == ConstraintProto::kLinear) ++num_linear;
  }
  EXPECT_EQ(num_lin_max, 1);
  EXPECT_EQ(num_linear, 1);
}

CpModelProto MakeModelWithSizeFourAtMostOnes(int num_groups) {
  constexpr int kGroupSize = 4;
  CpModelProto model;
  for (int v = 0; v < num_groups * kGroupSize; ++v) {
    IntegerVariableProto* var = model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
  }
  for (int g = 0; g < num_groups; ++g) {
    ConstraintProto* amo = model.add_constraints();
    for (int i = 0; i < kGroupSize; ++i) {
      amo->mutable_at_most_one()->add_literals(g * kGroupSize + i);
    }
  }
  return model;
}

TEST(PresolveCpModelTest, DoNotAggregateHeterogeneousGubInLinearOverlap) {
  constexpr int kNumGroups = 12;
  constexpr int kGroupSize = 4;
  constexpr int kNumConstraints = 14;
  CpModelProto initial_model = MakeModelWithSizeFourAtMostOnes(kNumGroups);

  // Each size-4 at_most_one has heterogeneous weights {1, 2, 3, 4}, repeated
  // identically across half of the constraints (horizontal overlap) and
  // proportionally across the rest (vertical overlap).
  for (int c = 0; c < kNumConstraints; ++c) {
    LinearConstraintProto* linear =
        initial_model.add_constraints()->mutable_linear();
    const int64_t row_mult = c < kNumConstraints / 2 ? 1 : (c + 1);
    int64_t max_activity = 0;
    for (int g = 0; g < kNumGroups; ++g) {
      for (int i = 0; i < kGroupSize; ++i) {
        linear->add_vars(g * kGroupSize + i);
        linear->add_coeffs(row_mult * (i + 1));
      }
      max_activity += row_mult * kGroupSize;
    }
    linear->add_domain(0);
    linear->add_domain(max_activity / 2 + 1);
  }

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  for (const IntegerVariableProto& var : presolved_model.variables()) {
    ASSERT_EQ(var.domain_size(), 2);
    EXPECT_GE(var.domain(0), 0);
    EXPECT_LE(var.domain(1), 1);
  }
}

TEST(PresolveCpModelTest, DoNotAggregateSplitGubInLinearOverlap) {
  constexpr int kNumGroups = 12;
  constexpr int kGroupSize = 4;
  constexpr int kNumConstraints = 14;
  CpModelProto initial_model = MakeModelWithSizeFourAtMostOnes(kNumGroups);

  // One variable per size-4 at_most_one has unit weight 1 across all
  // constraints, while the remaining 3 variables of each at_most_one appear in
  // the same constraints with non-proportional weights (splitting every GUB).
  for (int c = 0; c < kNumConstraints; ++c) {
    LinearConstraintProto* linear =
        initial_model.add_constraints()->mutable_linear();
    int64_t max_activity = 0;
    for (int g = 0; g < kNumGroups; ++g) {
      int64_t max_group_coeff = 1;
      linear->add_vars(g * kGroupSize);
      linear->add_coeffs(1);
      for (int i = 1; i < kGroupSize; ++i) {
        const int64_t coeff = 2 + ((c * 3 + g + i) % 7);
        linear->add_vars(g * kGroupSize + i);
        linear->add_coeffs(coeff);
        max_group_coeff = std::max(max_group_coeff, coeff);
      }
      max_activity += max_group_coeff;
    }
    linear->add_domain(0);
    linear->add_domain(max_activity / 2 + 1);
  }

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  for (const IntegerVariableProto& var : presolved_model.variables()) {
    ASSERT_EQ(var.domain_size(), 2);
    EXPECT_GE(var.domain(0), 0);
    EXPECT_LE(var.domain(1), 1);
  }
}

TEST(PresolveCpModelTest, DoNotAggregateVerticalBlockSplittingGub) {
  constexpr int kNumConstraints = 12;
  constexpr int kNumOtherVars = 8;

  // Variables 0, 1 and 2 are in a size-4 at_most_one with variable 3. They
  // appear with unit weight in all the constraints, together with the 4
  // variables 4..7 that are in no at_most_one, so they form a common vertical
  // rectangle. Variable 3 appears in the same constraints with non-proportional
  // weights, so replacing the rectangle by a new integer variable would split
  // the at_most_one. Each constraint also has its own extra variable.
  CpModelProto initial_model =
      MakeModelWithSizeFourAtMostOnes(/*num_groups=*/1);
  const int num_vars = 4 + kNumOtherVars + kNumConstraints;
  for (int v = initial_model.variables_size(); v < num_vars; ++v) {
    IntegerVariableProto* var = initial_model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
  }
  for (int c = 0; c < kNumConstraints; ++c) {
    LinearConstraintProto* linear =
        initial_model.add_constraints()->mutable_linear();
    for (int v = 0; v < 3; ++v) {
      linear->add_vars(v);
      linear->add_coeffs(1);
    }
    linear->add_vars(3);
    linear->add_coeffs(2 + c % 3);
    for (int v = 4; v < 4 + kNumOtherVars; ++v) {
      linear->add_vars(v);
      linear->add_coeffs(1);
    }
    linear->add_vars(4 + kNumOtherVars + c);
    linear->add_coeffs(1);
    linear->add_domain(0);
    linear->add_domain(6);
  }

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  for (const IntegerVariableProto& var : presolved_model.variables()) {
    ASSERT_EQ(var.domain_size(), 2);
    EXPECT_GE(var.domain(0), 0);
    EXPECT_LE(var.domain(1), 1);
  }
}

TEST(PresolveCpModelTest, DetectDuplicateLinMaxWithPermutedExprs) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      lin_max {
        target { vars: 2 coeffs: 1 }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 1, -1 ]
        }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ -1, 1 ]
        }
      }
    }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ -1, 1 ]
        }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ 1, -1 ]
        }
      }
    }
    objective {
      vars: [ 2, 3 ]
      coeffs: [ 1, 1 ]
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_TRUE(ModelProtoIsCanonical(presolved_model));
  int num_lin_max = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kLinMax) {
      ++num_lin_max;
    }
  }
  EXPECT_EQ(num_lin_max, 1);
}

TEST(PresolveCpModelTest, LinMaxCanonicalAfterDegreeTwoSubstitution) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ -10, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ -1, 1, 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs {
          vars: [ 0, 1 ]
          coeffs: [ -1, 1 ]
        }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 3 ] } }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_TRUE(ModelProtoIsCanonical(presolved_model));
}

TEST(PresolveCpModelTest, LinMaxWithLiteralAndNegationInInitialProto) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      enforcement_literal: [ 0, -1 ]
      lin_max {
        target {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
        exprs {
          vars: [ 2 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2 ] } }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    EXPECT_NE(ct.constraint_case(), ConstraintProto::kLinMax);
  }
}

TEST(PresolveCpModelTest, LinMaxWithLiteralAndNegationAfterSubstitution) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 0, 1 ]
      lin_max {
        target {
          vars: [ 2 ]
          coeffs: [ 1 ]
        }
        exprs {
          vars: [ 3 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 2, 3 ] } }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    EXPECT_NE(ct.constraint_case(), ConstraintProto::kLinMax);
  }
}

TEST(PresolveTest, LinMaxAbsoluteValueNonNegative) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ -10, 10 ] }
    variables { domain: [ -10, 10 ] }
    constraints {
      lin_max {
        target { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 0 coeffs: -1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1 ] } }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  EXPECT_EQ(presolved_model.variables(1).domain(0), 0);
  EXPECT_EQ(presolved_model.variables(1).domain(1), 10);
}

TEST(PresolveTest, ExpandLinMaxInObjectiveSimple) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, 1 ]
        domain: [ 10, 10 ]
      }
    }
    constraints {
      lin_max {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 2 ] } }
    objective {
      vars: [ 3 ]
      coeffs: [ 1 ]
    }
  )pb");
  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());
  int num_lin_max = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kLinMax) ++num_lin_max;
  }
  EXPECT_EQ(num_lin_max, 0);
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMEndToEnd) {
  // x + y + z + 101*b1 - 101*b2 == 1 on Booleans: 101 is coprime to 2, 3, 5,
  // overall gcd is 1, and 3 variables share the smallest coefficient 1, so
  // neither modulo presolve nor Diophantine presolve simplifies it without
  // big-M decoupling. After decoupling, b1 == b2 is extracted as an affine
  // equivalence (eliminating a variable) and x + y + z == 1 becomes
  // exactly_one, leaving no big-M in the presolved model.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2, 3, 4 ]
        coeffs: [ 1, 1, 1, 101, -101 ]
        domain: [ 1, 1 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);

  EXPECT_LT(presolved_model.variables_size(), initial_model.variables_size());
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kLinear) {
      EXPECT_THAT(ct.linear().coeffs(), Each(AllOf(Ge(-1), Le(1))));
    }
  }

  int num_solutions_with_presolve = 0;
  {
    Model model;
    SatParameters enumerate_params;
    enumerate_params.set_enumerate_all_solutions(true);
    enumerate_params.set_keep_all_feasible_solutions_in_presolve(true);
    model.Add(NewSatParameters(enumerate_params));
    model.Add(NewFeasibleSolutionObserver(
        [&](const CpSolverResponse&) { ++num_solutions_with_presolve; }));
    SolveCpModel(initial_model, &model);
  }
  // 3 choices for (x, y, z) summing to 1, times 2 choices for b1 == b2.
  EXPECT_EQ(num_solutions_with_presolve, 6);
}

TEST(PresolveCpModelTest, DecoupleOpposingBigMRandomEquivalence) {
  absl::BitGen random;
  for (int iter = 0; iter < 100; ++iter) {
    CpModelProto cp_model;
    for (int v = 0; v < 4; ++v) {
      const int64_t lb = absl::Uniform<int64_t>(random, -1, 2);
      const int64_t ub = lb + absl::Uniform<int64_t>(random, 1, 4);
      FillDomainInProto(Domain(lb, ub), cp_model.add_variables());
    }
    // Variable 4 is an optional enforcement literal in [0, 1].
    FillDomainInProto(Domain(0, 1), cp_model.add_variables());

    ConstraintProto* ct = cp_model.add_constraints();
    if (absl::Bernoulli(random, 0.4)) {
      ct->add_enforcement_literal(absl::Bernoulli(random, 0.5) ? 4 : -5);
    }
    LinearConstraintProto* lin = ct->mutable_linear();

    const int64_t g = absl::Uniform<int64_t>(random, 2, 40);
    std::vector<int64_t> coeffs(4);
    coeffs[0] = absl::Uniform<int64_t>(random, 1, 4) *
                (absl::Bernoulli(random, 0.5) ? 1 : -1);
    coeffs[1] = absl::Uniform<int64_t>(random, 1, 4) *
                (absl::Bernoulli(random, 0.5) ? 1 : -1);
    if (absl::Bernoulli(random, 0.8)) {
      // Multiples of g with opposing signs.
      coeffs[2] = g * absl::Uniform<int64_t>(random, 1, 4);
      coeffs[3] = -g * absl::Uniform<int64_t>(random, 1, 4);
    } else {
      // Coprime big-Ms (tests subset-sum gap when gcd == 1).
      coeffs[2] = g * 3;
      coeffs[3] = -(g * 3 + absl::Uniform<int64_t>(random, 1, 6));
    }
    for (int v = 0; v < 4; ++v) {
      lin->add_vars(v);
      lin->add_coeffs(coeffs[v]);
    }

    int64_t sample_rhs = absl::Uniform<int64_t>(random, -5, 6);
    for (int v = 0; v < 4; ++v) {
      const Domain d = ReadDomainFromProto(cp_model.variables(v));
      sample_rhs += coeffs[v] * ((d.Min() + d.Max()) / 2);
    }
    const int64_t width = absl::Uniform<int64_t>(random, 0, 5);
    FillDomainInProto(Domain(sample_rhs, sample_rhs + width), lin);

    const auto count_solutions = [&](bool presolve) {
      Model model;
      SatParameters parameters;
      parameters.set_enumerate_all_solutions(true);
      parameters.set_keep_all_feasible_solutions_in_presolve(true);
      parameters.set_cp_model_presolve(presolve);
      model.Add(NewSatParameters(parameters));
      int count = 0;
      model.Add(NewFeasibleSolutionObserver(
          [&](const CpSolverResponse&) { ++count; }));
      SolveCpModel(cp_model, &model);
      return count;
    };

    ASSERT_EQ(count_solutions(/*presolve=*/true),
              count_solutions(/*presolve=*/false))
        << ProtobufDebugString(cp_model);
  }
}

TEST(PresolveCpModelTest,
     DecoupleOpposingBigMEnforcedSmallGcdInfeasibleFullPresolve) {
  // Regression test for maintaining ConstraintVariableUsageIsConsistent() when
  // peeling off the forced big-M term exposes GCD infeasibility in the
  // remaining small terms of an enforced constraint.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 2 ] }
    variables { domain: [ -3, 3 ] }
    variables { domain: [ 0, 9 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: 3
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ -1024, -1024, 5769 ]
        domain: [ -2773, -2767 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  EXPECT_THAT(presolved.constraints(), IsEmpty());

  Model model;
  const CpSolverResponse response = SolveCpModel(initial_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(3), 0);
}

CpModelProto ModelWithKeepAliveBools(int num_vars) {
  CpModelProto model;
  LinearConstraintProto* keep_alive = model.add_constraints()->mutable_linear();
  int64_t total_coeff = 0;
  for (int v = 0; v < num_vars; ++v) {
    FillDomainInProto(Domain(0, 1), model.add_variables());
    const int64_t coeff = v + 2;
    keep_alive->add_vars(v);
    keep_alive->add_coeffs(coeff);
    total_coeff += coeff;
  }
  FillDomainInProto(Domain(total_coeff / 3, (2 * total_coeff) / 3), keep_alive);
  return model;
}

TEST(PresolveCpModelTest,
     LargeMultiEnforcedBoolAndStrengthensAndFoldsBackWithoutExtraVariables) {
  constexpr int kNumEnforcements = 20;
  constexpr int kNumRhs = 500;
  CpModelProto initial_model =
      ModelWithKeepAliveBools(kNumEnforcements + kNumRhs);

  ConstraintProto* bool_and = initial_model.add_constraints();
  for (int i = 0; i < kNumEnforcements; ++i) {
    bool_and->add_enforcement_literal(i);
  }
  for (int j = 0; j < kNumRhs; ++j) {
    bool_and->mutable_bool_and()->add_literals(kNumEnforcements + j);
  }

  // (x_0 /\ x_1) => x_2 makes enforcement literal x_2 redundant in bool_and
  // via self-subsuming resolution in PresolvePureSatPart.
  ConstraintProto* ternary = initial_model.add_constraints();
  ternary->mutable_bool_or()->add_literals(NegatedRef(0));
  ternary->mutable_bool_or()->add_literals(NegatedRef(1));
  ternary->mutable_bool_or()->add_literals(2);

  SatParameters params;
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  EXPECT_EQ(presolved.variables_size(), initial_model.variables_size());

  std::vector<const ConstraintProto*> bool_ands;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      bool_ands.push_back(&ct);
    }
  }
  ASSERT_EQ(bool_ands.size(), 1);
  std::vector<int> expected_enforcements;
  for (int i = 0; i < kNumEnforcements; ++i) {
    if (i == 2) continue;
    expected_enforcements.push_back(i);
  }
  EXPECT_THAT(bool_ands[0]->enforcement_literal(),
              testing::UnorderedElementsAreArray(expected_enforcements));
  EXPECT_EQ(bool_ands[0]->bool_and().literals_size(), kNumRhs);

  Model model;
  const CpSolverResponse response = SolveCpModel(initial_model, &model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
}

TEST(PresolveCpModelTest,
     LargeMultiEnforcedBoolAndContradictionCollapsesToClause) {
  constexpr int kNumEnforcements = 20;
  constexpr int kNumRhs = 500;
  CpModelProto initial_model =
      ModelWithKeepAliveBools(kNumEnforcements + kNumRhs);

  // Two unconstrained helper Booleans eliminated by BVE in PresolvePureSatPart.
  const int helper_h = initial_model.variables_size();
  FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  const int helper_a = initial_model.variables_size();
  FillDomainInProto(Domain(0, 1), initial_model.add_variables());

  ConstraintProto* bool_and = initial_model.add_constraints();
  for (int i = 0; i < kNumEnforcements; ++i) {
    bool_and->add_enforcement_literal(i);
  }
  for (int j = 0; j < kNumRhs; ++j) {
    bool_and->mutable_bool_and()->add_literals(kNumEnforcements + j);
  }
  bool_and->mutable_bool_and()->add_literals(helper_h);

  // Eliminating helper_a yields (~helper_h \/ ~r_0), and eliminating helper_h
  // then yields (~temp_var \/ ~r_0), which resolves with (~temp_var \/ r_0)
  // to fix temp_var = false and collapse bool_and to (~e_0 \/ ... \/ ~e_19).
  const int r0 = kNumEnforcements;
  ConstraintProto* c1 = initial_model.add_constraints();
  c1->mutable_bool_or()->add_literals(NegatedRef(helper_h));
  c1->mutable_bool_or()->add_literals(NegatedRef(r0));
  c1->mutable_bool_or()->add_literals(helper_a);

  ConstraintProto* c2 = initial_model.add_constraints();
  c2->mutable_bool_or()->add_literals(NegatedRef(helper_h));
  c2->mutable_bool_or()->add_literals(NegatedRef(r0));
  c2->mutable_bool_or()->add_literals(NegatedRef(helper_a));

  SatParameters params;
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  // Both helper_h and helper_a are eliminated, and no auxiliary temp_var is
  // materialized into the presolved model.
  EXPECT_EQ(presolved.variables_size(), kNumEnforcements + kNumRhs);
  std::vector<const ConstraintProto*> bool_ands;
  std::vector<const ConstraintProto*> bool_ors;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      bool_ands.push_back(&ct);
    } else if (ct.constraint_case() == ConstraintProto::kBoolOr) {
      bool_ors.push_back(&ct);
    }
  }
  EXPECT_THAT(bool_ands, IsEmpty());
  ASSERT_EQ(bool_ors.size(), 1);
  std::vector<int> expected_clause;
  for (int i = 0; i < kNumEnforcements; ++i) {
    expected_clause.push_back(NegatedRef(i));
  }
  EXPECT_THAT(bool_ors[0]->bool_or().literals(),
              testing::UnorderedElementsAreArray(expected_clause));

  Model model;
  const CpSolverResponse response = SolveCpModel(initial_model, &model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
}

TEST(PresolveCpModelTest,
     ManyMediumMultiEnforcedBoolAndsExceedingExpansionBudgetStillPresolve) {
  constexpr int kNumConstraints = 2500;
  constexpr int kSharedEnforcements = 4;
  constexpr int kRhsSize = 18;
  const int rhs_start = kSharedEnforcements + kNumConstraints;
  CpModelProto initial_model =
      ModelWithKeepAliveBools(rhs_start + kNumConstraints + kRhsSize);

  // Each constraint has 5 enforcements and 18 RHS literals:
  // encoded = 42 < expanded = 108, so every constraint is encoded linearly via
  // a temporary Boolean without needing any expansion literal cap.
  for (int k = 0; k < kNumConstraints; ++k) {
    ConstraintProto* ct = initial_model.add_constraints();
    for (int i = 0; i < kSharedEnforcements; ++i) {
      ct->add_enforcement_literal(i);
    }
    ct->add_enforcement_literal(kSharedEnforcements + k);
    for (int j = 0; j < kRhsSize; ++j) {
      ct->mutable_bool_and()->add_literals(rhs_start + k + j);
    }
  }

  // (x_0 /\ x_1) => x_2 strengthens every bool_and, including the last one.
  ConstraintProto* ternary = initial_model.add_constraints();
  ternary->mutable_bool_or()->add_literals(NegatedRef(0));
  ternary->mutable_bool_or()->add_literals(NegatedRef(1));
  ternary->mutable_bool_or()->add_literals(2);

  SatParameters params;
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  EXPECT_EQ(presolved.variables_size(), initial_model.variables_size());

  const int last_unique_enf = kSharedEnforcements + kNumConstraints - 1;
  bool found_last = false;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kBoolAnd) continue;
    if (std::find(ct.enforcement_literal().begin(),
                  ct.enforcement_literal().end(),
                  last_unique_enf) != ct.enforcement_literal().end()) {
      found_last = true;
      EXPECT_THAT(ct.enforcement_literal(),
                  testing::UnorderedElementsAre(0, 1, 3, last_unique_enf));
    }
  }
  EXPECT_TRUE(found_last);
}

TEST(PresolveCpModelTest,
     LargeMultiEnforcedBoolAndMaterializesFallbackAndPreservesHint) {
  constexpr int kNumEnforcements = 8;
  constexpr int kNumRhs = 20;
  CpModelProto initial_model;
  auto* objective = initial_model.mutable_objective();
  auto* hint = initial_model.mutable_solution_hint();

  for (int i = 0; i < kNumEnforcements; ++i) {
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
    objective->add_vars(i);
    objective->add_coeffs(-1000);
    hint->add_vars(i);
    hint->add_values(1);
  }
  for (int j = 0; j < kNumRhs; ++j) {
    const int var = kNumEnforcements + j;
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());
    objective->add_vars(var);
    objective->add_coeffs(j + 1);
    hint->add_vars(var);
    hint->add_values(1);
  }
  const int var_p = initial_model.variables_size();
  FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  objective->add_vars(var_p);
  objective->add_coeffs(50);
  hint->add_vars(var_p);
  hint->add_values(1);

  const int var_q = initial_model.variables_size();
  FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  objective->add_vars(var_q);
  objective->add_coeffs(60);
  hint->add_vars(var_q);
  hint->add_values(0);

  // Removable variable eliminated by BVE against (~temp_var \/ helper_h) and
  // (~helper_h \/ var_p \/ var_q), producing ternary (~temp_var \/ var_p \/
  // var_q) and recording temp_var in sat_postsolver.
  const int helper_h = initial_model.variables_size();
  FillDomainInProto(Domain(0, 1), initial_model.add_variables());
  hint->add_vars(helper_h);
  hint->add_values(1);

  ConstraintProto* bool_and = initial_model.add_constraints();
  for (int i = 0; i < kNumEnforcements; ++i) {
    bool_and->add_enforcement_literal(i);
  }
  for (int j = 0; j < kNumRhs; ++j) {
    bool_and->mutable_bool_and()->add_literals(kNumEnforcements + j);
  }
  bool_and->mutable_bool_and()->add_literals(helper_h);

  ConstraintProto* ternary = initial_model.add_constraints();
  ternary->mutable_bool_or()->add_literals(NegatedRef(helper_h));
  ternary->mutable_bool_or()->add_literals(var_p);
  ternary->mutable_bool_or()->add_literals(var_q);

  for (const bool full_solver_postsolve : {false, true}) {
    Model model;
    SatParameters params;
    params.set_debug_crash_if_presolve_breaks_hint(true);
    params.set_debug_postsolve_with_full_solver(full_solver_postsolve);
    model.Add(NewSatParameters(params));
    const CpSolverResponse response = SolveCpModel(initial_model, &model);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_DOUBLE_EQ(response.objective_value(), -7740.0);
    EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
  }
}

TEST(PresolveTest, RoutesNodeExpressionsCanonicalizedUnderAffineAndFixing) {
  // Variables:
  //   0, 1, 2: arc booleans for a 2-node route (0 -> 1 -> 0).
  //   3: fixed to 4 via a linear constraint.
  //   4, 5: related by 4 - 2 * 5 == 1, with 5 in [0, 5] and 4 in [0, 15].
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 15 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 3 ]
        coeffs: [ 1 ]
        domain: [ 4, 4 ]
      }
    }
    constraints {
      linear {
        vars: [ 4, 5 ]
        coeffs: [ 1, -2 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      routes {
        tails: [ 0, 1, 1 ]
        heads: [ 1, 0, 1 ]
        literals: [ 0, 1, 2 ]
        dimensions {
          exprs {
            vars: [ 3 ]
            coeffs: [ 2 ]
            offset: 1
          }
          exprs {
            vars: [ 4, 3 ]
            coeffs: [ 3, 1 ]
            offset: -2
          }
        }
      }
    }
    constraints {
      linear {
        vars: [ 5 ]
        coeffs: [ 1 ]
        domain: [ 1, 3 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");

  int num_routes = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kRoutes) continue;
    ++num_routes;
    ASSERT_EQ(ct.routes().dimensions_size(), 1);
    ASSERT_EQ(ct.routes().dimensions(0).exprs_size(), 2);
    // Node 0 expression: 2 * 4 + 1 = 9 (constant).
    EXPECT_TRUE(ct.routes().dimensions(0).exprs(0).vars().empty());
    EXPECT_EQ(ct.routes().dimensions(0).exprs(0).offset(), 9);
    // Node 1 expression: 3 * (2 * v5 + 1) + 4 - 2 = 6 * v5 + 5.
    ASSERT_EQ(ct.routes().dimensions(0).exprs(1).vars_size(), 1);
    EXPECT_EQ(ct.routes().dimensions(0).exprs(1).coeffs(0), 6);
    EXPECT_EQ(ct.routes().dimensions(0).exprs(1).offset(), 5);
  }
  EXPECT_EQ(num_routes, 1);

  Model model;
  const CpSolverResponse response = SolveCpModel(initial_model, &model);
  EXPECT_EQ(response.status(), CpSolverStatus::OPTIMAL);
}

TEST(PresolveTest, DuplicateLinearDetectedAfterLazyAffineAndFixing) {
  // Constraint 0 fixes v3 = 2 and Constraint 1 sets v1 = v0 + 1.
  // Constraint 2: 2 * v0 + 2 * v2 + v3 in [4, 10] -> 2 * v0 + 2 * v2 in [2, 8]
  //               -> v0 + v2 in [1, 4].
  // Constraint 3: -3 * v1 - 3 * v2 in [-15, -9]
  //               -> -3 * (v0 + 1) - 3 * v2 in [-15, -9]
  //               -> v0 + v2 in [2, 4].
  // Merging duplicates yields a single linear constraint v0 + v2 in [2, 4].
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 3 ]
        coeffs: [ 1 ]
        domain: [ 2, 2 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 0 ]
        coeffs: [ 1, -1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 2, 3 ]
        coeffs: [ 2, 2, 1 ]
        domain: [ 4, 10 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ -3, -3 ]
        domain: [ -15, -9 ]
      }
    }
    constraints { dummy_constraint { vars: [ 0, 2 ] } }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");

  int num_linears = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    ++num_linears;
    EXPECT_THAT(ct.linear(), EqualsProto(R"pb(
                  vars: [ 0, 1 ]
                  coeffs: [ 1, 1 ]
                  domain: [ 2, 4 ]
                )pb"));
  }
  EXPECT_EQ(num_linears, 1);
}

TEST(PresolveTest, PresolveDisabledStillCanonicalizesLinearsAndExpansion) {
  // With cp_model_presolve = false, fixed variables in linear constraints are
  // still folded out via CanonicalizeConstraintsLazily() without needing
  // CanonicalizeAllLinears().
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 3, 3 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 2, -4, -2 ]
        domain: [ -10, -2 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  ASSERT_EQ(presolved_model.constraints_size(), 1);
  // 2 * 3 - 4 * v1 - 2 * v2 in [-10, -2] -> -4 * v1 - 2 * v2 in [-16, -8]
  // -> divide by GCD 2 and make first coeff positive: 2 * v1 + v2 in [4, 8].
  EXPECT_THAT(presolved_model.constraints(0).linear(), EqualsProto(R"pb(
                vars: [ 1, 2 ]
                coeffs: [ 2, 1 ]
                domain: [ 4, 8 ]
              )pb"));
}

TEST(PresolveTest, LratWithNoPresolvePreservesProblemClausesForProofMerge) {
  // Regression test: when check_lrat_proof is enabled with cp_model_presolve =
  // false, ModelCopy records problem clauses in lrat1.bin while later unit
  // clauses fix variables in domains. CanonicalizeConstraintsLazily() must not
  // simplify or delete those kBoolOr clauses without LRAT proof steps.
  const CpModelProto model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ 0, 1 ] } }
    constraints { bool_or { literals: [ -1, 2 ] } }
    constraints { bool_or { literals: [ -2, -3 ] } }
    constraints { bool_or { literals: [ 0 ] } }
    constraints { bool_or { literals: [ -1, 1, 2 ] } }
    constraints { bool_or { literals: [ 1 ] } }
    constraints { bool_or { literals: [ 2 ] } }
  )pb");
  SatParameters params;
  params.set_cp_model_presolve(false);
  params.set_inprocessing_use_sat_sweeping(false);
  params.set_symmetry_level(1);
  params.set_linearization_level(1);
  params.set_use_chronological_backtracking(false);
  params.set_check_lrat_proof(true);
  params.set_debug_crash_if_lrat_check_fails(true);
  const CpSolverResponse response = SolveWithParameters(model, params);
  EXPECT_EQ(response.status(), CpSolverStatus::INFEASIBLE);
}

TEST(PresolveTest,
     ElementExpansionRemovesUnusedAffineVarsBeforeOrbitopeSymmetry) {
  // 3 symmetric slots j in {0, 1, 2}, each picking an offer index t_j in
  // [0, 3] with two constant-array element lookups (RAM and Price). Offers 2
  // and 3 each have both a unique RAM value and a unique Price value, so
  // ExpandConstantArrayElement equates both target value-encoding literals to
  // [t_j == offer]. Cleaning up those unused affine variables after expansion
  // preserves the 3-column orbitope and breaks objective symmetry.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 10, 40 ] }
    variables { domain: [ 10, 40 ] }
    variables { domain: [ 10, 40 ] }
    variables { domain: [ 100, 400 ] }
    variables { domain: [ 100, 400 ] }
    variables { domain: [ 100, 400 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      element {
        linear_index {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
        linear_target {
          vars: [ 3 ]
          coeffs: [ 1 ]
        }
        exprs { offset: 10 }
        exprs { offset: 10 }
        exprs { offset: 30 }
        exprs { offset: 40 }
      }
    }
    constraints {
      element {
        linear_index {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
        linear_target {
          vars: [ 4 ]
          coeffs: [ 1 ]
        }
        exprs { offset: 10 }
        exprs { offset: 10 }
        exprs { offset: 30 }
        exprs { offset: 40 }
      }
    }
    constraints {
      element {
        linear_index {
          vars: [ 2 ]
          coeffs: [ 1 ]
        }
        linear_target {
          vars: [ 5 ]
          coeffs: [ 1 ]
        }
        exprs { offset: 10 }
        exprs { offset: 10 }
        exprs { offset: 30 }
        exprs { offset: 40 }
      }
    }
    constraints {
      element {
        linear_index {
          vars: [ 0 ]
          coeffs: [ 1 ]
        }
        linear_target {
          vars: [ 6 ]
          coeffs: [ 1 ]
        }
        exprs { offset: 100 }
        exprs { offset: 100 }
        exprs { offset: 300 }
        exprs { offset: 400 }
      }
    }
    constraints {
      element {
        linear_index {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
        linear_target {
          vars: [ 7 ]
          coeffs: [ 1 ]
        }
        exprs { offset: 100 }
        exprs { offset: 100 }
        exprs { offset: 300 }
        exprs { offset: 400 }
      }
    }
    constraints {
      element {
        linear_index {
          vars: [ 2 ]
          coeffs: [ 1 ]
        }
        linear_target {
          vars: [ 8 ]
          coeffs: [ 1 ]
        }
        exprs { offset: 100 }
        exprs { offset: 100 }
        exprs { offset: 300 }
        exprs { offset: 400 }
      }
    }
    constraints {
      linear {
        vars: [ 9, 10, 11 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 2, 3 ]
      }
    }
    constraints {
      linear {
        vars: [ 3, 9 ]
        coeffs: [ 1, -30 ]
        domain: [ 0, 40 ]
      }
    }
    constraints {
      linear {
        vars: [ 4, 10 ]
        coeffs: [ 1, -30 ]
        domain: [ 0, 40 ]
      }
    }
    constraints {
      linear {
        vars: [ 5, 11 ]
        coeffs: [ 1, -30 ]
        domain: [ 0, 40 ]
      }
    }
    objective {
      vars: [ 6, 7, 8 ]
      coeffs: [ 1, 1, 1 ]
    }
  )pb");
  SatParameters stop_params;
  stop_params.set_stop_after_presolve(true);
  const CpSolverResponse presolve_response =
      SolveWithParameters(initial_model, stop_params);
  EXPECT_GE(presolve_response.best_objective_bound(), 700.0);

  const CpSolverResponse solve_response =
      SolveWithParameters(initial_model, SatParameters());
  EXPECT_EQ(solve_response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_DOUBLE_EQ(solve_response.objective_value(), 700.0);
}

TEST(PresolveTest, InverseWithAffineSubstitutedVariableAndNoExpansion) {
  // v2 = 2 * v1 is only referenced in the inverse constraint via f_direct[1].
  // Canonicalizing kInverse expressions substitutes v2 -> 2 * v1, allowing
  // PresolveInverse to tighten v1 to [0, 2], filter 1 out of f_inverse[1] and
  // f_inverse[3], and eliminate v2 completely.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 3 ] }
    variables { domain: [ 0, 6 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 4 ] }
    constraints {
      linear {
        vars: [ 2, 1 ]
        coeffs: [ 1, -2 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      inverse {
        f_expr_direct { vars: 0 coeffs: 1 }
        f_expr_direct { vars: 2 coeffs: 1 }
        f_expr_direct { vars: 3 coeffs: 1 }
        f_expr_direct { vars: 4 coeffs: 1 }
        f_expr_direct { vars: 5 coeffs: 1 }
        f_expr_inverse { vars: 6 coeffs: 1 }
        f_expr_inverse { vars: 7 coeffs: 1 }
        f_expr_inverse { vars: 8 coeffs: 1 }
        f_expr_inverse { vars: 9 coeffs: 1 }
        f_expr_inverse { vars: 10 coeffs: 1 }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1, 3, 4, 5, 6, 7, 8, 9, 10 ] } }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  EXPECT_EQ(presolved_model.variables_size(), 10);
  EXPECT_THAT(presolved_model.variables(1).domain(),
              testing::ElementsAre(0, 2));
  EXPECT_THAT(presolved_model.variables(6).domain(),
              testing::ElementsAre(0, 0, 2, 4));
  ASSERT_EQ(presolved_model.constraints_size(), 1);
  ASSERT_EQ(presolved_model.constraints(0).constraint_case(),
            ConstraintProto::kInverse);
  EXPECT_THAT(presolved_model.constraints(0).inverse().f_expr_direct(1),
              EqualsProto(R"pb(vars: 1 coeffs: 2)pb"));
}

TEST(PresolveTest, EnforcedAllDiffCanonicalizesAffineAndFixedExpressions) {
  // v2 = 2 * v1 + 1 and v3 = 5 appear only inside an enforced all_diff
  // constraint: v0 => all_diff(v2 + v0, v1, v3). Canonicalizing enforced
  // all_diff expressions eliminates v2 and v3 without emitting residual
  // affine equality constraints.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 4 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 5, 5 ] }
    constraints {
      linear {
        vars: [ 2, 1 ]
        coeffs: [ 1, -2 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 0 ]
      all_diff {
        exprs {
          vars: [ 2, 0 ]
          coeffs: [ 1, 1 ]
        }
        exprs {
          vars: [ 1 ]
          coeffs: [ 1 ]
        }
        exprs {
          vars: [ 3 ]
          coeffs: [ 1 ]
        }
      }
    }
    constraints { dummy_constraint { vars: [ 0, 1 ] } }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  EXPECT_EQ(presolved_model.variables_size(), 2);
  ASSERT_EQ(presolved_model.constraints_size(), 1);
  EXPECT_THAT(presolved_model.constraints(0), EqualsProto(R"pb(
                enforcement_literal: [ 0 ]
                all_diff {
                  exprs { offset: 5 }
                  exprs { vars: 1 coeffs: 1 }
                  exprs { vars: 1 coeffs: 2 offset: 2 }
                }
              )pb"));
}

TEST(PresolveTest, DuplicateDetectionWithPermutedLiteralsAndEnforcements) {
  // Duplicate kBoolOr, kBoolAnd, and multi-enforced kLinear constraints with
  // permuted literals must canonicalize to the same sorted order so
  // DetectDuplicateConstraints merges each pair into a single constraint.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints { bool_or { literals: [ 2, -2, 0 ] } }
    constraints { bool_or { literals: [ 0, 2, -2 ] } }
    constraints {
      enforcement_literal: [ 1, 0 ]
      bool_and { literals: [ 4, 3 ] }
    }
    constraints {
      enforcement_literal: [ 0, 1 ]
      bool_and { literals: [ 3, 4 ] }
    }
    constraints {
      enforcement_literal: [ 2, 1 ]
      linear {
        vars: [ 5, 6 ]
        coeffs: [ 1, 1 ]
        domain: [ 2, 8 ]
      }
    }
    constraints {
      enforcement_literal: [ 1, 2 ]
      linear {
        vars: [ 5, 6 ]
        coeffs: [ 1, 1 ]
        domain: [ 4, 10 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints { bool_or { literals: [ -2, 0, 2 ] } }
    constraints {
      enforcement_literal: [ 0, 1 ]
      bool_and { literals: [ 3, 4 ] }
    }
    constraints {
      enforcement_literal: [ 1, 2 ]
      linear {
        vars: [ 5, 6 ]
        coeffs: [ 1, 1 ]
        domain: [ 4, 8 ]
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveTest, DuplicateCommutativeIntProdDeducesTargetEquality) {
  // t1 = x * y and t2 = y * x must sort int_prod.exprs identically so
  // DetectDuplicateConstraints deduces t1 == t2 and removes the duplicate
  // kIntProd, tightening t1 + t2 in [10, 50] to t1 in [5, 25].
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 100 ] }
    variables { domain: [ 1, 100 ] }
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      int_prod {
        target { vars: 3 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 2, 3 ]
        coeffs: [ 1, 1 ]
        domain: [ 10, 50 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 5, 25 ] }
    constraints {
      int_prod {
        target { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveTest, DuplicatePermutedAllDiffRemovedAndIntProdGcdStaysSorted) {
  // Permuted all_diff(v2, v0, v1) and all_diff(v1, v2, v0) deduplicate to one
  // kAllDiff, and lazy canonicalization re-sorts int_prod.exprs after
  // PresolveIntProd divides (2*v0 + 2) by GCD 2 alongside (v0 + 5).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 1, 6 ] }
    variables { domain: [ 1, 6 ] }
    variables { domain: [ 1, 6 ] }
    constraints {
      all_diff {
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      all_diff {
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 0 coeffs: 1 }
      }
    }
    constraints {
      int_prod {
        target { offset: 24 }
        exprs { vars: 0 coeffs: 1 offset: 5 }
        exprs { vars: 0 coeffs: 2 offset: 2 }
      }
    }
  )pb");
  SatParameters params;
  params.set_disable_constraint_expansion(true);
  params.set_symmetry_level(0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  int num_all_diffs = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kAllDiff) {
      ++num_all_diffs;
    }
  }
  EXPECT_EQ(num_all_diffs, 1);
}

TEST(PresolveTest, BoolXorHigherArityDuplicatePairCancellation) {
  // v0 == v3 causes v0 ^ v1 ^ v2 ^ v3 = 1 to cancel the (v0, v0) pair at
  // arity 4, reducing to v1 ^ v2 = 1 and deducing v1 == ~v2.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 3 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints { bool_xor { literals: [ 0, 1, 2, 3 ] } }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveTest, DuplicateBoolXorDetectedAcrossSignFlipsAndPermutations) {
  // ~v2 ^ v0 ^ ~v1 = 1 and v2 ^ v1 ^ v0 = 1 both normalize to [0, 1, 2].
  // Enforced v2 => (v1 ^ ~v0 = 1) and v2 => (~v1 ^ v0 = 1) both normalize to
  // [-1, 1]. DetectDuplicateConstraints merges each pair into one kBoolXor.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ -3, 0, -2 ] } }
    constraints { bool_xor { literals: [ 2, 1, 0 ] } }
    constraints {
      enforcement_literal: [ 2 ]
      bool_xor { literals: [ 1, -1 ] }
    }
    constraints {
      enforcement_literal: [ 2 ]
      bool_xor { literals: [ -2, 0 ] }
    }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_xor { literals: [ 0, 1, 2 ] } }
    constraints {
      enforcement_literal: [ 2 ]
      bool_xor { literals: [ -1, 1 ] }
    }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveTest, EnforcedBoolXorStripsEnforcementAndDeduplicatesWithClause) {
  // [v2, v3] => xor(v2, ~v3, v0) strips v2 (= 1) and ~v3 (= 0), leaving unary
  // [v2, v3] => xor(~v0), which canonicalizes to bool_or([-4, -3, -1]) and
  // deduplicates against an explicit duplicate clause.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 2, 3 ]
      bool_xor { literals: [ 2, -4, 0 ] }
    }
    constraints { bool_or { literals: [ -1, -4, -3 ] } }
    constraints {
      enforcement_literal: [ 1 ]
      bool_xor { literals: [ 1, 0, 2 ] }
    }
    constraints {
      enforcement_literal: [ 1 ]
      bool_xor { literals: [ -1, 2 ] }
    }
  )pb");
  SatParameters params;
  params.set_symmetry_level(0);
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved_model), "");
  const CpModelProto expected_presolved_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints { bool_or { literals: [ -4, -3, -1 ] } }
    constraints {
      enforcement_literal: [ 1 ]
      bool_xor { literals: [ -1, 2 ] }
    }
  )pb");
  EXPECT_THAT(presolved_model, EqualsProto(expected_presolved_model));
}

TEST(PresolveTest,
     PresolveOutputIsCanonicalEvenWhenPresolveDisabledOrPermuted) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      enforcement_literal: [ 1, 0, 1 ]
      lin_max {
        target {
          vars: [ 3, 0 ]
          coeffs: [ 1, 2 ]
        }
        exprs {
          vars: [ 2, 1 ]
          coeffs: [ 2, 3 ]
          offset: 1
        }
        exprs {
          vars: [ 3, 2 ]
          coeffs: [ -1, 1 ]
          offset: 4
        }
      }
    }
    constraints {
      linear {
        vars: [ 3, 2 ]
        coeffs: [ -2, 2 ]
        domain: [ 0, 4 ]
      }
    }
    constraints { bool_or { literals: [ 1, 0 ] } }
  )pb");

  SatParameters no_presolve_params;
  no_presolve_params.set_cp_model_presolve(false);
  const CpModelProto no_presolve_model =
      PresolveForTest(initial_model, no_presolve_params);
  EXPECT_EQ(ValidateCpModel(no_presolve_model,
                            CpModelValidationMode::kPresolvedModel),
            "");
  EXPECT_TRUE(ModelProtoIsCanonical(no_presolve_model));

  SatParameters permuted_params;
  permuted_params.set_permute_variable_randomly(true);
  permuted_params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto permuted_model =
      PresolveForTest(initial_model, permuted_params);
  EXPECT_EQ(
      ValidateCpModel(permuted_model, CpModelValidationMode::kPresolvedModel),
      "");
  EXPECT_TRUE(ModelProtoIsCanonical(permuted_model));
}

TEST(PresolveCpModelTest, RemovesUnperformedIntervalStubsWhenPresolveDisabled) {
  // Variable 0 is unfixed during ModelCopy, then fixed to 0 by canonicalizing
  // the size-1 at_most_one / bool_or (`bool_or { literals: [-1, -1] }`).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      enforcement_literal: [ 0 ]
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 2 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { offset: 3 }
        end { vars: 2 coeffs: 1 }
      }
    }
    constraints { bool_or { literals: [ -1, -1 ] } }
    constraints { no_overlap { intervals: [ 0, 1 ] } }
    constraints {
      no_overlap_2d {
        x_intervals: [ 0, 1 ]
        y_intervals: [ 1, 1 ]
      }
    }
    constraints {
      cumulative {
        capacity { offset: 5 }
        intervals: [ 0, 1 ]
        demands { offset: 2 }
        demands { offset: 3 }
      }
    }
  )pb");

  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");
  EXPECT_TRUE(ModelProtoIsCanonical(presolved));
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kInterval) {
      EXPECT_TRUE(ct.interval().has_start());
      EXPECT_TRUE(ct.interval().has_size());
      EXPECT_TRUE(ct.interval().has_end());
    }
  }

  // Also check with presolve enabled (which runs ApplyVariableMapping() before
  // RemoveEmptyConstraints()).
  SatParameters presolve_params;
  presolve_params.set_cp_model_presolve(true);
  const CpModelProto presolved_enabled =
      PresolveForTest(initial_model, presolve_params);
  EXPECT_EQ(ValidateCpModel(presolved_enabled,
                            CpModelValidationMode::kPresolvedModel),
            "");
  EXPECT_TRUE(ModelProtoIsCanonical(presolved_enabled));
  for (const ConstraintProto& ct : presolved_enabled.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kInterval) {
      EXPECT_TRUE(ct.interval().has_start());
      EXPECT_TRUE(ct.interval().has_size());
      EXPECT_TRUE(ct.interval().has_end());
    }
  }
}

TEST(PresolveCpModelTest,
     PresolveDisabledKeepsExpansionAffineEquivalencesInWorkingModel) {
  // Variable 0 (index in {0, 1}) selects between constants [0, 1] into boolean
  // target variable 1 (`element`), so ExpandElement records `var 1 == var 0`
  // via StoreBooleanEqualityRelation. Canonicalizing `bool_or { literals: [1,
  // 2] }` replaces `var 1` with its representative (`var 0`), leaving `var 1`
  // unused in working_model_. With `cp_model_presolve: false`, postsolve does
  // not run on `mapping_model`, so `EncodeAllAffineRelations()` must emit `var
  // 0 == var 1` into `working_model_` rather than offloading it to
  // `mapping_model`.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      element {
        linear_index { vars: 0 coeffs: 1 }
        linear_target { vars: 1 coeffs: 1 }
        exprs { offset: 0 }
        exprs { offset: 1 }
      }
    }
    constraints { bool_or { literals: [ 1, 2 ] } }
    objective {
      vars: [ 0, 1, 2 ]
      coeffs: [ 10, -5, 1 ]
    }
  )pb");

  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");
  EXPECT_TRUE(ModelProtoIsCanonical(presolved));

  Model model;
  *model.GetOrCreate<SatParameters>() = params;
  const CpSolverResponse response = SolveCpModel(initial_model, &model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), response.solution(1));
  EXPECT_TRUE(response.solution(1) == 1 || response.solution(2) == 1);
}

TEST(PresolveCpModelTest,
     EnforcedCircuitRoutesAndReservoirReplaceEnforcementLiterals) {
  // Variables:
  // 0: enf in [0, 1]
  // 1, 2: boolean arc/active literals in [0, 1]
  // 3, 4: integer time/demand vars in [1, 5]
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 5 ] }
    variables { domain: [ 1, 5 ] }
    # Enforced circuit where arc 0->1 has literal `enf` and self-loop 0->0 has
    # literal `~enf`. When `enf` is true, 0->1->0 must form a 2-cycle (so var 1
    # must be 1).
    constraints {
      enforcement_literal: [ 0 ]
      circuit {
        tails: [ 0, 1, 0, 1 ]
        heads: [ 1, 0, 0, 1 ]
        literals: [ 0, 1, -1, 2 ]
      }
    }
    # Enforced routes where 0->1 uses `enf` and 1->1 uses `~enf`.
    constraints {
      enforcement_literal: [ 0 ]
      routes {
        tails: [ 0, 1, 1 ]
        heads: [ 1, 0, 1 ]
        literals: [ 0, 1, -1 ]
      }
    }
    # Enforced reservoir (same-sign sum expansion with unfixed demand and `~enf`
    # inactive event).
    constraints {
      enforcement_literal: [ 0 ]
      reservoir {
        min_level: 0
        max_level: 4
        time_exprs { vars: 3 coeffs: 1 }
        time_exprs { vars: 4 coeffs: 1 }
        level_changes { vars: 3 coeffs: 1 }
        level_changes { vars: 4 coeffs: 10 }
        active_literals: [ 0, -1 ]
      }
    }
    # Enforced unexpanded variable-demand mixed-sign reservoir.
    constraints {
      enforcement_literal: [ 0 ]
      reservoir {
        min_level: -5
        max_level: 5
        time_exprs { vars: 3 coeffs: 1 }
        time_exprs { vars: 4 coeffs: 1 }
        level_changes { vars: 3 coeffs: 1 }
        level_changes { vars: 4 coeffs: -1 }
        active_literals: [ 0, -1 ]
      }
    }
    # Force `enf = 1` via objective to check feasible enforced solutions.
    objective {
      vars: [ 0, 3 ]
      coeffs: [ -10, 1 ]
    }
  )pb");

  for (const bool enable_presolve : {true, false}) {
    SatParameters params;
    params.set_cp_model_presolve(enable_presolve);
    const CpModelProto presolved = PresolveForTest(initial_model, params);
    EXPECT_EQ(
        ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel), "");
    EXPECT_TRUE(ModelProtoIsCanonical(presolved));

    Model model;
    *model.GetOrCreate<SatParameters>() = params;
    const CpSolverResponse response = SolveCpModel(initial_model, &model);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(response.solution(0), 1);
    EXPECT_EQ(response.solution(1), 1);
    EXPECT_EQ(response.solution(2), 0);
    EXPECT_EQ(response.solution(3), 1);
  }
}

TEST(PresolveCpModelTest,
     EnforcedReservoirWithLargeLevelChangeOffsetDoesNotOverflow) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -100, 100 ] }
    constraints {
      enforcement_literal: -2
      exactly_one { literals: [ -5, 0, 1, 2, 0, 0 ] }
    }
    constraints {
      enforcement_literal: 1
      reservoir {
        min_level: -354243663943431788
        max_level: 1498667567261978554
        time_exprs { offset: 1 }
        active_literals: -1
        level_changes { vars: 5 coeffs: -1 offset: -4611615649683210239 }
      }
    }
    search_strategy {
      variable_selection_strategy: CHOOSE_LOWEST_MIN
      domain_reduction_strategy: SELECT_MEDIAN_VALUE
    }
    search_strategy { exprs { vars: 3 coeffs: 2251631094839595986 offset: -1 } }
    floating_point_objective {}
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  for (const bool enable_presolve : {true, false}) {
    SatParameters params;
    params.set_cp_model_presolve(enable_presolve);
    const CpSolverResponse response =
        SolveWithParameters(initial_model, params);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
  }
}

TEST(PresolveCpModelTest, ReplaceVariableByEncodingMappingOverflowFallback) {
  // The range of x2 is 4e18 <= kint64max / 2, but the combined postsolve
  // constraint x2 = -2e18 * l1 + ... + 2e18 * l2 would have a range of 8e18.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables {
      domain: [
        -2000000000000000000,
        -2000000000000000000,
        0,
        10,
        2000000000000000000,
        2000000000000000000
      ]
    }
    constraints {
      enforcement_literal: 0
      linear {
        vars: 2
        coeffs: 1
        domain: [ 2000000000000000000, 2000000000000000000 ]
      }
    }
    constraints {
      enforcement_literal: -2
      linear {
        vars: 2
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints { bool_or { literals: [ 0 ] } }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
  EXPECT_EQ(response.solution(0), 1);
  EXPECT_EQ(response.solution(2), 2000000000000000000LL);
}

TEST(PresolveCpModelTest,
     VariableOnlyUsedInEncodingShrinksToBooleanDuringScan) {
  // Variable 3 in [0, 2] is only used in linear1 constraints, while variable 4
  // in [0, 2] is processed first in ProcessVariablesOnlyUsedInEncoding and has
  // an impossible enforced linear1 (b0 => v4 == 10, impossible) that fixes
  // b0 = 0, i.e., ~b0 = 1. Canonicalizing (~b0 => v3 in [0, 1]) inside
  // TryToReplaceVariableByItsEncoding(3) shrinks v3 to Boolean [0, 1], which
  // must abort v3's integer-encoding replacement rather than using v3 as its
  // own encoding literal and then marking v3 removed.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 1 ]
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: [ 2 ]
      linear {
        vars: 3
        coeffs: 1
        domain: [ 2, 2 ]
      }
    }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: 4
        coeffs: 1
        domain: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 1 ]
      linear {
        vars: 4
        coeffs: 1
        domain: [ 0, 0 ]
      }
    }
    constraints { bool_or { literals: [ 1, 2 ] } }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  // Also directly exercise partition restriction shrinking var to [0, 1].
  const CpModelProto partition_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ -1, 3 ] }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 1 ]
      linear {
        vars: 3
        coeffs: 1
        domain: [ 0, 2 ]
      }
    }
    constraints {
      enforcement_literal: [ 2 ]
      linear {
        vars: 3
        coeffs: 1
        domain: [ 1, 1 ]
        domain: [ 3, 3 ]
      }
    }
    constraints { bool_or { literals: [ 0, 1, 2 ] } }
  )pb");
  ASSERT_EQ(ValidateCpModel(partition_model), "");

  for (const CpModelProto* proto : {&initial_model, &partition_model}) {
    const CpSolverResponse response = Solve(*proto);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(*proto, response.solution()));
  }
}

TEST(PresolveCpModelTest,
     ExpandAutomatonAndElementDemoteSizeTwoVarDuringExpansion) {
  // 1. Enforced automaton referencing size-2 non-Boolean variable v1 in
  // {10, 20}: step 0 encodes v1 via GetOrCreateVarValueEncoding (demoting v1 to
  // a new Boolean representative), and step 1 restricts v1 to {10} in
  // EnforcedDomains, exercising MaybeAddEnforcedDomainConstraints().
  // 2. Element where index (v2 - 1) and target (v2) share size-2 non-Boolean
  // variable v2 in {1, 2} that also appears in exprs, exercising
  // ExpandElementWhenTargetShareVarWithIndex().
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 10, 10, 20, 20 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      enforcement_literal: [ 0 ]
      automaton {
        starting_state: 0
        final_states: [ 2 ]
        transition_tail: [ 0, 0, 1 ]
        transition_head: [ 1, 1, 2 ]
        transition_label: [ 10, 20, 10 ]
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
      }
    }
    constraints {
      element {
        linear_index { vars: 2 coeffs: 1 offset: -1 }
        linear_target { vars: 2 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        exprs { vars: 3 coeffs: 1 }
      }
    }
    constraints { bool_or { literals: [ 0 ] } }
  )pb");
  ASSERT_EQ(ValidateCpModel(model_proto), "");

  SatParameters params;
  params.set_cp_model_presolve(false);
  const CpSolverResponse no_presolve = SolveWithParameters(model_proto, params);
  ASSERT_EQ(no_presolve.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, no_presolve.solution()));
  EXPECT_EQ(no_presolve.solution(1), 10);

  const CpSolverResponse with_presolve = Solve(model_proto);
  ASSERT_EQ(with_presolve.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, with_presolve.solution()));
  EXPECT_EQ(with_presolve.solution(1), 10);
}

TEST(PresolveCpModelTest, ExpandTableAfterEarlierExpansionDemotesTableVar) {
  // PresolveTable shrinks v0 from [10, 25] to {10, 20} during
  // PresolveToFixPoint(). In ExpandCpModel() Pass 1, expanding the enforced
  // automaton first encodes v0 via GetOrCreateVarValueEncoding(),
  // canonicalizing v0 into 10 * b + 10; expanding the table next must re-run
  // NormalizeTable after CanonicalizeConstraint() substitutes 10 * b + 10
  // into table.exprs(0).
  const CpModelProto model_proto = ParseTestProto(R"pb(
    variables { domain: [ 10, 25 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 2 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      enforcement_literal: [ 4 ]
      automaton {
        starting_state: 0
        final_states: [ 1 ]
        transition_tail: [ 0, 0 ]
        transition_head: [ 1, 1 ]
        transition_label: [ 10, 20 ]
        exprs { vars: 0 coeffs: 1 }
      }
    }
    constraints {
      table {
        exprs { vars: 0 coeffs: 1 }
        exprs { vars: 1 coeffs: 1 }
        exprs { vars: 2 coeffs: 1 }
        values: [ 10, 0, 1, 10, 1, 2, 20, 2, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 2, 3 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 5 ]
      }
    }
    constraints { bool_or { literals: [ 4 ] } }
  )pb");
  ASSERT_EQ(ValidateCpModel(model_proto), "");

  const CpSolverResponse response = Solve(model_proto);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(model_proto, response.solution()));
}

TEST(PresolveCpModelTest,
     DegreeTwoAndDuplicatePresolveCanonicalizeBeforeCopyingVariables) {
  // Exercises degree-2 AMO resolution and duplicate-constraint target equality
  // creation when an earlier equality in the same pass demotes a variable.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    variables { domain: [ 0, 10 ] }
    constraints {
      linear {
        vars: [ 1, 2 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints { exactly_one { literals: [ 0, 1 ] } }
    constraints { exactly_one { literals: [ -1, 3 ] } }
    constraints {
      lin_max {
        target { vars: 4 coeffs: 1 }
        exprs { vars: 6 coeffs: 1 }
        exprs { vars: 7 coeffs: 1 }
      }
    }
    constraints {
      lin_max {
        target { vars: 5 coeffs: 1 }
        exprs { vars: 6 coeffs: 1 }
        exprs { vars: 7 coeffs: 1 }
      }
    }
    constraints {
      lin_max {
        target { vars: 5 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
        exprs { offset: 2 }
      }
    }
    constraints {
      lin_max {
        target { vars: 6 coeffs: 1 }
        exprs { vars: 4 coeffs: 1 }
        exprs { offset: 2 }
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
}

TEST(PresolveCpModelTest,
     DetectDuplicateConstraintsPreservesTighterDuplicateWhenRepBecomesTrivial) {
  // Mirrors 2024_aircraft-disassembly_B737NG-600-04-Anon_no_presolve: c0, c1,
  // and c2 share (vars: [0, 1], coeffs: [1, -1]) with different linear domains.
  // After tightening v0 to {43, 46} and v1 to [47, 48], v0 - v1 is in [-5, -1],
  // so c1 ([-104, -4]) is still constraining while c0 ([-104, 0]) is redundant;
  // merging their RHS domains into c0 must preserve [-104, -4].
  CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 17, 121 ] }
    variables { domain: [ 17, 121 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ -104, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ -104, -4 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ -104, 3 ]
      }
    }
  )pb");
  Model model;
  CpModelProto mapping_model;
  PresolveContext context(&model, &cp_model, &mapping_model);
  std::vector<int> mapping;
  CpModelPresolver presolver(&context, &mapping);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);

  ASSERT_TRUE(
      !context.IntersectDomainWith(0, Domain::FromValues({43, 46})).unsat());
  ASSERT_TRUE(!context.IntersectDomainWith(1, Domain(47, 48)).unsat());
  ASSERT_EQ(presolver.DetectDuplicateConstraints(), kOk);
  context.WriteVariableDomainsToProto();

  const CpSolverResponse response = Solve(cp_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.solution(0), 43);
  EXPECT_LE(response.solution(0) - response.solution(1), -4);
}

TEST(PresolveCpModelTest,
     DetectDuplicateConstraintsHandlesFalsifiedRepresentativeGroup) {
  // c0, c1, and c2 share enforcement literals [0, 1] and linear expression v2
  // (in [0, 2]) with domains [0, 0], [1, 1], and [0, 1]. Merging c0 and c1
  // yields an empty domain, so MarkConstraintAsFalse rewrites c0 into 0 => ~1
  // (kBoolAnd), and c2 must still be removed as part of the same duplicate
  // group.
  CpModelProto cp_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 2 ] }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ 0, 1 ]
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 0, 1 ]
      }
    }
  )pb");
  Model model;
  CpModelProto mapping_model;
  PresolveContext context(&model, &cp_model, &mapping_model);
  std::vector<int> mapping;
  CpModelPresolver presolver(&context, &mapping);
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  ASSERT_EQ(cp_model.constraints(2).constraint_case(),
            ConstraintProto::kLinear);

  ASSERT_EQ(presolver.DetectDuplicateConstraints(), kOk);
  EXPECT_EQ(cp_model.constraints(0).constraint_case(),
            ConstraintProto::kBoolAnd);
  EXPECT_EQ(cp_model.constraints(2).constraint_case(),
            ConstraintProto::CONSTRAINT_NOT_SET);
}

TEST(PresolveCpModelTest,
     ExtractEncodingFromLinearUsesLiteralRepresentativesAfterEarlierDemotion) {
  // v0 is already an encoding literal for (v4 == 1). During
  // ExtractEncodingFromLinear(), processing the first linear equality
  // (v4 = 1*v1 + 2*v2 + 3*v3) with exactly_one(v1, v2, v3) calls
  // InsertVarValueEncoding(v1, v4, 1), demoting v1 -> v0. Processing the second
  // linear equality (v5 = 1*v1 + 1*v2 + 3*v3) in the same pass must use
  // GetLiteralRepresentative(v1) when emitting implications and bool_or.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 5 ] }
    variables { domain: [ 0, 5 ] }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: [ 4 ]
        coeffs: [ 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      enforcement_literal: [ -1 ]
      linear {
        vars: [ 4 ]
        coeffs: [ 1 ]
        domain: [ 0, 0, 2, 5 ]
      }
    }
    constraints { exactly_one { literals: [ 1, 2, 3 ] } }
    constraints {
      linear {
        vars: [ 4, 1, 2, 3 ]
        coeffs: [ 1, -1, -2, -3 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 5, 1, 2, 3 ]
        coeffs: [ 1, -1, -1, -3 ]
        domain: [ 0, 0 ]
      }
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
}

TEST(PresolveCpModelTest,
     DuplicateAndAlmostIdenticalLinearGuardsSkipOverflowingDifferences) {
  constexpr int64_t kLarge = std::numeric_limits<int64_t>::max() / 3;

  // Two duplicate int_prod constraints with distinct targets in [0, kLarge]:
  // creating target_a - target_b == 0 would have span 2 * kLarge > kint64max/2,
  // so DetectDuplicateConstraints must keep both constraints and solve cleanly.
  CpModelProto dup_model;
  for (int i = 0; i < 4; ++i) {
    FillDomainInProto(Domain(0, i < 2 ? kLarge : 100),
                      dup_model.add_variables());
  }
  for (int t = 0; t < 2; ++t) {
    auto* prod = dup_model.add_constraints()->mutable_int_prod();
    prod->mutable_target()->add_vars(t);
    prod->mutable_target()->add_coeffs(1);
    for (int v : {2, 3}) {
      auto* e = prod->add_exprs();
      e->add_vars(v);
      e->add_coeffs(1);
    }
  }
  ASSERT_EQ(ValidateCpModel(dup_model), "");
  const CpSolverResponse dup_response = Solve(dup_model);
  ASSERT_EQ(dup_response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(dup_model, dup_response.solution()));

  // Almost-identical linear equalities: x0 + x1 + x2 == 10 and
  // x0 + x1 + x3 == 10 with x2, x3 in [0, kLarge]: c1 - c2 = x2 - x3 == 0 has
  // span 2 * kLarge > kint64max / 2 and must be skipped without overflow.
  CpModelProto almost_model;
  FillDomainInProto(Domain(0, 10), almost_model.add_variables());
  FillDomainInProto(Domain(0, 10), almost_model.add_variables());
  FillDomainInProto(Domain(0, kLarge), almost_model.add_variables());
  FillDomainInProto(Domain(0, kLarge), almost_model.add_variables());
  for (int extra_var : {2, 3}) {
    auto* lin = almost_model.add_constraints()->mutable_linear();
    for (int v : {0, 1, extra_var}) {
      lin->add_vars(v);
      lin->add_coeffs(1);
    }
    lin->add_domain(10);
    lin->add_domain(10);
  }
  ASSERT_EQ(ValidateCpModel(almost_model), "");
  const CpSolverResponse almost_response = Solve(almost_model);
  ASSERT_EQ(almost_response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(almost_model, almost_response.solution()));

  // PresolveVarOnlyInLinMaxAndLinear: var0 appears only in t = max(3 * var0,
  // x3) and var0 + x1 - x2 == 0 with x1, x2 in [0, kSpan]. Substituting
  // var0 = -x1 + x2 into 3 * var0 would produce -3 * x1 + 3 * x2 with span
  // 6 * kSpan > kint64max / 2, so the substitution must be skipped cleanly.
  constexpr int64_t kSpan = std::numeric_limits<int64_t>::max() / 5;
  CpModelProto lin_max_sub_model;
  FillDomainInProto(Domain(0, 10), lin_max_sub_model.add_variables());     // 0
  FillDomainInProto(Domain(0, kSpan), lin_max_sub_model.add_variables());  // 1
  FillDomainInProto(Domain(0, kSpan), lin_max_sub_model.add_variables());  // 2
  FillDomainInProto(Domain(0, 30), lin_max_sub_model.add_variables());     // 3
  FillDomainInProto(Domain(0, 10), lin_max_sub_model.add_variables());     // 4
  FillDomainInProto(Domain(0, 1), lin_max_sub_model.add_variables());      // 5
  auto* lm = lin_max_sub_model.add_constraints()->mutable_lin_max();
  lm->mutable_target()->add_vars(3);
  lm->mutable_target()->add_coeffs(1);
  auto* lm_e0 = lm->add_exprs();
  lm_e0->add_vars(0);
  lm_e0->add_coeffs(3);
  auto* lm_e1 = lm->add_exprs();
  lm_e1->add_vars(4);
  lm_e1->add_coeffs(1);
  auto* eq = lin_max_sub_model.add_constraints()->mutable_linear();
  const std::pair<int, int64_t> eq_terms[] = {{0, 1}, {1, 1}, {2, -1}};
  for (const auto [v, c] : eq_terms) {
    eq->add_vars(v);
    eq->add_coeffs(c);
  }
  eq->add_domain(0);
  eq->add_domain(0);
  // Keep x1 and x2 from being eliminated by free-variable / domination rules.
  for (int v : {1, 2}) {
    ConstraintProto* enf = lin_max_sub_model.add_constraints();
    enf->add_enforcement_literal(5);
    enf->mutable_linear()->add_vars(v);
    enf->mutable_linear()->add_coeffs(1);
    enf->mutable_linear()->add_domain(1);
    enf->mutable_linear()->add_domain(kSpan);
  }
  for (int v : {3, 4, 5}) {
    lin_max_sub_model.mutable_objective()->add_vars(v);
    lin_max_sub_model.mutable_objective()->add_coeffs(1);
  }
  ASSERT_EQ(ValidateCpModel(lin_max_sub_model), "");
  const CpSolverResponse sub_response = Solve(lin_max_sub_model);
  ASSERT_EQ(sub_response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(lin_max_sub_model, sub_response.solution()));
}

TEST(PresolveCpModelTest, LargeDomainModelsAvoidOverflowingAffineRelations) {
  constexpr int64_t kHalfMax = std::numeric_limits<int64_t>::max() / 2;
  constexpr int64_t kLarge = kHalfMax - 100;

  // Subcase 1: 2-value encodings on large domains (`var 0` in {0, kLarge},
  // `var 1` in {10, kLarge + 10}) must not emit overflowing affine relations
  // into `mapping_model_`, so both `presolved_model` and `mapping_model` pass
  // strict kPresolvedModel validation and solve cleanly under both postsolve
  // paths.
  {
    CpModelProto initial_model;
    FillDomainInProto(Domain::FromValues({0, kLarge}),
                      initial_model.add_variables());  // 0
    FillDomainInProto(Domain::FromValues({10, kLarge + 10}),
                      initial_model.add_variables());                // 1
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());  // 2
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());  // 3
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());  // 4

    auto add_enforced_eq = [&](int lit, int var, int64_t value) {
      ConstraintProto* ct = initial_model.add_constraints();
      ct->add_enforcement_literal(lit);
      auto* lin = ct->mutable_linear();
      lin->add_vars(var);
      lin->add_coeffs(1);
      lin->add_domain(value);
      lin->add_domain(value);
    };
    add_enforced_eq(2, 0, kLarge);
    add_enforced_eq(NegatedRef(2), 0, 0);
    add_enforced_eq(2, 1, kLarge + 10);
    add_enforced_eq(NegatedRef(2), 1, 10);
    auto* xor_ct = initial_model.add_constraints()->mutable_bool_xor();
    xor_ct->add_literals(2);
    xor_ct->add_literals(3);
    xor_ct->add_literals(4);
    ASSERT_EQ(ValidateCpModel(initial_model), "");

    CpModelProto presolved_model = initial_model;
    CpModelProto mapping_model;
    std::vector<int> postsolve_mapping;
    Model presolve_env;
    PresolveContext context(&presolve_env, &presolved_model, &mapping_model);
    CpModelPresolver presolver(&context, &postsolve_mapping);
    ASSERT_EQ(presolver.Presolve(), CpSolverStatus::UNKNOWN);
    EXPECT_EQ(ValidateCpModel(presolved_model,
                              CpModelValidationMode::kPresolvedModel),
              "");
    EXPECT_EQ(
        ValidateCpModel(mapping_model, CpModelValidationMode::kPresolvedModel),
        "");
    EXPECT_EQ(
        ValidateCpModel(mapping_model, CpModelValidationMode::kMappingModel),
        "");

    for (const bool full_solver_postsolve : {false, true}) {
      Model model;
      SatParameters params;
      params.set_debug_postsolve_with_full_solver(full_solver_postsolve);
      model.Add(NewSatParameters(params));
      const CpSolverResponse response = SolveCpModel(initial_model, &model);
      ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
      EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
      EXPECT_EQ(response.solution(0), kLarge * response.solution(2));
      EXPECT_EQ(response.solution(1), kLarge * response.solution(2) + 10);
    }
  }

  // Subcase 2: Shifted small-span discrete domains near kHalfMax
  // (`TryToSimplifyDomain` 2-value and gcd) and dual affine relation
  // (`var_domination`) on a large domain must also preserve strict overflow
  // preconditions.
  for (const auto& [domain, target_value, with_objective] :
       std::vector<std::tuple<Domain, int64_t, bool>>{
           {Domain::FromValues({kHalfMax - 10, kHalfMax}), kHalfMax, false},
           {Domain::FromValues({kHalfMax - 20, kHalfMax - 10, kHalfMax}),
            kHalfMax, false},
           {Domain(0, kLarge), kLarge, true},
       }) {
    CpModelProto initial_model;
    FillDomainInProto(domain, initial_model.add_variables());        // 0
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());  // 1 (enf)
    FillDomainInProto(Domain(0, 1), initial_model.add_variables());  // 2 (aux)

    ConstraintProto* ct = initial_model.add_constraints();
    ct->add_enforcement_literal(1);
    auto* lin = ct->mutable_linear();
    lin->add_vars(0);
    lin->add_coeffs(1);
    lin->add_domain(target_value);
    lin->add_domain(target_value);

    auto* clause = initial_model.add_constraints()->mutable_bool_or();
    clause->add_literals(1);
    clause->add_literals(2);

    if (with_objective) {
      initial_model.mutable_objective()->add_vars(0);
      initial_model.mutable_objective()->add_coeffs(1);
      initial_model.mutable_objective()->add_vars(2);
      initial_model.mutable_objective()->add_coeffs(10);
    }
    ASSERT_EQ(ValidateCpModel(initial_model), "");

    const CpSolverResponse response = Solve(initial_model);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
  }
}

TEST(PresolveCpModelTest,
     PureSatPresolvePreservesFixedAndUnreferencedAssumptions) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: used in clause
    variables { domain: [ 0, 0 ] }  # 1: fixed unreferenced assumption
    variables { domain: [ 0, 1 ] }  # 2: unfixed unreferenced assumption
    constraints { bool_or { literals: [ 0, 2 ] } }
    assumptions: [ 1, 2 ]
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  for (const bool keep_all : {false, true}) {
    CpModelProto presolved_model = initial_model;
    CpModelProto mapping_model;
    std::vector<int> postsolve_mapping;
    Model presolve_env;
    auto* params = presolve_env.GetOrCreate<SatParameters>();
    params->set_cp_model_pure_sat_presolve(true);
    params->set_keep_all_feasible_solutions_in_presolve(keep_all);
    PresolveContext context(&presolve_env, &presolved_model, &mapping_model);
    CpModelPresolver presolver(&context, &postsolve_mapping);
    ASSERT_EQ(presolver.Presolve(), CpSolverStatus::UNKNOWN);
    EXPECT_EQ(presolved_model.assumptions_size(), 2);
    EXPECT_THAT(mapping_model.assumptions(), testing::ElementsAre(1, 2));
  }
}

TEST(PresolveCpModelTest,
     FinalizeAffineRelationsPropagatesFixedRepresentativeToPinnedVar) {
  // var 1 is pinned by a test-only dummy_constraint and becomes
  // affine-equivalent to var 0. After expansion, probing/clause merging fixes
  // var 0 = 1 without touching var 1 (since upward-only domain propagation
  // leaves var 1 unfixed and its degree stays 2). FinalizeAffineRelations()
  // must propagate var 0's fixed value down to var 1 instead of crashing on a
  // fixed representative.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints { bool_or { literals: [ 0, 2 ] } }
    constraints { bool_or { literals: [ 0, -3 ] } }
    constraints { dummy_constraint { vars: [ 1 ] } }
  )pb");

  CpModelProto presolved_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> postsolve_mapping;
  Model presolve_env;
  presolve_env.GetOrCreate<SatParameters>()->set_cp_model_probing_level(0);
  PresolveContext context(&presolve_env, &presolved_model, &mapping_model);
  CpModelPresolver presolver(&context, &postsolve_mapping);
  ASSERT_EQ(presolver.Presolve(), CpSolverStatus::UNKNOWN);
  EXPECT_EQ(presolved_model.constraints_size(), 0);
  ASSERT_EQ(presolved_model.variables_size(), 1);
  EXPECT_EQ(ReadDomainFromProto(presolved_model.variables(0)), Domain(1));
}

TEST(PresolveCpModelTest, PresolveMapsAssumptionsToAffineRepresentatives) {
  // Unfixed affine-equivalent assumptions (positive and negated) are remapped
  // onto their representative without emitting extra affine equality
  // constraints, while `mapping_model.assumptions()` tracks original literals.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }  # 0: representative
      variables { domain: [ 0, 1 ] }  # 1: == 0
      variables { domain: [ 0, 1 ] }  # 2: == 1 - 0
      variables { domain: [ 0, 1 ] }  # 3: used in clause with 0
      constraints {
        linear {
          vars: [ 0, 1 ]
          coeffs: [ 1, -1 ]
          domain: [ 0, 0 ]
        }
      }
      constraints {
        linear {
          vars: [ 0, 2 ]
          coeffs: [ 1, 1 ]
          domain: [ 1, 1 ]
        }
      }
      constraints { bool_or { literals: [ 0, 3 ] } }
      assumptions: [ 1, 2 ]
    )pb");
    ASSERT_EQ(ValidateCpModel(initial_model), "");

    CpModelProto presolved_model = initial_model;
    CpModelProto mapping_model;
    std::vector<int> postsolve_mapping;
    Model presolve_env;
    presolve_env.GetOrCreate<SatParameters>()
        ->set_keep_all_feasible_solutions_in_presolve(true);
    PresolveContext context(&presolve_env, &presolved_model, &mapping_model);
    CpModelPresolver presolver(&context, &postsolve_mapping);
    ASSERT_EQ(presolver.Presolve(), CpSolverStatus::UNKNOWN);

    // No linear equalities should remain; only the clause (converted to
    // bool_and) survives.
    ASSERT_EQ(presolved_model.constraints_size(), 1);
    EXPECT_EQ(presolved_model.constraints(0).constraint_case(),
              ConstraintProto::kBoolAnd);
    EXPECT_EQ(presolved_model.variables_size(), 2);
    ASSERT_EQ(presolved_model.assumptions_size(), 2);
    EXPECT_EQ(presolved_model.assumptions(1),
              NegatedRef(presolved_model.assumptions(0)));
    EXPECT_THAT(mapping_model.assumptions(), testing::ElementsAre(1, 2));
  }

  // When an assumption's affine representative becomes fixed to true during
  // presolve, the assumption is dropped cleanly and postsolve recovers it.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        linear {
          vars: [ 0, 1 ]
          coeffs: [ 1, -1 ]
          domain: [ 0, 0 ]
        }
      }
      constraints { bool_or { literals: [ 0, 2 ] } }
      constraints { bool_or { literals: [ 0, -3 ] } }
      assumptions: [ 1 ]
    )pb");
    ASSERT_EQ(ValidateCpModel(initial_model), "");

    CpModelProto presolved_model = initial_model;
    CpModelProto mapping_model;
    std::vector<int> postsolve_mapping;
    Model presolve_env;
    PresolveContext context(&presolve_env, &presolved_model, &mapping_model);
    CpModelPresolver presolver(&context, &postsolve_mapping);
    ASSERT_EQ(presolver.Presolve(), CpSolverStatus::UNKNOWN);
    EXPECT_THAT(presolved_model.assumptions(), testing::IsEmpty());
    EXPECT_THAT(mapping_model.assumptions(), testing::IsEmpty());

    const CpSolverResponse response = Solve(initial_model);
    ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
    EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
    EXPECT_EQ(response.solution(0), 1);
    EXPECT_EQ(response.solution(1), 1);
  }
}

TEST(PresolveCpModelTest, DeduplicatesRenamedCircuitConstraint) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      circuit {
        tails: [ 0, 0, 1, 1, 2, 2 ]
        heads: [ 1, 2, 0, 2, 0, 1 ]
        literals: [ 0, 1, 2, 3, 4, 5 ]
      }
    }
    constraints {
      circuit {
        tails: [ 1, 0, 2, 1, 0, 2 ]
        heads: [ 0, 1, 1, 2, 2, 0 ]
        literals: [ 5, 3, 1, 4, 2, 0 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  int num_circuits = 0;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kCircuit) ++num_circuits;
  }
  EXPECT_EQ(num_circuits, 1);
}

TEST(PresolveCpModelTest,
     VariableOnlyUsedInEncodingObjectiveOverflowDoesNotLoop) {
  // Variable 0 in [0, 10000] has objective activity 1e18 <= kint64max / 2, but
  // expanding its 10 order-encoding constraints into the objective sums to
  // ~1.1e19 > kint64max / 2. TryToReplaceVariableByItsEncoding() must abort
  // before creating encoding literals/constraints; otherwise the newly added
  // constraints re-queue var 0 in PresolveToFixPoint() and cause a runaway
  // blowup of variables and clauses.
  CpModelProto initial_model;
  auto* x_var = initial_model.add_variables();
  x_var->add_domain(0);
  x_var->add_domain(10000);
  initial_model.mutable_objective()->add_vars(0);
  initial_model.mutable_objective()->add_coeffs(100'000'000'000'000LL);

  for (int i = 1; i <= 10; ++i) {
    auto* b = initial_model.add_variables();
    b->add_domain(0);
    b->add_domain(1);
    auto* ct = initial_model.add_constraints();
    ct->add_enforcement_literal(i);
    ct->mutable_linear()->add_vars(0);
    ct->mutable_linear()->add_coeffs(1);
    ct->mutable_linear()->add_domain(i * 1000);
    ct->mutable_linear()->add_domain(10000);
  }
  auto* clause = initial_model.add_constraints()->mutable_bool_or();
  clause->add_literals(3);
  clause->add_literals(5);
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters{});
  EXPECT_LE(presolved.variables_size(), initial_model.variables_size());
  EXPECT_LE(presolved.constraints_size(), initial_model.constraints_size());

  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
  EXPECT_EQ(response.solution(0), 3000);
}

TEST(PresolveCpModelTest, ObjectiveDivideByGcdDoesNotOverflowScalingFactor) {
  // First canonicalization divides the objective by kint64max / 2. Substituting
  // var 0 via var 0 + 4 * var 1 + 4 * var 2 == 4 then yields coefficients
  // divisible by 4; dividing again would overflow integer_scaling_factor.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 4, 4 ]
        domain: [ 4, 4 ]
      }
    }
    objective {
      vars: [ 0 ]
      coeffs: [ -4611686018427387903 ]
    }
  )pb");
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  const CpModelProto presolved =
      PresolveForTest(initial_model, SatParameters{});
  EXPECT_EQ(ValidateCpModel(presolved, CpModelValidationMode::kPresolvedModel),
            "");
  EXPECT_TRUE(presolved.objective().vars().empty());

  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_TRUE(SolutionIsFeasible(initial_model, response.solution()));
  EXPECT_EQ(response.objective_value(), 0.0);
}

TEST(PresolveCpModelTest, SetPPCSubsetClampsShiftedRhs) {
  // Shifting a one-sided canonical linear RHS whose lower bound is
  // -kint64max / 2 by -best (best = 1) must clamp the new RHS back into
  // [-kint64max / 2, kint64max / 2] so kPresolvedModel validation succeeds.
  {
    CpModelProto working_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints { exactly_one { literals: [ 0, 1, 2 ] } }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 1, 1, 1, 2 ]
          domain: [ -4611686018427387903, 2 ]
        }
      }
    )pb");
    ASSERT_EQ(
        ValidateCpModel(working_model, CpModelValidationMode::kPresolvedModel),
        "");

    Model model;
    CpModelProto mapping_model;
    std::vector<int> postsolve_mapping;
    PresolveContext context(&model, &working_model, &mapping_model);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    CpModelPresolver presolver(&context, &postsolve_mapping);
    ASSERT_EQ(presolver.ProcessSetPPC(), kOk);
    EXPECT_EQ(
        ValidateCpModel(working_model, CpModelValidationMode::kPresolvedModel),
        "");
    EXPECT_THAT(working_model.constraints(1).linear(),
                testing::EqualsProto(R"pb(
                  vars: [ 3 ]
                  coeffs: [ 2 ]
                  domain: [ -4611686018427387903, 1 ]
                )pb"));
  }

  // Symmetric upper-bound case: shifting +kint64max / 2 by -best (best = -1)
  // must clamp back to +kint64max / 2.
  {
    CpModelProto working_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 2 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints { exactly_one { literals: [ 1, 2, 3 ] } }
      constraints {
        linear {
          vars: [ 0, 1, 2, 3 ]
          coeffs: [ 2, -1, -1, -1 ]
          domain: [ 0, 4611686018427387903 ]
        }
      }
    )pb");
    ASSERT_EQ(
        ValidateCpModel(working_model, CpModelValidationMode::kPresolvedModel),
        "");

    Model model;
    CpModelProto mapping_model;
    std::vector<int> postsolve_mapping;
    PresolveContext context(&model, &working_model, &mapping_model);
    ASSERT_EQ(context.InitializeNewDomains(), kOk);
    CpModelPresolver presolver(&context, &postsolve_mapping);
    ASSERT_EQ(presolver.ProcessSetPPC(), kOk);
    EXPECT_EQ(
        ValidateCpModel(working_model, CpModelValidationMode::kPresolvedModel),
        "");
    EXPECT_THAT(working_model.constraints(1).linear(),
                testing::EqualsProto(R"pb(
                  vars: [ 0 ]
                  coeffs: [ 2 ]
                  domain: [ 1, 4611686018427387903 ]
                )pb"));
  }
}

TEST(PresolveCpModelTest, SetPPCSubsetCoeffShiftOverflow) {
  // Regression test: ProcessSetPPC() first fixes vars 6..20 to 0 via
  // bool_or(0, 1, 2) in at_most_one, and then visits overlapping exactly_one
  // subsets C1..C6 of the linear constraint. Without skipping stale subsets
  // containing fixed literals, PossibleIntegerOverflow() treats fixed-to-0
  // terms as contributing 0 while repeated `coeff -= best` shifts grow their
  // coefficients past INT64_MAX (signed int64_t overflow UB).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }         # 0: t0
    variables { domain: [ 0, 1 ] }         # 1: t1
    variables { domain: [ 0, 1 ] }         # 2: t2
    variables { domain: [ 0, 1 ] }         # 3: a0 (unique to C1 -> watched)
    variables { domain: [ 0, 1 ] }         # 4: a1
    variables { domain: [ 0, 1 ] }         # 5: a2
    variables { domain: [ 0, 1 ] }         # 6: u2 (unique to C2)
    variables { domain: [ 0, 1 ] }         # 7: u3 (unique to C3)
    variables { domain: [ 0, 1 ] }         # 8: u4 (unique to C4)
    variables { domain: [ 0, 1 ] }         # 9: u5 (unique to C5)
    variables { domain: [ 0, 1 ] }         # 10: u6 (unique to C6)
    variables { domain: [ 0, 1 ] }         # 11: x0
    variables { domain: [ 0, 1 ] }         # 12: x1
    variables { domain: [ 0, 1 ] }         # 13: w0
    variables { domain: [ 0, 1 ] }         # 14: w1
    variables { domain: [ 0, 1 ] }         # 15: p0
    variables { domain: [ 0, 1 ] }         # 16: p1
    variables { domain: [ 0, 1 ] }         # 17: v0
    variables { domain: [ 0, 1 ] }         # 18: y0
    variables { domain: [ 0, 1 ] }         # 19: y1
    variables { domain: [ 0, 1 ] }         # 20: z0
    variables { domain: [ 0, 1 ] }         # 21: q (unfixed in C2..C6)
    variables { domain: [ 0, 1 ] }         # 22: e0 (enforcement of linear)
    variables { domain: [ -1000, 1000 ] }  # 23: r (slack)
    constraints { bool_or { literals: [ 0, 1, 2 ] } }
    constraints {
      at_most_one {
        literals: [
          0,
          1,
          2,
          6,
          7,
          8,
          9,
          10,
          11,
          12,
          13,
          14,
          15,
          16,
          17,
          18,
          19,
          20
        ]
      }
    }
    constraints {
      exactly_one { literals: [ 3, 4, 5, 11, 12, 13, 14, 15, 16, 17 ] }
    }
    constraints { exactly_one { literals: [ 6, 11, 12, 18, 19, 20, 21 ] } }
    constraints { exactly_one { literals: [ 7, 13, 14, 18, 19, 20, 21 ] } }
    constraints { exactly_one { literals: [ 8, 15, 16, 18, 19, 20, 21 ] } }
    constraints { exactly_one { literals: [ 9, 17, 18, 19, 21 ] } }
    constraints { exactly_one { literals: [ 10, 17, 20, 21 ] } }
    constraints {
      linear {
        vars: [ 0, 23 ]
        coeffs: [ 1, 1 ]
        domain: [ -1000, 1000 ]
      }
    }
    constraints {
      enforcement_literal: [ 22 ]
      linear {
        vars: [
          3,  4,  5,  6,  7,  8,  9,  10, 11, 12,
          13, 14, 15, 16, 17, 18, 19, 20, 21, 23
        ]
        coeffs: [
          1500000000000000000,
          1500000000000000000,
          1500000000000000000,
          102,
          103,
          104,
          105,
          106,
          -1,
          -1,
          -2,
          -2,
          -3,
          -3,
          -4,
          1,
          1,
          2,
          10,
          1
        ]
        domain: [ -500, 1500000000000000500 ]
      }
    }
  )pb");

  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  params.set_cp_model_probing_level(0);
  params.set_cp_model_use_sat_presolve(false);
  params.set_symmetry_level(0);
  params.set_merge_at_most_one_work_limit(0.0);
  params.set_max_presolve_iterations(1);
  const CpModelProto presolved_model = PresolveForTest(initial_model, params);
  EXPECT_EQ(
      ValidateCpModel(presolved_model, CpModelValidationMode::kPresolvedModel),
      "");
}

TEST(PresolveCpModelTest,
     ArenaBackedPresolveReusesSlotsAcrossSatAndCliquePasses) {
  // Build a MaxSAT-like Boolean model with 120 3-clauses (below the 127-slot
  // RepeatedPtrField capacity tier) plus an objective so PresolvePureSatPart(),
  // Probe() MaxClique, and ConvertToBoolAnd() run across iterations without
  // taking the pure-SAT shortcut.
  CpModelProto initial_model;
  constexpr int kNumVars = 40;
  for (int v = 0; v < kNumVars; ++v) {
    IntegerVariableProto* var = initial_model.add_variables();
    var->add_domain(0);
    var->add_domain(1);
    initial_model.mutable_objective()->add_vars(v);
    initial_model.mutable_objective()->add_coeffs(1 + (v % 3));
  }
  constexpr int kNumClauses = 120;
  for (int i = 0; i < kNumClauses; ++i) {
    BoolArgumentProto* clause =
        initial_model.add_constraints()->mutable_bool_or();
    const int a = i % kNumVars;
    const int b = (i * 7 + 3) % kNumVars;
    const int c = (i * 13 + 11) % kNumVars;
    clause->add_literals(i % 2 == 0 ? a : NegatedRef(a));
    clause->add_literals(i % 3 == 0 ? NegatedRef(b) : b);
    clause->add_literals(c);
  }
  ASSERT_EQ(ValidateCpModel(initial_model), "");

  google::protobuf::Arena arena;
  CpModelProto* working_model =
      google::protobuf::Arena::Create<CpModelProto>(&arena);
  CpModelProto* mapping_model =
      google::protobuf::Arena::Create<CpModelProto>(&arena);
  *working_model = initial_model;
  const int initial_capacity = working_model->constraints().Capacity();
  ASSERT_GE(initial_capacity, kNumClauses);

  Model model;
  SatParameters* params = model.GetOrCreate<SatParameters>();
  params->set_cp_model_use_sat_presolve(true);
  params->set_cp_model_probing_level(1);
  params->set_max_presolve_iterations(3);

  PresolveContext context(&model, working_model, mapping_model);
  std::vector<int> postsolve_mapping;
  const CpSolverStatus status = PresolveCpModel(&context, &postsolve_mapping);
  EXPECT_NE(status, CpSolverStatus::INFEASIBLE);
  EXPECT_EQ(
      ValidateCpModel(*working_model, CpModelValidationMode::kPresolvedModel),
      "");
  EXPECT_LE(working_model->constraints().Capacity(), initial_capacity);

  SatParameters no_presolve_params;
  no_presolve_params.set_cp_model_presolve(false);
  const CpSolverResponse ref_response =
      SolveWithParameters(initial_model, no_presolve_params);
  const CpSolverResponse presolved_response =
      SolveWithParameters(initial_model, *params);
  ASSERT_EQ(ref_response.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(presolved_response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(presolved_response.objective_value(),
            ref_response.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(initial_model, presolved_response.solution()));
}

TEST(PresolveCpModelTest, DeduplicatesReverseCircuitAndRoutes) {
  // 1. Two kCircuit constraints where the second is the transpose with
  // permuted node labels -> deduplicated down to 1 circuit.
  {
    const CpModelProto initial_model = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        circuit {
          tails: [ 0, 0, 1, 1, 2, 2 ]
          heads: [ 1, 2, 0, 2, 0, 1 ]
          literals: [ 0, 1, 2, 3, 4, 5 ]
        }
      }
      constraints {
        circuit {
          tails: [ 2, 0, 1, 0, 1, 2 ]
          heads: [ 1, 1, 2, 2, 0, 0 ]
          literals: [ 0, 1, 2, 3, 4, 5 ]
        }
      }
    )pb");
    const CpModelProto presolved =
        PresolveForTest(initial_model, SatParameters{});
    int num_circuits = 0;
    for (const ConstraintProto& ct : presolved.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kCircuit) ++num_circuits;
    }
    EXPECT_EQ(num_circuits, 1);
  }

  // 2. Dimension-free reverse kRoutes are deduplicated, whereas kRoutes with
  // dimensions are preserved because dimensions are direction-dependent.
  {
    const CpModelProto no_dim = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      constraints {
        routes {
          tails: [ 0, 0, 1, 2, 1, 2 ]
          heads: [ 1, 2, 0, 0, 2, 1 ]
          literals: [ 0, 1, 2, 3, 4, 5 ]
        }
      }
      constraints {
        routes {
          tails: [ 1, 2, 0, 0, 2, 1 ]
          heads: [ 0, 0, 1, 2, 1, 2 ]
          literals: [ 0, 1, 2, 3, 4, 5 ]
        }
      }
    )pb");
    const CpModelProto no_dim_presolved =
        PresolveForTest(no_dim, SatParameters{});
    int num_routes = 0;
    for (const ConstraintProto& ct : no_dim_presolved.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kRoutes) ++num_routes;
    }
    EXPECT_EQ(num_routes, 1);

    const CpModelProto with_dim = ParseTestProto(R"pb(
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 1 ] }
      variables { domain: [ 0, 10 ] }
      variables { domain: [ 0, 10 ] }
      variables { domain: [ 0, 10 ] }
      constraints {
        routes {
          tails: [ 0, 0, 1, 2, 1, 2 ]
          heads: [ 1, 2, 0, 0, 2, 1 ]
          literals: [ 0, 1, 2, 3, 4, 5 ]
          dimensions {
            exprs {
              vars: [ 6 ]
              coeffs: [ 1 ]
            }
            exprs {
              vars: [ 7 ]
              coeffs: [ 1 ]
            }
            exprs {
              vars: [ 8 ]
              coeffs: [ 1 ]
            }
          }
        }
      }
      constraints {
        routes {
          tails: [ 1, 2, 0, 0, 2, 1 ]
          heads: [ 0, 0, 1, 2, 1, 2 ]
          literals: [ 0, 1, 2, 3, 4, 5 ]
          dimensions {
            exprs {
              vars: [ 6 ]
              coeffs: [ 1 ]
            }
            exprs {
              vars: [ 7 ]
              coeffs: [ 1 ]
            }
            exprs {
              vars: [ 8 ]
              coeffs: [ 1 ]
            }
          }
        }
      }
    )pb");
    const CpModelProto with_dim_presolved =
        PresolveForTest(with_dim, SatParameters{});
    int num_dim_routes = 0;
    for (const ConstraintProto& ct : with_dim_presolved.constraints()) {
      if (ct.constraint_case() == ConstraintProto::kRoutes) ++num_dim_routes;
    }
    EXPECT_EQ(num_dim_routes, 2);
  }
}

TEST(PresolveCpModelTest, RemovesRedundantDepotBoolOrWhenMandatory) {
  // 4-node routes constraint (depot 0, customers 1..3 mandatory: no customer
  // self-loops) plus both an outgoing depot bool_or and an incoming depot
  // linear constraint `sum(depot_in) in [1, 3]`, which presolve converts to
  // bool_or and must subsequently eliminate.
  CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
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
        tails: [ 0, 0, 0, 1, 2, 3, 1, 2, 3 ]
        heads: [ 1, 2, 3, 2, 3, 1, 0, 0, 0 ]
        literals: [ 0, 1, 2, 3, 4, 5, 6, 7, 8 ]
      }
    }
    constraints { bool_or { literals: [ 0, 1, 2 ] } }
    constraints {
      linear {
        vars: [ 6, 7, 8 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 3 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8 ]
      coeffs: [ 10, 12, 15, 3, 4, 5, 8, 9, 11 ]
    }
  )pb");
  SatParameters params;
  params.set_cp_model_probing_level(0);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  int num_routes = 0;
  int num_bool_or = 0;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kRoutes) ++num_routes;
    if (ct.constraint_case() == ConstraintProto::kBoolOr) ++num_bool_or;
  }
  EXPECT_EQ(num_routes, 1);
  EXPECT_EQ(num_bool_or, 0);

  // Negative control: when EVERY non-depot node has an active self-loop, an
  // empty route visiting 0 customers is valid for `routes` (and optimal under
  // positive arc costs), so a depot bool_or forcing at least one visit is
  // binding and must be preserved.
  const CpModelProto optional_only = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }  # 0: 0->1
    variables { domain: [ 0, 1 ] }  # 1: 0->2
    variables { domain: [ 0, 1 ] }  # 2: 1->0
    variables { domain: [ 0, 1 ] }  # 3: 2->0
    variables { domain: [ 0, 1 ] }  # 4: 1->2
    variables { domain: [ 0, 1 ] }  # 5: 2->1
    variables { domain: [ 0, 1 ] }  # 6: 1->1
    variables { domain: [ 0, 1 ] }  # 7: 2->2
    constraints {
      routes {
        tails: [ 0, 0, 1, 2, 1, 2, 1, 2 ]
        heads: [ 1, 2, 0, 0, 2, 1, 1, 2 ]
        literals: [ 0, 1, 2, 3, 4, 5, 6, 7 ]
      }
    }
    constraints { bool_or { literals: [ 0, 1 ] } }
    objective {
      vars: [ 0, 1, 2, 3, 4, 5 ]
      coeffs: [ 5, 7, 3, 4, 2, 6 ]
    }
  )pb");
  SatParameters opt_params = params;
  opt_params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto opt_presolved = PresolveForTest(optional_only, opt_params);
  int opt_disj_clauses = 0;
  for (const ConstraintProto& ct : opt_presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kBoolOr ||
        ct.constraint_case() == ConstraintProto::kBoolAnd) {
      ++opt_disj_clauses;
    }
  }
  EXPECT_EQ(opt_disj_clauses, 1);
  const CpSolverResponse opt_resp = Solve(optional_only);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(opt_resp.objective_value(), 8.0);  // 0->1->0 (5+3=8) instead of 0.
}
}  // namespace
}  // namespace sat
}  // namespace operations_research
