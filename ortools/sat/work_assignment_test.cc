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

#include "ortools/sat/work_assignment.h"

#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "gtest/gtest.h"
#include "ortools/base/gmock.h"
#include "ortools/base/parse_text_proto.h"
#include "ortools/sat/cp_model.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_loader.h"
#include "ortools/sat/cp_model_mapping.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_test_utils.h"
#include "ortools/sat/integer.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/lrat_proof_handler.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_clause.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/synchronization.h"

namespace operations_research {
namespace sat {
namespace {
using testing::Pair;
using testing::UnorderedElementsAre;

TEST(SharedTreeEncoderTest, ImportAndSplit) {
  SharedTreeEncoder encoder(nullptr);

  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));

  EXPECT_EQ(encoder.Size(), 3);
  EXPECT_EQ(encoder.GetNode(NodeId(2))->shared().decision, ProtoLiteral(0, 1));
  EXPECT_EQ(encoder.GetNode(NodeId(3))->shared().decision,
            ProtoLiteral(0, 1).Negated());
}

TEST(SharedTreeEncoderTest, ImportNodePropagatesObjectiveLbUp) {
  SharedTreeEncoder encoder(nullptr);
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));

  encoder.ImportNode({.id = NodeId(2), .objective_lb = 2});
  encoder.ImportNode({.id = NodeId(3), .objective_lb = 2});

  EXPECT_EQ(encoder.GetNode(NodeId(1))->shared().objective_lb, 2);
}

TEST(SharedTreeEncoderTest, AddImplication) {
  CpModelBuilder model_builder;
  auto branch_var = model_builder.NewBoolVar();
  auto implied_var = model_builder.NewBoolVar();
  Model model;
  LoadVariables(model_builder.Build(), false, &model);
  SharedTreeEncoder encoder(nullptr, model.GetOrCreate<CpModelMapping>(),
                            model.GetOrCreate<IntegerEncoder>());
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.ImportNode({.id = NodeId(2),
                      .parent_id = NodeId(1),
                      .decision = ProtoLiteral(branch_var.index(), 1)});
  const Literal lit =
      model.GetOrCreate<CpModelMapping>()->Literal(implied_var.index());

  EXPECT_TRUE(
      encoder.GetNode(NodeId(2))->AddImplication(encoder.Encode(lit).value()));
  EXPECT_THAT(encoder.GetNode(NodeId(2))->shared().var_lower_bounds,
              testing::ElementsAre(
                  testing::Pair(implied_var.index(), IntegerValue(1))));
}

TEST(SharedTreeEncoderTest, ImpliedNodeClosesSibling) {
  SharedTreeEncoder encoder(nullptr);
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  ASSERT_FALSE(encoder.GetNode(NodeId(3))->shared().is_closed());

  encoder.ImportNode({.id = NodeId(2), .objective_lb = 10, .is_implied = true});

  EXPECT_TRUE(encoder.GetNode(NodeId(3))->shared().is_closed());
  EXPECT_EQ(encoder.GetNode(NodeId(1))->shared().objective_lb, 10);
}

TEST(SharedTreeEncoderTest, ImportClosedRootNodeWithoutProofHandler) {
  SharedTreeEncoder encoder(nullptr);
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.ImportNode({.id = NodeId(1), .objective_lb = kMaxIntegerValue + 1});
  EXPECT_TRUE(encoder.GetNode(NodeId(1))->shared().is_closed());
}

TEST(SharedTreeEncoderTest, NegatedDecisions) {
  SharedTreeEncoder encoder(nullptr);
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));

  EXPECT_THAT(encoder.GetNode(NodeId(4))->NegatedDecisions(),
              testing::ElementsAre(Literal(BooleanVariable(1), false),
                                   Literal(BooleanVariable(0), false)));
  EXPECT_THAT(encoder.GetNode(NodeId(5))->NegatedDecisions(),
              testing::ElementsAre(Literal(BooleanVariable(1), true),
                                   Literal(BooleanVariable(0), false)));
  EXPECT_THAT(encoder.GetNode(NodeId(2))->NegatedDecisions(),
              testing::ElementsAre(Literal(BooleanVariable(0), false)));
}

TEST(SharedTreeEncoderTest, CloseNodeClosesDescendants) {
  SharedTreeEncoder encoder(nullptr);
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));

  encoder.CloseNode(NodeId(2), {});

  EXPECT_TRUE(encoder.GetNode(NodeId(2))->shared().is_closed());
  EXPECT_TRUE(encoder.GetNode(NodeId(4))->shared().is_closed());
  EXPECT_TRUE(encoder.GetNode(NodeId(5))->shared().is_closed());
}

TEST(SharedTreeEncoderTest, CloseNodeAndSiblingClosesParent) {
  SharedTreeEncoder encoder(nullptr);
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  ASSERT_FALSE(encoder.GetNode(NodeId(1))->shared().is_closed());

  encoder.CloseNode(NodeId(2), {});
  encoder.CloseNode(NodeId(3), {});

  EXPECT_TRUE(encoder.GetNode(NodeId(1))->shared().is_closed());
}

TEST(SharedTreeEncoderTest, SyncNodesOnPathClosesDescendants) {
  SharedTreeEncoder encoder1(nullptr);
  SharedTreeEncoder encoder2(nullptr);
  encoder1.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder2.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder1.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder2.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder1.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));
  encoder2.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));
  encoder1.CloseNode(NodeId(2), {});

  encoder1.SyncNodesOnPath(NodeId(2), encoder2);

  EXPECT_TRUE(encoder2.GetNode(NodeId(2))->shared().is_closed());
  EXPECT_TRUE(encoder2.GetNode(NodeId(4))->shared().is_closed());
  EXPECT_TRUE(encoder2.GetNode(NodeId(5))->shared().is_closed());
}

