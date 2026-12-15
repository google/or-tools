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

#include "ortools/sat/rins.h"

#include <utility>
#include <vector>

#include "absl/strings/match.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/linear_constraint.h"
#include "ortools/sat/model.h"
#include "ortools/sat/synchronization.h"
#include "ortools/util/random_engine.h"

namespace operations_research {
namespace sat {

namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;

TEST(GetRinsRensNeighborhoodTest, GetRENSNeighborhood) {
  CpModelProto proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # x
    variables { domain: [ 0, 10 ] }  # y
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
    }
  )pb");

  Model model;
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &model);

  SharedLPSolutionRepository lp_solutions(/*num_solutions_to_keep=*/1);
  SharedIncompleteSolutionManager incomplete_solutions;

  // No solutions are recorded.
  random_engine_t random;
  const ReducedDomainNeighborhood empty_rins_neighborhood =
      GetRinsRensNeighborhood(
          /*response_manager=*/nullptr, &lp_solutions, &incomplete_solutions,
          /*difficulty=*/1.0, random);

  EXPECT_EQ(empty_rins_neighborhood.reduced_domain_vars.size(), 0);
  EXPECT_EQ(empty_rins_neighborhood.fixed_vars.size(), 0);

  // Add an LP solution.
  lp_solutions.NewLPSolution({3.5, 5.0});
  lp_solutions.Synchronize();

  const ReducedDomainNeighborhood rins_neighborhood = GetRinsRensNeighborhood(
      /*response_manager=*/nullptr, &lp_solutions, &incomplete_solutions,
      /*difficulty=*/0.5, random);

  EXPECT_EQ(rins_neighborhood.reduced_domain_vars.size(), 1);
  EXPECT_EQ(rins_neighborhood.reduced_domain_vars[0].first, 0);
  EXPECT_EQ(rins_neighborhood.reduced_domain_vars[0].second.first, 3);
  EXPECT_EQ(rins_neighborhood.reduced_domain_vars[0].second.second, 4);

  EXPECT_EQ(rins_neighborhood.fixed_vars.size(), 1);
  EXPECT_EQ(rins_neighborhood.fixed_vars[0].first, 1);
  EXPECT_EQ(rins_neighborhood.fixed_vars[0].second, 5);
}

TEST(GetRinsRensNeighborhoodTest, GetRENSNeighborhoodIncomplete) {
  CpModelProto proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # x
    variables { domain: [ 0, 10 ] }  # y
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
    }
  )pb");

  Model model;
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &model);

  SharedLPSolutionRepository lp_solutions(/*num_solutions_to_keep=*/1);
  SharedIncompleteSolutionManager incomplete_solutions;

  // No solutions are recorded.
  random_engine_t random;
  const ReducedDomainNeighborhood empty_rins_neighborhood =
      GetRinsRensNeighborhood(
          /*response_manager=*/nullptr, &lp_solutions, &incomplete_solutions,
          /*difficulty=*/1.0, random);

  EXPECT_EQ(empty_rins_neighborhood.reduced_domain_vars.size(), 0);
  EXPECT_EQ(empty_rins_neighborhood.fixed_vars.size(), 0);

  // Add an incomplete solution.
  incomplete_solutions.AddSolution({4.0, 5.0});

  const ReducedDomainNeighborhood rins_neighborhood = GetRinsRensNeighborhood(
      /*response_manager=*/nullptr, &lp_solutions, &incomplete_solutions,
      /*difficulty=*/0.0, random);

  EXPECT_EQ(rins_neighborhood.fixed_vars.size(), 2);
  const int pos_0 = rins_neighborhood.fixed_vars[0].first == 0 ? 0 : 1;
  const int pos_1 = 1 - pos_0;
  EXPECT_EQ(rins_neighborhood.fixed_vars[pos_0].first, 0);
  EXPECT_EQ(rins_neighborhood.fixed_vars[pos_0].second, 4);

  EXPECT_EQ(rins_neighborhood.fixed_vars[pos_1].first, 1);
  EXPECT_EQ(rins_neighborhood.fixed_vars[pos_1].second, 5);
}

