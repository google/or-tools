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

#include "ortools/sat/presolve/cp_model_detect_routes.h"

#include <vector>

#include "gtest/gtest.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

using ::google::protobuf::contrib::parse_proto::ParseTestProto;

CpModelProto PresolveForTest(const CpModelProto& initial_model,
                             const SatParameters& params = SatParameters()) {
  Model model;
  model.Add(NewSatParameters(params));
  CpModelProto working_model = initial_model;
  CpModelProto mapping_model;
  std::vector<int> postsolve_mapping;
  PresolveContext context(&model, &working_model, &mapping_model);
  PresolveCpModel(&context, &postsolve_mapping);
  return working_model;
}

TEST(DetectRoutesConstraintsTest, DetectRoutesConstraintsFromMtz) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    # Depot outgoing arcs: x01 (0), x02 (1), x03 (2)
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    # Depot incoming arcs: x10 (3), x20 (4), x30 (5)
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    # Customer-customer arcs: x12 (6), x13 (7), x21 (8), x23 (9), x31 (10), x32
    # (11)
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    # Customer load dimension variables: u1 (12), u2 (13), u3 (14)
    variables { domain: [ 10, 100 ] }
    variables { domain: [ 10, 100 ] }
    variables { domain: [ 10, 100 ] }
    # Customer 1 outgoing: x10 + x12 + x13 == 1
    constraints {
      linear {
        vars: [ 3, 6, 7 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    # Customer 1 incoming: x01 + x21 + x31 == 1
    constraints {
      linear {
        vars: [ 0, 8, 10 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    # Customer 2 outgoing: x20 + x21 + x23 == 1
    constraints {
      linear {
        vars: [ 4, 8, 9 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    # Customer 2 incoming: x02 + x12 + x32 == 1
    constraints {
      linear {
        vars: [ 1, 6, 11 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    # Customer 3 outgoing: x30 + x31 + x32 == 1
    constraints {
      linear {
        vars: [ 5, 10, 11 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    # Customer 3 incoming: x03 + x13 + x23 == 1
    constraints {
      linear {
        vars: [ 2, 7, 9 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    # Depot outgoing: x01 + x02 + x03 <= 3
    constraints {
      linear {
        vars: [ 0, 1, 2 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
    # Depot incoming: x10 + x20 + x30 <= 3
    constraints {
      linear {
        vars: [ 3, 4, 5 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 0, 3 ]
      }
    }
    # MTZ 1 -> 2: u1 - u2 + 100*x12 <= 90
    constraints {
      linear {
        vars: [ 12, 13, 6 ]
        coeffs: [ 1, -1, 100 ]
        domain: [ -9223372036854775807, 90 ]
      }
    }
    # MTZ 1 -> 3: u1 - u3 + 100*x13 <= 90
    constraints {
      linear {
        vars: [ 12, 14, 7 ]
        coeffs: [ 1, -1, 100 ]
        domain: [ -9223372036854775807, 90 ]
      }
    }
    # MTZ 2 -> 1: -u1 + u2 + 100*x21 <= 90
    constraints {
      linear {
        vars: [ 12, 13, 8 ]
        coeffs: [ -1, 1, 100 ]
        domain: [ -9223372036854775807, 90 ]
      }
    }
    # MTZ 2 -> 3: u2 - u3 + 100*x23 <= 90
    constraints {
      linear {
        vars: [ 13, 14, 9 ]
        coeffs: [ 1, -1, 100 ]
        domain: [ -9223372036854775807, 90 ]
      }
    }
    # MTZ 3 -> 1: -u1 + u3 + 100*x31 <= 90
    constraints {
      linear {
        vars: [ 12, 14, 10 ]
        coeffs: [ -1, 1, 100 ]
        domain: [ -9223372036854775807, 90 ]
      }
    }
    # MTZ 3 -> 2: -u2 + u3 + 100*x32 <= 90
    constraints {
      linear {
        vars: [ 13, 14, 11 ]
        coeffs: [ -1, 1, 100 ]
        domain: [ -9223372036854775807, 90 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 ]
      coeffs: [ 10, 11, 12, 13, 14, 15, 5, 6, 7, 8, 9, 10 ]
    }
  )pb");

  const CpModelProto presolved_model =
      PresolveForTest(initial_model, SatParameters());

  int num_routes = 0;
  for (const ConstraintProto& ct : presolved_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kRoutes) {
      ++num_routes;
      const RoutesConstraintProto& routes = ct.routes();
      // Should have 6 internal arcs + 3 depot out + 3 depot in = 12 arcs.
      EXPECT_EQ(routes.tails_size(), 12);
      EXPECT_EQ(routes.heads_size(), 12);
      EXPECT_EQ(routes.literals_size(), 12);
    }
  }
  EXPECT_EQ(num_routes, 1);
}

TEST(DetectRoutesConstraintsTest, DetectsRoutesFromFourTermLiftedMtz) {
  // 3 customers (u_1, u_2, u_3 in [1, 10]), 12 arc literals:
  // 0: 0->1, 1: 0->2, 2: 0->3
  // 3: 1->0, 4: 2->0, 5: 3->0
  // 6: 1->2, 7: 2->1
  // 8: 1->3, 9: 3->1
  // 10: 2->3, 11: 3->2
  // Desrochers-Laporte 4-term lifted MTZ:
  // u_i - u_j + 10 * x_{i,j} + 8 * x_{j,i} <= 9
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
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    variables { domain: [ 1, 10 ] }
    constraints { exactly_one { literals: [ 0, 7, 9 ] } }
    constraints { exactly_one { literals: [ 1, 6, 11 ] } }
    constraints { exactly_one { literals: [ 2, 8, 10 ] } }
    constraints { exactly_one { literals: [ 3, 6, 8 ] } }
    constraints { exactly_one { literals: [ 4, 7, 10 ] } }
    constraints { exactly_one { literals: [ 5, 9, 11 ] } }
    constraints {
      linear {
        vars: [ 12, 13, 6, 7 ]
        coeffs: [ 1, -1, 10, 8 ]
        domain: [ -9223372036854775808, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 13, 12, 7, 6 ]
        coeffs: [ 1, -1, 10, 8 ]
        domain: [ -9223372036854775808, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 12, 14, 8, 9 ]
        coeffs: [ 1, -1, 10, 8 ]
        domain: [ -9223372036854775808, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 12, 9, 8 ]
        coeffs: [ 1, -1, 10, 8 ]
        domain: [ -9223372036854775808, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 13, 14, 10, 11 ]
        coeffs: [ 1, -1, 10, 8 ]
        domain: [ -9223372036854775808, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 13, 11, 10 ]
        coeffs: [ 1, -1, 10, 8 ]
        domain: [ -9223372036854775808, 9 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  int num_routes = 0;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kRoutes) {
      ++num_routes;
    }
  }
  EXPECT_EQ(num_routes, 1);
}

TEST(DetectRoutesConstraintsTest,
     DoesNotDetectRoutesWithAtMostOneDegreeConstraint) {
  // Same structure as a 3-customer MTZ routing model, except that the outgoing
  // degree constraint of customer 1 is an at_most_one. So customer 1 can have
  // no outgoing arc, which a routes constraint would forbid. The optimum is 0
  // with x12 = x13 = d10 = 0 and e = 1.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables {
      name: "x12"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x13"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x21"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x23"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x31"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x32"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d01"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d02"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d03"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d10"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d20"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d30"
      domain: [ 0, 1 ]
    }
    variables {
      name: "e"
      domain: [ 0, 1 ]
    }
    variables {
      name: "u1"
      domain: [ 1, 10 ]
    }
    variables {
      name: "u2"
      domain: [ 1, 10 ]
    }
    variables {
      name: "u3"
      domain: [ 1, 10 ]
    }
    constraints { at_most_one { literals: [ 0, 1, 9 ] } }
    constraints { exactly_one { literals: [ 2, 3, 10 ] } }
    constraints { exactly_one { literals: [ 4, 5, 11 ] } }
    constraints { exactly_one { literals: [ 2, 4, 6 ] } }
    constraints { exactly_one { literals: [ 0, 5, 7 ] } }
    constraints { exactly_one { literals: [ 1, 3, 8 ] } }
    constraints { exactly_one { literals: [ 9, 12 ] } }
    constraints {
      linear {
        vars: [ 13, 14, 0 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 13, 15, 1 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 13, 2 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 15, 3 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 15, 13, 4 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 15, 14, 5 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    objective {
      vars: [ 0, 1, 9 ]
      coeffs: [ 1, 1, 10 ]
    }
  )pb");
  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 0);
}

TEST(DetectRoutesConstraintsTest, DetectsRoutesWithOptionalCustomer) {
  // MIP encoding of 3 customers where customer 3 is optional: its outgoing and
  // incoming arcs sum to its "visited" variable y3, so the literal not(y3) is a
  // self-loop on customer 3. Internal arcs cost 1, depot arcs cost 10, and
  // visiting customer 3 earns 5. The optimum is 0 -> 1 -> 2 -> 3 -> 0 with a
  // cost of 22 - 5 = 17.
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables {
      name: "x12"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x13"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x21"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x23"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x31"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x32"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d01"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d02"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d03"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d10"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d20"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d30"
      domain: [ 0, 1 ]
    }
    variables {
      name: "y3"
      domain: [ 0, 1 ]
    }
    variables {
      name: "u1"
      domain: [ 1, 10 ]
    }
    variables {
      name: "u2"
      domain: [ 1, 10 ]
    }
    variables {
      name: "u3"
      domain: [ 1, 10 ]
    }
    constraints {
      linear {
        vars: [ 0, 1, 9 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 3, 10 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 4, 5, 11, 12 ]
        coeffs: [ 1, 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 2, 4, 6 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 0, 5, 7 ]
        coeffs: [ 1, 1, 1 ]
        domain: [ 1, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 1, 3, 8, 12 ]
        coeffs: [ 1, 1, 1, -1 ]
        domain: [ 0, 0 ]
      }
    }
    constraints {
      linear {
        vars: [ 13, 14, 0 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 13, 15, 1 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 13, 2 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 15, 3 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 15, 13, 4 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 15, 14, 5 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12 ]
      coeffs: [ 1, 1, 1, 1, 1, 1, 10, 10, 10, 10, 10, 10, -5 ]
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  int num_routes = 0;
  int num_self_loops = 0;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() != ConstraintProto::kRoutes) continue;
    ++num_routes;
    for (int i = 0; i < ct.routes().tails_size(); ++i) {
      if (ct.routes().tails(i) == ct.routes().heads(i)) ++num_self_loops;
    }
  }
  EXPECT_EQ(num_routes, 1);
  EXPECT_EQ(num_self_loops, 1);

  const CpSolverResponse response = Solve(initial_model);
  ASSERT_EQ(response.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(response.objective_value(), 17);
}

TEST(DetectRoutesConstraintsTest, DetectsRoutesWithSingleInternalArc) {
  // Customer 1 has a single internal outgoing arc x12, whose literal is also in
  // the incoming exactly_one {x12, x32, d02} of customer 2. This exactly_one
  // must be ignored when matching the outgoing exactly_one of customer 1, since
  // it contains another internal arc (x32). Same for x23 and customer 3. The
  // nodes 1 and 3 have two parallel depot arcs (d10, d10b) and (d03, d03b).
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables {
      name: "x12"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x21"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x23"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x31"
      domain: [ 0, 1 ]
    }
    variables {
      name: "x32"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d01"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d02"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d03"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d03b"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d10"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d10b"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d20"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d30"
      domain: [ 0, 1 ]
    }
    variables {
      name: "u1"
      domain: [ 1, 10 ]
    }
    variables {
      name: "u2"
      domain: [ 1, 10 ]
    }
    variables {
      name: "u3"
      domain: [ 1, 10 ]
    }
    constraints { exactly_one { literals: [ 0, 9, 10 ] } }
    constraints { exactly_one { literals: [ 1, 2, 11 ] } }
    constraints { exactly_one { literals: [ 3, 4, 12 ] } }
    constraints { exactly_one { literals: [ 1, 3, 5 ] } }
    constraints { exactly_one { literals: [ 0, 4, 6 ] } }
    constraints { exactly_one { literals: [ 2, 7, 8 ] } }
    constraints {
      linear {
        vars: [ 13, 14, 0 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 13, 1 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 14, 15, 2 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 15, 13, 3 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 15, 14, 4 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
  )pb");
  SatParameters params;
  params.set_keep_all_feasible_solutions_in_presolve(true);
  const CpModelProto presolved = PresolveForTest(initial_model, params);
  int num_routes = 0;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kRoutes) ++num_routes;
  }
  EXPECT_EQ(num_routes, 1);
}

TEST(DetectRoutesConstraintsTest, DirectCallOnEmptyModel) {
  Model model;
  CpModelProto working_model;
  CpModelProto mapping_model;
  PresolveContext context(&model, &working_model, &mapping_model);
  SolverLogger logger;
  TimeLimit time_limit;
  EXPECT_EQ(DetectRoutesConstraints(&context, &logger, &time_limit), kOk);
  EXPECT_EQ(working_model.constraints_size(), 0);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