TEST(SharedTreeEncoderTest, SyncNodesOnPathClosesParent) {
  SharedTreeEncoder encoder1(nullptr);
  SharedTreeEncoder encoder2(nullptr);
  encoder1.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder2.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder1.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder2.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder1.CloseNode(NodeId(2), {});
  encoder2.CloseNode(NodeId(3), {});

  encoder1.SyncNodesOnPath(NodeId(2), encoder2);

  EXPECT_TRUE(encoder2.GetNode(NodeId(1))->shared().is_closed());
}

TEST(SharedTreeEncoderTest, SyncNodesOnPathImpliedNode) {
  SharedTreeEncoder encoder1(nullptr);
  SharedTreeEncoder encoder2(nullptr);
  encoder1.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder2.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder1.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder2.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder1.CloseNode(NodeId(3), {});

  encoder1.SyncNodesOnPath(NodeId(2), encoder2);

  EXPECT_TRUE(encoder2.GetNode(NodeId(2))->shared().is_implied);
  EXPECT_TRUE(encoder2.GetNode(NodeId(3))->shared().is_closed());
}

TEST(SharedTreeEncoderTest, SyncNodesOnPathImpliedNodesLratProof) {
  SatParameters params;
  params.set_output_lrat_proof(true);
  params.set_check_lrat_proof(true);
  params.set_debug_crash_if_lrat_check_fails(true);
  Model model;
  model.Add(NewSatParameters(params));
  auto lrat = LratProofHandler::MaybeCreate(
      params, model.GetOrCreate<SharedLratProofStatus>(),
      model.GetOrCreate<SharedStatistics>());
  SharedTreeEncoder shared(lrat.get());
  SharedTreeEncoder worker(lrat.get());
  shared.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  shared.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  shared.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));

  shared.SyncNodesOnPath(NodeId(4), worker);
  const ClauseUniquePtr node2_implied_clause =
      NewClausePtr({Literal(BooleanVariable(0), true)});
  lrat->AddProblemClause(node2_implied_clause.get());
  const ClauseUniquePtr node4_implied_clause = NewClausePtr(
      {Literal(BooleanVariable(1), true), Literal(BooleanVariable(0), false)});
  lrat->AddProblemClause(node4_implied_clause.get());
  shared.CloseNode(NodeId(3), {node2_implied_clause.get()});
  worker.CloseNode(NodeId(5), {node4_implied_clause.get()});
  shared.SyncNodesOnPath(NodeId(4), worker);

  EXPECT_THAT(
      shared.GetNode(NodeId(1))->reason_clauses(),
      UnorderedElementsAre(
          Pair(Literal(BooleanVariable(0), true), testing::_),
          testing::Pair(Literal(BooleanVariable(1), true), testing::_)));
  EXPECT_THAT(worker.GetNode(NodeId(1))->reason_clauses(),
              UnorderedElementsAre(
                  Pair(Literal(BooleanVariable(0), true), testing::_),
                  Pair(Literal(BooleanVariable(1), true), testing::_)));
}

TEST(SharedTreeEncoderTest, CloseSubtreeLratProof) {
  SatParameters params;
  params.set_output_lrat_proof(true);
  params.set_check_lrat_proof(true);
  params.set_debug_crash_if_lrat_check_fails(true);
  Model model;
  model.Add(NewSatParameters(params));
  auto lrat = LratProofHandler::MaybeCreate(
      params, model.GetOrCreate<SharedLratProofStatus>(),
      model.GetOrCreate<SharedStatistics>());
  SharedTreeEncoder encoder(lrat.get());
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));

  // Close leaf Node 4
  const ClauseUniquePtr clause4 = NewClausePtr(
      {Literal(BooleanVariable(1), false), Literal(BooleanVariable(0), false)});
  lrat->AddProblemClause(clause4.get());
  encoder.CloseNode(NodeId(4), {clause4.get()});
  // And node 5.
  const ClauseUniquePtr clause5 = NewClausePtr(
      {Literal(BooleanVariable(1), true), Literal(BooleanVariable(0), false)});
  lrat->AddProblemClause(clause5.get());
  encoder.CloseNode(NodeId(5), {clause5.get()});
  // Close Node 3 to fully exhaust root
  const ClauseUniquePtr clause3 =
      NewClausePtr({Literal(BooleanVariable(0), true)});
  lrat->AddProblemClause(clause3.get());
  encoder.CloseNode(NodeId(3), {clause3.get()});

  EXPECT_TRUE(encoder.GetNode(NodeId(1))->shared().is_closed());
  EXPECT_EQ(lrat->Check(), SharedLratProofStatus::VALID);
}

TEST(SharedTreeEncoderTest, CloseNodeDeletesReasonClauses) {
  SatParameters params;
  params.set_output_lrat_proof(true);
  params.set_check_lrat_proof(true);
  Model model;
  model.Add(NewSatParameters(params));
  auto lrat = LratProofHandler::MaybeCreate(
      params, model.GetOrCreate<SharedLratProofStatus>(),
      model.GetOrCreate<SharedStatistics>());
  SharedTreeEncoder encoder(lrat.get());
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  const ClauseUniquePtr clause =
      NewClausePtr({Literal(BooleanVariable(0), false)});
  lrat->AddProblemClause(clause.get());
  std::vector<ClausePtr> proof = {clause.get()};
  Literal implied_literal = Literal(BooleanVariable(1), true);
  encoder.GetNode(NodeId(2))->AddImplication(
      encoder.Encode(implied_literal).value());
  encoder.GetNode(NodeId(2))->ExportInferredReasonClause(implied_literal,
                                                         proof);
  ASSERT_EQ(encoder.GetNode(NodeId(2))->reason_clauses().size(), 1);

  encoder.CloseNode(NodeId(2), {});

  EXPECT_TRUE(encoder.GetNode(NodeId(2))->reason_clauses().empty());
}