TEST(GetRinsRensNeighborhoodTest, GetRinsRensNeighborhoodLP) {
  const CpModelProto proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 10 ] }  # x
    variables { domain: [ 0, 10 ] }  # y
    objective {
      vars: [ 0, 1 ]
      coeffs: [ 1, 1 ]
    }
  )pb");

  Model model;
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &model);

  auto* shared_response_manager = model.GetOrCreate<SharedResponseManager>();
  shared_response_manager->InitializeObjective(proto);
  SharedLPSolutionRepository lp_solutions(/*num_solutions_to_keep=*/1);
  SharedIncompleteSolutionManager incomplete_solutions;

  // No solutions are recorded.
  random_engine_t random;
  const ReducedDomainNeighborhood empty_rins_neighborhood =
      GetRinsRensNeighborhood(shared_response_manager, &lp_solutions,
                              &incomplete_solutions,
                              /*difficulty=*/0.5, random);

  EXPECT_EQ(empty_rins_neighborhood.reduced_domain_vars.size(), 0);
  EXPECT_EQ(empty_rins_neighborhood.fixed_vars.size(), 0);

  // Add an LP solution.
  lp_solutions.NewLPSolution({3.5, 5});
  lp_solutions.Synchronize();

  // Add a solution.
  CpSolverResponse solution;
  solution.add_solution(4);
  solution.add_solution(5);
  shared_response_manager->NewSolution(solution.solution(),
                                       solution.solution_info(), &model);
  shared_response_manager->Synchronize();

  ReducedDomainNeighborhood rins_neighborhood;
  for (int i = 0; i < 100; ++i) {
    rins_neighborhood = GetRinsRensNeighborhood(
        shared_response_manager, &lp_solutions, &incomplete_solutions,
        /*difficulty=*/0.5, random);
    if (absl::StartsWith(rins_neighborhood.source_info, "rins")) break;
  }

  EXPECT_TRUE(rins_neighborhood.reduced_domain_vars.empty());
  EXPECT_EQ(rins_neighborhood.fixed_vars.size(), 1);
  EXPECT_EQ(rins_neighborhood.fixed_vars[0].first, 1);
  EXPECT_EQ(rins_neighborhood.fixed_vars[0].second, 5);
}

TEST(GetRinsRensNeighborhoodTest, GetRENSNeighborhoodSkipsContinuousVariables) {
  const CpModelProto proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }      # y0
    variables { domain: [ 0, 1 ] }      # y1
    variables { domain: [ 0, 10000 ] }  # x_cont
  )pb");

  Model model;
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &model);
  const auto* mapping = model.Get<CpModelMapping>();
  model.GetOrCreate<ContinuousVariables>()->MarkContinuous(mapping->Integer(2));

  auto* lp_solutions = new SharedLPSolutionRepository(1);
  model.Register<SharedLPSolutionRepository>(lp_solutions);
  model.TakeOwnership(lp_solutions);
  auto* lp_values = model.GetOrCreate<ModelLpValues>();
  lp_values->resize(mapping->NumProtoVariables() * 2 + 2, 0.0);
  (*lp_values)[mapping->Integer(0)] = 1.0;
  (*lp_values)[mapping->Integer(1)] = 0.4;
  (*lp_values)[mapping->Integer(2)] = 0.0;
  RecordLPRelaxationValues(&model);
  lp_solutions->Synchronize();

  ASSERT_TRUE(lp_solutions->HasContinuousVariables());
  SharedIncompleteSolutionManager incomplete_solutions;
  random_engine_t random;
  const ReducedDomainNeighborhood rens_neighborhood = GetRinsRensNeighborhood(
      /*response_manager=*/nullptr, lp_solutions, &incomplete_solutions,
      /*difficulty=*/0.5, random);

  // Continuous variable 2 must be left completely free (neither fixed nor
  // domain-clamped), even though its LP value 0.0 is integral.
  EXPECT_TRUE(rens_neighborhood.emphasis_lp);
  for (const auto& [var, val] : rens_neighborhood.fixed_vars) {
    EXPECT_NE(var, 2);
  }
  for (const auto& [var, dom] : rens_neighborhood.reduced_domain_vars) {
    EXPECT_NE(var, 2);
  }
  ASSERT_EQ(rens_neighborhood.fixed_vars.size(), 1);
  EXPECT_EQ(rens_neighborhood.fixed_vars[0].first, 0);
  EXPECT_EQ(rens_neighborhood.fixed_vars[0].second, 1);
  ASSERT_EQ(rens_neighborhood.reduced_domain_vars.size(), 1);
  EXPECT_EQ(rens_neighborhood.reduced_domain_vars[0].first, 1);

  // Once a feasible solution exists, both RINS and RENS should still skip
  // continuous variables and keep emphasis_lp enabled so continuous variables
  // are optimized by the subproblem LP.
  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(proto);
  response_manager->NewSolution({1, 0, 0}, "init", &model);
  response_manager->Synchronize();
  bool saw_rens = false;
  bool saw_rins = false;
  for (int i = 0; i < 100 && (!saw_rens || !saw_rins); ++i) {
    const ReducedDomainNeighborhood post_sol = GetRinsRensNeighborhood(
        response_manager, lp_solutions, &incomplete_solutions,
        /*difficulty=*/0.5, random);
    if (absl::StartsWith(post_sol.source_info, "rens")) {
      saw_rens = true;
    } else if (absl::StartsWith(post_sol.source_info, "rins")) {
      saw_rins = true;
    }
    EXPECT_TRUE(post_sol.emphasis_lp);
    for (const auto& [var, val] : post_sol.fixed_vars) {
      EXPECT_NE(var, 2);
    }
    for (const auto& [var, dom] : post_sol.reduced_domain_vars) {
      EXPECT_NE(var, 2);
    }
  }
  EXPECT_TRUE(saw_rens);
  EXPECT_TRUE(saw_rins);
}