TEST(SharedTreeEncoderTest, VariableBoundsResolution) {
  SharedTreeEncoder manager(nullptr);
  SharedTreeEncoder worker1(nullptr);
  SharedTreeEncoder worker2(nullptr);
  manager.ImportNode({.id = NodeId(1)});
  manager.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  manager.SyncNodesOnPath(NodeId(2), worker1);
  manager.SyncNodesOnPath(NodeId(3), worker2);

  worker1.GetNode(NodeId(2))->AddImplication(ProtoLiteral(1, 5));
  manager.SyncNodesOnPath(NodeId(2), worker1);
  worker2.GetNode(NodeId(3))->AddImplication(ProtoLiteral(1, 3));
  manager.SyncNodesOnPath(NodeId(3), worker2);

  EXPECT_THAT(manager.GetNode(NodeId(1))->shared().var_lower_bounds,
              UnorderedElementsAre(testing::Pair(1, IntegerValue(3))));
}

TEST(SharedTreeEncoderTest, VariableBoundsInAllLeavesResolveToRoot) {
  SharedTreeEncoder manager(nullptr);
  manager.ImportNode({.id = NodeId(1)});
  manager.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  manager.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));
  manager.SplitNode(NodeId(3), ProtoLiteral(2, 1), NodeId(6));
  const int var = 3;
  const absl::flat_hash_map<NodeId, IntegerValue> leaf_lower_bounds = {
      {NodeId(4), IntegerValue(5)},
      {NodeId(5), IntegerValue(7)},
      {NodeId(6), IntegerValue(4)},
      {NodeId(7), IntegerValue(6)},
  };

  for (const auto& [node, lower_bound] : leaf_lower_bounds) {
    SharedTreeEncoder worker(nullptr);
    manager.SyncNodesOnPath(node, worker);
    worker.GetNode(node)->AddImplication(ProtoLiteral(var, lower_bound));
    manager.SyncNodesOnPath(node, worker);
  }

  EXPECT_THAT(manager.GetNode(NodeId(1))->shared().var_lower_bounds,
              UnorderedElementsAre(testing::Pair(var, IntegerValue(4))));
  EXPECT_THAT(manager.GetNode(NodeId(2))->shared().var_lower_bounds,
              UnorderedElementsAre(testing::Pair(var, IntegerValue(5))));
  EXPECT_THAT(manager.GetNode(NodeId(3))->shared().var_lower_bounds,
              UnorderedElementsAre(testing::Pair(var, IntegerValue(4))));
}

TEST(SharedTreeEncoderTest, VariableBoundsResolutionLratProof) {
  SatParameters params;
  params.set_output_lrat_proof(true);
  params.set_check_lrat_proof(true);
  params.set_debug_crash_if_lrat_check_fails(true);
  Model model;
  model.Add(NewSatParameters(params));
  auto lrat = LratProofHandler::MaybeCreate(
      params, model.GetOrCreate<SharedLratProofStatus>(),
      model.GetOrCreate<SharedStatistics>());
  SharedTreeEncoder manager(lrat.get());
  manager.ImportNode({.id = NodeId(1)});
  manager.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  manager.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));
  manager.SplitNode(NodeId(3), ProtoLiteral(2, 1), NodeId(6));
  ProtoLiteral leaf_implication(3, 1);
  std::vector<ClauseUniquePtr> leaf_clauses;

  for (NodeId node : {NodeId(4), NodeId(7), NodeId(6), NodeId(5)}) {
    SharedTreeEncoder worker(lrat.get());
    manager.SyncNodesOnPath(node, worker);
    SharedTreeEncoder::Node* worker_node = worker.GetNode(node);
    std::vector<Literal> lits = worker_node->ExpectedReasonClauseLiterals(
        worker.Decode(leaf_implication));
    leaf_clauses.push_back(NewClausePtr(lits));
    lrat->AddProblemClause(leaf_clauses.back().get());
    worker_node->AddImplication(leaf_implication);
    worker.GetNode(node)->ExportInferredReasonClause(
        worker.Decode(leaf_implication), {leaf_clauses.back().get()});
    manager.SyncNodesOnPath(node, worker);
  }
  EXPECT_THAT(manager.GetNode(NodeId(1))->shared().var_lower_bounds,
              testing::UnorderedElementsAre(testing::Pair(3, IntegerValue(1))));
  EXPECT_THAT(manager.GetNode(NodeId(1))->reason_clauses(),
              testing::UnorderedElementsAre(
                  testing::Pair(manager.Decode(leaf_implication), testing::_)));
  for (ClauseUniquePtr& clause : leaf_clauses) {
    lrat->DeleteClause(clause.get());
  }
}

TEST(SharedTreeEncoderTest, SetObjectiveLowerBound) {
  SharedTreeEncoder encoder(nullptr);
  encoder.ImportNode(
      {.id = NodeId(1), .decision = ProtoLiteral(), .objective_lb = 0});
  encoder.SplitNode(NodeId(1), ProtoLiteral(0, 1), NodeId(2));
  encoder.SplitNode(NodeId(2), ProtoLiteral(1, 1), NodeId(4));
  encoder.SplitNode(NodeId(3), ProtoLiteral(2, 1), NodeId(6));
  encoder.SplitNode(NodeId(5), ProtoLiteral(3, 1), NodeId(8));
  encoder.ImportNode(
      {.id = NodeId(5), .parent_id = NodeId(2), .is_implied = true});

  encoder.GetNode(NodeId(6))->SetObjectiveLowerBound(IntegerValue(20));
  encoder.GetNode(NodeId(7))->SetObjectiveLowerBound(IntegerValue(15));
  encoder.GetNode(NodeId(8))->SetObjectiveLowerBound(IntegerValue(25));
  encoder.GetNode(NodeId(9))->SetObjectiveLowerBound(IntegerValue(12));

  EXPECT_TRUE(encoder.GetNode(NodeId(5))->shared().is_implied);
  EXPECT_TRUE(encoder.GetNode(NodeId(4))->shared().is_closed());
  EXPECT_EQ(encoder.GetNode(NodeId(3))->shared().objective_lb, 15);
  EXPECT_EQ(encoder.GetNode(NodeId(2))->shared().objective_lb, 12);
  EXPECT_EQ(encoder.GetNode(NodeId(1))->shared().objective_lb, 12);
}

class SharedTreeSolveTest : public testing::TestWithParam<absl::string_view> {
 public:
  SatParameters GetParams() {
    SatParameters params;
    params.set_num_workers(4);
    params.set_shared_tree_num_workers(4);
    params.set_shared_tree_worker_min_dtime_before_sync(1e-6);
    params.set_cp_model_presolve(false);
    const SatParameters to_merge =
        google::protobuf::contrib::parse_proto::ParseTextProtoOrDie(GetParam());
    params.MergeFrom(to_merge);
    return params;
  }
};
INSTANTIATE_TEST_SUITE_P(
    SharedTreeParams, SharedTreeSolveTest,
    testing::Values("shared_tree_worker_enable_trail_sharing:false,"
                    "shared_tree_worker_propagate_intermediate_nodes:false",
                    "shared_tree_worker_enable_trail_sharing:true,"
                    "shared_tree_worker_propagate_intermediate_nodes:true",
                    "shared_tree_worker_enable_trail_sharing:true,"
                    "shared_tree_worker_propagate_intermediate_nodes:false",
                    "shared_tree_worker_enable_trail_sharing:false,"
                    "shared_tree_worker_propagate_intermediate_nodes:true"));

TEST_P(SharedTreeSolveTest, SmokeTest) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  model_builder.AddLessOrEqual(int_var, 3).OnlyEnforceIf(bool_var);
  model_builder.Maximize(int_var + 5 * bool_var);
  Model model;
  SatParameters params = GetParams();
  model.Add(NewSatParameters(params));

  CpSolverResponse response = SolveCpModel(model_builder.Build(), &model);

  EXPECT_EQ(model.GetOrCreate<SharedTreeManager>()->NumWorkers(),
            params.shared_tree_num_workers());
  ASSERT_EQ(response.status(), OPTIMAL)
      << "Validation: " << ValidateCpModel(model_builder.Build());
  EXPECT_EQ(response.objective_value(), 5 + 3);
  EXPECT_EQ(SolutionBooleanValue(response, bool_var), true);
  EXPECT_EQ(SolutionIntegerValue(response, int_var), 3);
}

TEST_P(SharedTreeSolveTest, FeasiblePigeonHoleSmokeTest) {
  Model model;
  SatParameters params = GetParams();
  model.Add(NewSatParameters(params));

  CpSolverResponse response = SolveCpModel(PigeonholeProblem(10, 10), &model);

  EXPECT_EQ(model.GetOrCreate<SharedTreeManager>()->NumWorkers(), 4);
  EXPECT_EQ(response.status(), OPTIMAL);
}

TEST_P(SharedTreeSolveTest, InfeasiblePigeonHoleSmokeTest) {
  Model model;
  SatParameters params = GetParams();
  model.Add(NewSatParameters(params));

  CpSolverResponse response = SolveCpModel(PigeonholeProblem(10), &model);

  EXPECT_EQ(model.GetOrCreate<SharedTreeManager>()->NumWorkers(), 4);
  EXPECT_EQ(response.status(), INFEASIBLE);
}

TEST_P(SharedTreeSolveTest, InfeasiblePigeonHolePureSatLratTest) {
  SatParameters params = GetParams();
  const SatParameters to_merge =
      google::protobuf::contrib::parse_proto::ParseTextProtoOrDie(
          "symmetry_level:1,"
          "num_workers:6,"
          "shared_tree_num_workers:6,"
          "find_clauses_that_are_exactly_one:false,"
          "debug_crash_if_lrat_check_fails:true,"
          "check_lrat_proof:true,"
          "output_lrat_proof:true,"
          "check_merged_lrat_proof:true,"
          "inprocessing_use_sat_sweeping:false,"
          "cp_model_pure_sat_presolve:true");
  params.MergeFrom(to_merge);
  Model model;
  model.Add(NewSatParameters(params));

  CpSolverResponse response = SolveCpModel(PigeonholeProblem(5), &model);

  EXPECT_EQ(response.status(), INFEASIBLE);
}

TEST(SharedTreeManagerTest, SharedBranchingTest) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  model_builder.AddLessOrEqual(int_var, 3).OnlyEnforceIf(bool_var);
  model_builder.Maximize(int_var);
  Model model;
  SatParameters params;
  params.set_num_workers(2);
  params.set_shared_tree_num_workers(2);
  params.set_cp_model_presolve(false);
  model.Add(NewSatParameters(params));
  LoadVariables(model_builder.Build(), false, &model);
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);

  SharedTreeManager::SubtreeAssignment assignment1;
  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);
  shared_tree_manager->TrySplitTree({-1, 0}, assignment1, trail1, {});
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_EQ(trail1.GetLevelStartNodes(assignment1.leaf_id).size(), 2);
  EXPECT_EQ(trail2.GetLevelStartNodes(assignment2.leaf_id).size(), 2);
  const auto* leaf1 = trail1.GetNode(assignment1.leaf_id);
  const auto* leaf2 = trail2.GetNode(assignment2.leaf_id);
  EXPECT_EQ(leaf1->shared().decision, leaf2->shared().decision.Negated());
  EXPECT_EQ(leaf1->decoded_decision(), leaf2->decoded_decision().Negated());
}