TEST(DetectContinuousVariablesTest, ClassifiesLinearOnlyLargeDomainVars) {
  const CpModelProto proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }                # y_bin
    variables { domain: [ 0, 10000 ] }            # x_cont
    variables { domain: [ 0, 50 ] }               # z_small
    variables { domain: [ 0, 0, 10000, 10000 ] }  # w_sparse
    variables { domain: [ 0, 10000 ] }            # u_nonlin
    variables { domain: [ 0, 10000 ] }            # v_nonlin2
    constraints {
      linear {
        vars: [ 0, 1, 2, 3 ]
        coeffs: [ 10000, -1, 1, 1 ]
        domain: [ 0, 100000 ]
      }
    }
    constraints {
      enforcement_literal: [ 0 ]
      linear {
        vars: [ 1 ]
        coeffs: [ 1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      all_diff {
        exprs { vars: 4 coeffs: 1 }
        exprs { vars: 5 coeffs: 1 }
      }
    }
    constraints {
      linear {
        vars: [ 4, 5 ]
        coeffs: [ 1, 1 ]
        domain: [ 0, 20000 ]
      }
    }
  )pb");

  Model model;
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &model);
  DetectContinuousVariables(proto, &model);

  const auto* mapping = model.Get<CpModelMapping>();
  const auto* continuous = model.Get<ContinuousVariables>();
  ASSERT_NE(continuous, nullptr);
  EXPECT_EQ(continuous->num_continuous, 1);
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(0)));
  EXPECT_TRUE(continuous->IsContinuous(mapping->Integer(1)));
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(2)));
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(3)));
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(4)));
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(5)));
}

TEST(DetectContinuousVariablesTest,
     RejectsLargeDomainIntegerInTightCoveringConstraint) {
  const CpModelProto proto = ParseTestProto(R"pb(
    variables { domain: [ 0, 1000000 ] }  # x_cover
    variables { domain: [ 0, 1000000 ] }  # y_cover
    variables { domain: [ 0, 500 ] }      # z_moderate
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ -12, -12 ]
        domain: [ -1000000000, -210 ]
      }
    }
    constraints {
      linear {
        vars: [ 2 ]
        coeffs: [ 1 ]
        domain: [ 0, 500 ]
      }
    }
  )pb");

  Model model;
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &model);
  DetectContinuousVariables(proto, &model);

  const auto* mapping = model.Get<CpModelMapping>();
  const auto* continuous = model.Get<ContinuousVariables>();
  ASSERT_NE(continuous, nullptr);
  EXPECT_EQ(continuous->num_continuous, 0);
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(0)));
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(1)));
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(2)));
}

TEST(DetectContinuousVariablesTest, PreservesContinuousVarInFixedSizeInterval) {
  const CpModelProto proto = ParseTestProto(R"pb(
    variables {
      name: 'x_fixed_size_interval'
      domain: [ 0, 1000000 ]
    }
    variables {
      name: 'x_var_size_interval'
      domain: [ 0, 1000000 ]
    }
    variables {
      name: 'size_var'
      domain: [ 1, 1000000 ]
    }
    variables {
      name: 'end_var'
      domain: [ 1, 2000000 ]
    }
    constraints {
      linear {
        vars: [ 0, 1 ]
        coeffs: [ 1, -1 ]
        domain: [ -1000000, 1000000 ]
      }
    }
    constraints {
      interval {
        start { vars: 0 coeffs: 1 }
        size { offset: 5000 }
        end { vars: 0 coeffs: 1 offset: 5000 }
      }
    }
    constraints {
      interval {
        start { vars: 1 coeffs: 1 }
        size { vars: 2 coeffs: 1 }
        end { vars: 3 coeffs: 1 }
      }
    }
    constraints { no_overlap { intervals: [ 1, 2 ] } }
  )pb");

  Model model;
  LoadVariables(proto, /*view_all_booleans_as_integers=*/true, &model);
  DetectContinuousVariables(proto, &model);

  const auto* mapping = model.Get<CpModelMapping>();
  const auto* continuous = model.Get<ContinuousVariables>();
  ASSERT_NE(continuous, nullptr);
  EXPECT_EQ(continuous->num_continuous, 1);
  EXPECT_TRUE(continuous->IsContinuous(mapping->Integer(0)));
  EXPECT_FALSE(continuous->IsContinuous(mapping->Integer(1)));
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