TEST(SharedTreeManagerTest, ObjectiveLbSplitTest) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  model_builder.AddLessOrEqual(int_var, 3).OnlyEnforceIf(bool_var);
  model_builder.Maximize(int_var);
  Model model;
  SatParameters params;
  params.set_num_workers(4);
  params.set_shared_tree_num_workers(4);
  params.set_cp_model_presolve(false);
  params.set_shared_tree_split_strategy(
      SatParameters::SPLIT_STRATEGY_OBJECTIVE_LB);
  model.Add(NewSatParameters(params));
  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_builder.Build());
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);
  SharedTreeManager::SubtreeAssignment assignment1;
  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);
  shared_tree_manager->TrySplitTree({-1, 0}, assignment1, trail1, {});
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);
  trail1.ImportNode({.id = assignment1.leaf_id, .objective_lb = 2});
  trail2.ImportNode({.id = assignment2.leaf_id, .objective_lb = 1});
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);
  // This call should not be necessary, investigate.
  response_manager->UpdateInnerObjectiveBounds("test", IntegerValue(1),
                                               IntegerValue(100));

  // Reject this split because it is not at the global lower bound.
  const NodeId old_leaf_id = assignment1.leaf_id;
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 3},
                                                 assignment1, trail1, {}));
  EXPECT_EQ(assignment1.leaf_id, old_leaf_id);

  EXPECT_EQ(response_manager->GetInnerObjectiveLowerBound(), 1);
}

TEST(SharedTreeManagerTest, DiscrepancySplitTestOneLeafPerWorker) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  model_builder.AddLessOrEqual(int_var, 3).OnlyEnforceIf(bool_var);
  model_builder.Maximize(int_var);
  Model model;
  SatParameters params;
  params.set_num_workers(5);
  params.set_shared_tree_num_workers(5);
  params.set_shared_tree_open_leaves_per_worker(1);
  params.set_shared_tree_balance_tolerance(0);
  params.set_cp_model_presolve(false);
  params.set_shared_tree_split_strategy(
      SatParameters::SPLIT_STRATEGY_DISCREPANCY);
  model.Add(NewSatParameters(params));
  LoadVariables(model_builder.Build(), false, &model);
  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_builder.Build());
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);

  SharedTreeManager::SubtreeAssignment assignment1;
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(
      shared_tree_manager->TrySplitTree({-1, 0}, assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 3},
                                                assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 4},
                                                assignment1, trail1, {}));
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 5},
                                                 assignment1, trail1, {}));
  EXPECT_EQ(trail1.GetLevelStartNodes(assignment1.leaf_id).size(), 4);

  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 3},
                                                assignment2, trail2, {}));
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 5},
                                                 assignment2, trail2, {}));
  EXPECT_EQ(trail2.GetLevelStartNodes(assignment2.leaf_id).size(), 3);

  EXPECT_EQ(shared_tree_manager->NumNodes(), 9);
}

TEST(SharedTreeManagerTest, DiscrepancySplitTest) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  model_builder.AddLessOrEqual(int_var, 3).OnlyEnforceIf(bool_var);
  model_builder.Maximize(int_var);
  Model model;
  SatParameters params;
  params.set_num_workers(2);
  params.set_shared_tree_num_workers(2);
  params.set_shared_tree_open_leaves_per_worker(2.5);
  params.set_cp_model_presolve(false);
  params.set_shared_tree_split_strategy(
      SatParameters::SPLIT_STRATEGY_DISCREPANCY);
  params.set_shared_tree_balance_tolerance(0);
  model.Add(NewSatParameters(params));
  LoadVariables(model_builder.Build(), false, &model);
  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_builder.Build());
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);

  SharedTreeManager::SubtreeAssignment assignment1;
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(
      shared_tree_manager->TrySplitTree({-1, 0}, assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 3},
                                                assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 5},
                                                assignment1, trail1, {}));
  EXPECT_EQ(trail1.GetLevelStartNodes(assignment1.leaf_id).size(), 4);

  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 3},
                                                assignment2, trail2, {}));
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 5},
                                                 assignment2, trail2, {}));
  EXPECT_EQ(trail2.GetLevelStartNodes(assignment2.leaf_id).size(), 3);

  EXPECT_EQ(shared_tree_manager->NumNodes(), 9);
}

TEST(SharedTreeManagerTest, BalancedSplitTestOneLeafPerWorker) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  model_builder.AddLessOrEqual(int_var, 3).OnlyEnforceIf(bool_var);
  model_builder.Maximize(int_var);
  Model model;
  SatParameters params;
  params.set_num_workers(5);
  params.set_shared_tree_num_workers(5);
  params.set_shared_tree_open_leaves_per_worker(1);
  params.set_cp_model_presolve(false);
  params.set_shared_tree_split_strategy(
      SatParameters::SPLIT_STRATEGY_BALANCED_TREE);
  params.set_shared_tree_balance_tolerance(0);
  model.Add(NewSatParameters(params));
  LoadVariables(model_builder.Build(), false, &model);
  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_builder.Build());
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);
  SharedTreeManager::SubtreeAssignment assignment1;
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 3},
                                                assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 2},
                                                assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 1},
                                                assignment1, trail1, {}));
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 0},
                                                 assignment1, trail1, {}));
  EXPECT_EQ(trail1.GetLevelStartNodes(assignment1.leaf_id).size(), 4);

  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);

  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 5},
                                                assignment2, trail2, {}));
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 4},
                                                 assignment2, trail2, {}));
  EXPECT_EQ(trail2.GetLevelStartNodes(assignment2.leaf_id).size(), 3);

  EXPECT_EQ(shared_tree_manager->NumNodes(), 9);
}

TEST(SharedTreeManagerTest, BalancedSplitTest) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  model_builder.AddLessOrEqual(int_var, 3).OnlyEnforceIf(bool_var);
  model_builder.Maximize(int_var);
  Model model;
  SatParameters params;
  params.set_num_workers(4);
  params.set_shared_tree_num_workers(4);
  params.set_shared_tree_open_leaves_per_worker(2);
  params.set_cp_model_presolve(false);
  params.set_shared_tree_split_strategy(
      SatParameters::SPLIT_STRATEGY_BALANCED_TREE);
  params.set_shared_tree_balance_tolerance(0);
  model.Add(NewSatParameters(params));
  LoadVariables(model_builder.Build(), false, &model);
  auto* response_manager = model.GetOrCreate<SharedResponseManager>();
  response_manager->InitializeObjective(model_builder.Build());
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);

  SharedTreeManager::SubtreeAssignment assignment1;
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 3},
                                                assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 2},
                                                assignment1, trail1, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 1},
                                                assignment1, trail1, {}));
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 0},
                                                 assignment1, trail1, {}));
  EXPECT_EQ(trail1.GetLevelStartNodes(assignment1.leaf_id).size(), 4);

  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 6},
                                                assignment2, trail2, {}));
  EXPECT_TRUE(shared_tree_manager->TrySplitTree({int_var.index(), 5},
                                                assignment2, trail2, {}));
  EXPECT_FALSE(shared_tree_manager->TrySplitTree({int_var.index(), 4},
                                                 assignment2, trail2, {}));
  EXPECT_EQ(trail2.GetLevelStartNodes(assignment2.leaf_id).size(), 4);

  EXPECT_EQ(shared_tree_manager->NumNodes(), 11);
}

TEST(SharedTreeManagerTest, SyncTreePrunesClosedUnassignedLeaves) {
  Model model;
  SatParameters params;
  params.set_num_workers(4);
  params.set_shared_tree_num_workers(4);
  params.set_cp_model_presolve(false);
  model.Add(NewSatParameters(params));
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);

  SharedTreeManager::SubtreeAssignment assignment1;
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_TRUE(
      shared_tree_manager->TrySplitTree({-1, 0}, assignment1, trail1, {}));
  EXPECT_TRUE(
      shared_tree_manager->TrySplitTree({1, 0}, assignment1, trail1, {}));
  EXPECT_EQ(trail1.Size(), 5);

  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);

  trail1.CloseNode(NodeId(2), {});
  shared_tree_manager->SyncTree(assignment1, trail1, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_EQ(assignment1.leaf_id, kNoNodeId);
  EXPECT_FALSE(
      shared_tree_manager->TrySplitTree({1, 0}, assignment1, trail1, {}));
  EXPECT_EQ(trail1.Size(), 1);
  EXPECT_EQ(trail2.Size(), 3);

  EXPECT_EQ(trail2.GetNode(assignment2.leaf_id)->shared().decision,
            ProtoLiteral(0, 1));
}

TEST(SharedTreeManagerTest, ReplaceSubtreeSharesState) {
  CpModelBuilder model_builder;
  auto bool_var = model_builder.NewBoolVar();
  auto int_var = model_builder.NewIntVar({0, 7});
  auto bool_phase_var = model_builder.NewBoolVar();
  model_builder.AddLessOrEqual(int_var, 6)
      .OnlyEnforceIf({bool_var, bool_phase_var});
  model_builder.Maximize(int_var + bool_phase_var);
  Model model;
  SatParameters params;
  params.set_num_workers(4);
  params.set_shared_tree_num_workers(4);
  params.set_cp_model_presolve(false);
  model.Add(NewSatParameters(params));
  LoadVariables(model_builder.Build(), false, &model);
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  SharedTreeEncoder trail1(nullptr, model.GetOrCreate<CpModelMapping>(),
                           model.GetOrCreate<IntegerEncoder>());
  SharedTreeEncoder trail2(nullptr, model.GetOrCreate<CpModelMapping>(),
                           model.GetOrCreate<IntegerEncoder>());
  const WorkerId worker1 = shared_tree_manager->RegisterWorker();
  SharedTreeManager::SubtreeAssignment assignment1;
  shared_tree_manager->SyncTree(assignment1, trail1, worker1, {},
                                /*replace=*/false);
  assignment1.phase = {ProtoLiteral(3, 1)};
  shared_tree_manager->TrySplitTree(ProtoLiteral(0, 1), assignment1, trail1,
                                    {});
  const NodeId leaf_id1 = assignment1.leaf_id;
  trail1.GetNode(NodeId(2))->AddImplication(ProtoLiteral(2, IntegerValue(1)));
  // Prefer the sibling leaf (decision ~ProtoLiteral(0, 1)).
  ProtoLiteralSketch prefer_sibling;
  prefer_sibling.Add(ProtoLiteral(0, 1).Negated(), 1.0f);
  shared_tree_manager->SyncTree(assignment1, trail1, worker1, prefer_sibling,
                                /*replace=*/true);

  SharedTreeManager::SubtreeAssignment assignment2;
  shared_tree_manager->SyncTree(assignment2, trail2, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_EQ(trail1.Size(), 3);
  EXPECT_EQ(trail2.Size(), 3);
  EXPECT_THAT(assignment1.phase, testing::IsEmpty());
  EXPECT_EQ(assignment2.leaf_id, leaf_id1);
  EXPECT_THAT(trail2.GetNode(assignment2.leaf_id)->shared().var_lower_bounds,
              testing::ElementsAre(testing::Pair(2, IntegerValue(1))));
  EXPECT_THAT(assignment2.phase, testing::ElementsAre(ProtoLiteral(3, 1)));
}

TEST(SharedTreeManagerTest, AssignsLeafMaximizingSimilarityGain) {
  Model model;
  model.Add(NewSatParameters("num_workers: 8 shared_tree_num_workers: 8"));
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  const WorkerId worker1 = shared_tree_manager->RegisterWorker();
  const WorkerId worker2 = shared_tree_manager->RegisterWorker();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);
  SharedTreeManager::SubtreeAssignment assignment1;
  SharedTreeManager::SubtreeAssignment assignment2;
  ProtoLiteralSketch prefer_leaf_7;
  prefer_leaf_7.Add(ProtoLiteral(0, 1), 1.0f);
  prefer_leaf_7.Add(ProtoLiteral(1, 1), 1.0f);
  prefer_leaf_7.Add(ProtoLiteral(2, 1).Negated(), 1.0f);
  shared_tree_manager->SyncTree(assignment1, trail1, worker1, prefer_leaf_7,
                                /*replace=*/true);
  // Leaves 3 (~0), 5 (0, ~1) and 7 (0, 1, ~2) are queued, assigned to worker1.
  shared_tree_manager->TrySplitTree(ProtoLiteral(0, 1), assignment1, trail1,
                                    prefer_leaf_7);
  shared_tree_manager->TrySplitTree(ProtoLiteral(1, 1), assignment1, trail1,
                                    prefer_leaf_7);
  shared_tree_manager->TrySplitTree(ProtoLiteral(2, 1), assignment1, trail1,
                                    prefer_leaf_7);
  // worker2 has higher raw similarity to leaf 7 than leaf 5, while worker1
  // matches leaf 7 strongly (1.0) and leaf 5 weakly (0.0), so leaf 5 gives
  // higher similarity gain.
  ProtoLiteralSketch worker2_sketch;
  worker2_sketch.Add(ProtoLiteral(0, 1), 0.8f);
  worker2_sketch.Add(ProtoLiteral(1, 1), 0.1f);
  worker2_sketch.Add(ProtoLiteral(2, 1).Negated(), 1.0f);

  shared_tree_manager->SyncTree(assignment2, trail2, worker2, worker2_sketch,
                                /*replace=*/true);

  EXPECT_EQ(assignment2.leaf_id, NodeId(5));
}

TEST(SharedTreeManagerTest, UpdatesCachedSimilaritiesOnOwnerReplace) {
  Model model;
  model.Add(NewSatParameters("num_workers: 8 shared_tree_num_workers: 8"));
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  const WorkerId worker1 = shared_tree_manager->RegisterWorker();
  const WorkerId worker2 = shared_tree_manager->RegisterWorker();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);
  SharedTreeManager::SubtreeAssignment assignment1;
  SharedTreeManager::SubtreeAssignment assignment2;
  ProtoLiteralSketch prefer_leaf_7;
  prefer_leaf_7.Add(ProtoLiteral(0, 1), 1.0f);
  prefer_leaf_7.Add(ProtoLiteral(1, 1), 1.0f);
  prefer_leaf_7.Add(ProtoLiteral(2, 1).Negated(), 1.0f);
  shared_tree_manager->SyncTree(assignment1, trail1, worker1, prefer_leaf_7,
                                /*replace=*/true);
  shared_tree_manager->TrySplitTree(ProtoLiteral(0, 1), assignment1, trail1,
                                    prefer_leaf_7);
  shared_tree_manager->TrySplitTree(ProtoLiteral(1, 1), assignment1, trail1,
                                    prefer_leaf_7);
  shared_tree_manager->TrySplitTree(ProtoLiteral(2, 1), assignment1, trail1,
                                    prefer_leaf_7);
  ProtoLiteralSketch worker2_sketch;
  worker2_sketch.Add(ProtoLiteral(0, 1), 0.8f);
  worker2_sketch.Add(ProtoLiteral(1, 1), 0.1f);
  worker2_sketch.Add(ProtoLiteral(2, 1).Negated(), 1.0f);

  // Replacing with an empty sketch refreshes worker1's cached similarities to
  // 0, so leaf 7 now has the highest gain for worker2.
  shared_tree_manager->SyncTree(assignment1, trail1, worker1, {},
                                /*replace=*/true);
  shared_tree_manager->SyncTree(assignment2, trail2, worker2, worker2_sketch,
                                /*replace=*/true);

  EXPECT_EQ(assignment2.leaf_id, NodeId(7));
}

TEST(SharedTreeManagerTest, BreaksGainTiesByRawSimilarity) {
  Model model;
  model.Add(NewSatParameters("num_workers: 8 shared_tree_num_workers: 8"));
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  const WorkerId worker1 = shared_tree_manager->RegisterWorker();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeManager::SubtreeAssignment assignment1;
  shared_tree_manager->SyncTree(assignment1, trail1, worker1, {},
                                /*replace=*/true);
  // All queued leaves (3, 5, 7) are owned by worker1, so all have gain 0 when
  // worker1 replaces.
  shared_tree_manager->TrySplitTree(ProtoLiteral(0, 1), assignment1, trail1,
                                    {});
  shared_tree_manager->TrySplitTree(ProtoLiteral(1, 1), assignment1, trail1,
                                    {});
  shared_tree_manager->TrySplitTree(ProtoLiteral(2, 1), assignment1, trail1,
                                    {});
  ProtoLiteralSketch prefer_leaf_7;
  prefer_leaf_7.Add(ProtoLiteral(0, 1), 1.0f);
  prefer_leaf_7.Add(ProtoLiteral(1, 1), 1.0f);
  prefer_leaf_7.Add(ProtoLiteral(2, 1).Negated(), 1.0f);

  shared_tree_manager->SyncTree(assignment1, trail1, worker1, prefer_leaf_7,
                                /*replace=*/true);

  EXPECT_EQ(assignment1.leaf_id, NodeId(7));
}

TEST(SharedTreeManagerTest, BreaksSimilarityTiesByMinimumNodeId) {
  Model model;
  model.Add(NewSatParameters("num_workers: 8 shared_tree_num_workers: 8"));
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  const WorkerId worker1 = shared_tree_manager->RegisterWorker();
  const WorkerId worker2 = shared_tree_manager->RegisterWorker();
  const WorkerId worker3 = shared_tree_manager->RegisterWorker();
  SharedTreeEncoder trail1(nullptr);
  SharedTreeEncoder trail2(nullptr);
  SharedTreeEncoder trail3(nullptr);
  SharedTreeManager::SubtreeAssignment assignment1;
  SharedTreeManager::SubtreeAssignment assignment2;
  SharedTreeManager::SubtreeAssignment assignment3;
  shared_tree_manager->SyncTree(assignment1, trail1, worker1, {},
                                /*replace=*/true);
  shared_tree_manager->TrySplitTree(ProtoLiteral(0, 1), assignment1, trail1,
                                    {});
  shared_tree_manager->TrySplitTree(ProtoLiteral(1, 1), assignment1, trail1,
                                    {});
  shared_tree_manager->TrySplitTree(ProtoLiteral(2, 1), assignment1, trail1,
                                    {});
  // Assign leaf 3 so queued leaves are {7, 5} (out of NodeId order), all with
  // equal gain and raw similarity (0).
  shared_tree_manager->SyncTree(assignment2, trail2, worker2, {},
                                /*replace=*/true);

  shared_tree_manager->SyncTree(assignment3, trail3, worker3, {},
                                /*replace=*/true);

  EXPECT_EQ(assignment3.leaf_id, NodeId(5));
}

TEST(SharedTreeManagerTest, SyncTreeClosesLratProofWithInvalidLeaf) {
  SatParameters params;
  params.set_output_lrat_proof(true);
  params.set_check_lrat_proof(true);
  params.set_debug_crash_if_lrat_check_fails(
      false);  // Don't crash, return INVALID
  params.set_shared_tree_num_workers(4);
  Model model;
  model.Add(NewSatParameters(params));
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  auto lrat1 = LratProofHandler::MaybeCreate(
      params, model.GetOrCreate<SharedLratProofStatus>(),
      model.GetOrCreate<SharedStatistics>());
  SharedTreeEncoder worker1(lrat1.get());
  auto lrat2 = LratProofHandler::MaybeCreate(
      params, model.GetOrCreate<SharedLratProofStatus>(),
      model.GetOrCreate<SharedStatistics>());
  SharedTreeEncoder worker2(lrat2.get());
  SharedTreeManager::SubtreeAssignment assignment1;
  SharedTreeManager::SubtreeAssignment assignment2;

  shared_tree_manager->SyncTree(assignment1, worker1, kNoWorkerId, {},
                                /*replace=*/false);
  shared_tree_manager->TrySplitTree(ProtoLiteral(0, 1), assignment1, worker1,
                                    {});
  const ClauseUniquePtr clause2 =
      NewClausePtr({Literal(BooleanVariable(0), false)});
  lrat1->AddProblemClause(clause2.get());
  worker1.CloseNode(NodeId(2), {clause2.get()});
  const ClauseUniquePtr clause3 =
      NewClausePtr({Literal(BooleanVariable(0), true)});
  lrat1->AddProblemClause(clause3.get());
  worker1.CloseNode(NodeId(3), {clause3.get()});
  shared_tree_manager->SyncTree(assignment1, worker1, kNoWorkerId, {},
                                /*replace=*/false);

  EXPECT_EQ(lrat1->Check(), SharedLratProofStatus::VALID);
  EXPECT_FALSE(shared_tree_manager->SyncTree(assignment2, worker2, kNoWorkerId,
                                             {}, /*replace=*/false));
  EXPECT_EQ(lrat2->Check(), SharedLratProofStatus::VALID);
}

TEST(SharedTreeManagerTest, CloseLratProofAfterClosingRoot) {
  SatParameters params;
  params.set_output_lrat_proof(true);
  params.set_check_lrat_proof(true);
  params.set_debug_crash_if_lrat_check_fails(true);
  params.set_shared_tree_num_workers(2);
  Model model;
  model.Add(NewSatParameters(params));
  auto* shared_tree_manager = model.GetOrCreate<SharedTreeManager>();
  auto lrat = LratProofHandler::MaybeCreate(
      params, model.GetOrCreate<SharedLratProofStatus>(),
      model.GetOrCreate<SharedStatistics>());
  SharedTreeEncoder worker(lrat.get());
  SharedTreeManager::SubtreeAssignment assignment;
  shared_tree_manager->SyncTree(assignment, worker, kNoWorkerId, {},
                                /*replace=*/false);
  shared_tree_manager->TrySplitTree(ProtoLiteral(0, 1), assignment, worker, {});
  const ClauseUniquePtr clause2 =
      NewClausePtr({Literal(BooleanVariable(0), false)});
  lrat->AddProblemClause(clause2.get());
  worker.CloseNode(NodeId(2), {clause2.get()});
  const ClauseUniquePtr clause3 =
      NewClausePtr({Literal(BooleanVariable(0), true)});
  lrat->AddProblemClause(clause3.get());
  worker.CloseNode(NodeId(3), {clause3.get()});
  shared_tree_manager->SyncTree(assignment, worker, kNoWorkerId, {},
                                /*replace=*/false);

  shared_tree_manager->CloseLratProof();

  EXPECT_EQ(lrat->Check(), SharedLratProofStatus::VALID);
  EXPECT_EQ(shared_tree_manager->NumNodes(), 1);
}

TEST(ProtoLiteralSketchTest, SimilarityAndNegationSymmetry) {
  const ProtoLiteral bool_lit(0, 1);
  const ProtoLiteral int_lit(1, 3);
  ProtoLiteralSketch a;
  a.Add(bool_lit, 2.0f);
  a.Add(int_lit, 1.5f);
  // Negated references (including different bounds on the same variable) map
  // to the same bucket with opposite sign.
  ProtoLiteralSketch neg;
  neg.Add(bool_lit.Negated(), 2.0f);
  neg.Add(ProtoLiteral(1, 7).Negated(), 1.5f);
  ProtoLiteralSketch cancelled = a;
  cancelled.Add(bool_lit.Negated(), 2.0f);
  cancelled.Add(int_lit.Negated(), 1.5f);
  ProtoLiteralSketch shifted = a;
  shifted.Add(ProtoLiteral(2, 1), 1.0f);
  ProtoLiteralSketch expected_delta;
  expected_delta.Add(ProtoLiteral(2, 1), 1.0f);

  EXPECT_DOUBLE_EQ(a.SimilarityScore({}), 0.0);
  EXPECT_NEAR(a.SimilarityScore(a), 1.0, 1e-6);
  EXPECT_NEAR(a.SimilarityScore(neg), -1.0, 1e-6);
  EXPECT_DOUBLE_EQ(a.SimilarityScore(cancelled), 0.0);
  EXPECT_NEAR(shifted.DiffFrom(a).SimilarityScore(expected_delta), 1.0, 1e-6);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
