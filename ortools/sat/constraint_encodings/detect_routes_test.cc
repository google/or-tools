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

#include "ortools/sat/constraint_encodings/detect_routes.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "ortools/base/parse_test_proto.h"
#include "ortools/sat/constraint_encodings/constraint_encodings.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/sat/presolve/cp_model_presolve.h"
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
  int num_enforced_linear2 = 0;
  int num_unenforced_mtz_linear = 0;
  for (const ConstraintProto& ct : presolved.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kRoutes) {
      ++num_routes;
    } else if (ct.constraint_case() == ConstraintProto::kLinear &&
               ct.enforcement_literal().size() == 1 &&
               ct.linear().vars_size() == 2) {
      ++num_enforced_linear2;
    } else if (ct.constraint_case() == ConstraintProto::kLinear &&
               ct.enforcement_literal().empty() &&
               ct.linear().vars_size() >= 3) {
      ++num_unenforced_mtz_linear;
    }
  }
  EXPECT_EQ(num_routes, 1);
  EXPECT_GE(num_enforced_linear2, 6);
  EXPECT_EQ(num_unenforced_mtz_linear, 0);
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

TEST(DetectRoutesConstraintsTest, RespectsConvertEncodedConstraintsFlag) {
  const CpModelProto initial_model = ParseTestProto(R"pb(
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 0, 1 ] }
    variables { domain: [ 1, 2 ] }
    variables { domain: [ 1, 2 ] }
    constraints { exactly_one { literals: [ 0, 1 ] } }
    constraints { exactly_one { literals: [ 2, 4 ] } }
    constraints { exactly_one { literals: [ 3, 5 ] } }
    constraints { exactly_one { literals: [ 2, 3 ] } }
    constraints { exactly_one { literals: [ 0, 5 ] } }
    constraints { exactly_one { literals: [ 1, 4 ] } }
    constraints {
      linear {
        vars: [ 6, 7, 4 ]
        coeffs: [ 1, -1, 2 ]
        domain: [ -10, 1 ]
      }
    }
    constraints {
      linear {
        vars: [ 7, 6, 5 ]
        coeffs: [ 1, -1, 2 ]
        domain: [ -10, 1 ]
      }
    }
  )pb");
  SatParameters disabled;
  disabled.set_convert_encoded_constraints(false);
  const CpModelProto presolved = PresolveForTest(initial_model, disabled);
  for (const ConstraintProto& ct : presolved.constraints()) {
    EXPECT_NE(ct.constraint_case(), ConstraintProto::kRoutes);
    EXPECT_NE(ct.constraint_case(), ConstraintProto::kCircuit);
  }
}

int CountConstraintType(const CpModelProto& model,
                        ConstraintProto::ConstraintCase type) {
  int count = 0;
  for (const ConstraintProto& ct : model.constraints()) {
    if (ct.constraint_case() == type) ++count;
  }
  return count;
}

TEST(DetectRoutesConstraintsTest,
     DetectRoutesFromMtzWithAtMostOneCountingAndNegativeControl) {
  // 4-node (depot 0 + customers 1..3) MTZ TSP where outgoing degrees (depot
  // and customers) are `exactly_one`, and incoming degrees are `at_most_one`
  // (`sum <= 1`). With depot incoming `at_most_one` closing the partition,
  // closed counting proves all incoming constraints are `exactly_one`.
  const auto build_model = [](bool include_depot_in) {
    CpModelProto m;
    const int n = 4;
    std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        x[i][j] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    std::vector<int> u(n);
    for (int i = 1; i < n; ++i) {
      u[i] = m.variables_size();
      FillDomainInProto(Domain(1, n - 1), m.add_variables());
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* out = m.add_constraints();
      for (int j = 0; j < n; ++j) {
        if (i != j) out->mutable_exactly_one()->add_literals(x[i][j]);
      }
      if (i > 0 || include_depot_in) {
        ConstraintProto* in = m.add_constraints();
        for (int j = 0; j < n; ++j) {
          if (i != j) {
            in->mutable_linear()->add_vars(x[j][i]);
            in->mutable_linear()->add_coeffs(1);
          }
        }
        in->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        in->mutable_linear()->add_domain(1);
      }
    }
    for (int i = 1; i < n; ++i) {
      for (int j = 1; j < n; ++j) {
        if (i == j) continue;
        ConstraintProto* mtz = m.add_constraints();
        mtz->mutable_linear()->add_vars(u[i]);
        mtz->mutable_linear()->add_vars(u[j]);
        mtz->mutable_linear()->add_vars(x[i][j]);
        mtz->mutable_linear()->add_coeffs(1);
        mtz->mutable_linear()->add_coeffs(-1);
        mtz->mutable_linear()->add_coeffs(n);
        mtz->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        mtz->mutable_linear()->add_domain(n - 1);
      }
    }
    const int costs[4][4] = {
        {0, 10, 15, 20}, {5, 0, 9, 10}, {6, 13, 0, 12}, {8, 8, 9, 0}};
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        m.mutable_objective()->add_vars(x[i][j]);
        m.mutable_objective()->add_coeffs(costs[i][j]);
      }
    }
    return m;
  };

  // Without depot incoming closure, incoming `sum <= 1` cannot be closed!
  {
    const CpModelProto open_m = build_model(/*include_depot_in=*/false);
    const CpModelProto presolved = PresolveForTest(open_m);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kRoutes), 0);
  }

  // With depot closure, `kRoutes` IS emitted and OPTIMAL matches `no_presolve`.
  {
    const CpModelProto closed_m = build_model(/*include_depot_in=*/true);
    ASSERT_EQ(ValidateCpModel(closed_m), "");
    const CpModelProto presolved = PresolveForTest(closed_m);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kRoutes), 1);

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse ref_resp =
        SolveWithParameters(closed_m, no_presolve);
    const CpSolverResponse opt_resp = SolveWithParameters(closed_m, no_probe);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(opt_resp.objective_value(), 35.0);  // 0->1->3->2->0 = 10+10+9+6.
    EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(closed_m, opt_resp.solution()));
  }
}

TEST(DetectRoutesConstraintsTest,
     DetectPositionalCircuitCyclicFixedDepotAndNegativeControl) {
  // Part 1: Full cyclic 4x4 Picard-Queyranne permutation matrix `z[i, k]` +
  // transition `~z[i, k] \/ ~z[j, (k+1)%4] \/ x[i, j]`.
  {
    CpModelProto m;
    const int n = 4;
    std::vector<std::vector<int>> z(n, std::vector<int>(n));
    for (int i = 0; i < n; ++i) {
      for (int k = 0; k < n; ++k) {
        z[i][k] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* row = m.add_constraints();
      ConstraintProto* col = m.add_constraints();
      for (int k = 0; k < n; ++k) {
        row->mutable_exactly_one()->add_literals(z[i][k]);
        col->mutable_at_most_one()->add_literals(z[k][i]);
      }
    }
    std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        x[i][j] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        for (int k = 0; k < n; ++k) {
          ConstraintProto* cl = m.add_constraints();
          cl->mutable_bool_or()->add_literals(NegatedRef(z[i][k]));
          cl->mutable_bool_or()->add_literals(NegatedRef(z[j][(k + 1) % n]));
          cl->mutable_bool_or()->add_literals(x[i][j]);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* out_amo = m.add_constraints();
      ConstraintProto* in_amo = m.add_constraints();
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        out_amo->mutable_at_most_one()->add_literals(x[i][j]);
        in_amo->mutable_at_most_one()->add_literals(x[j][i]);
      }
    }
    const int costs[4][4] = {
        {0, 10, 15, 20}, {5, 0, 9, 10}, {6, 13, 0, 12}, {8, 8, 9, 0}};
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        m.mutable_objective()->add_vars(x[i][j]);
        m.mutable_objective()->add_coeffs(costs[i][j]);
      }
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto presolved = PresolveForTest(m);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kCircuit), 1);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kBoolOr), 0);
    EXPECT_EQ(presolved.variables_size(), n * (n - 1));

    SatParameters keep_all;
    keep_all.set_keep_all_feasible_solutions_in_presolve(true);
    const CpModelProto kept = PresolveForTest(m, keep_all);
    EXPECT_EQ(CountConstraintType(kept, ConstraintProto::kCircuit), 1);
    EXPECT_GT(kept.variables_size(), n * (n - 1));

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
    const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(opt_resp.objective_value(), 35.0);
    EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
  }

  // Part 2: Fixed-depot 4-node TSP via 3x3 permutation matrix `z[1..3, 1..3]` +
  // `z[i, k] /\ z[j, k+1] => x[i, j]` + `z[j, 1] => x[0, j]` + `z[i, 3] => x[i,
  // 0]`.
  {
    CpModelProto m;
    const int n = 4;
    const int k = n - 1;  // 3 customers in 3 slots.
    std::vector<std::vector<int>> z(n, std::vector<int>(n, -1));
    for (int i = 1; i < n; ++i) {
      for (int s = 1; s < n; ++s) {
        z[i][s] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    for (int a = 1; a < n; ++a) {
      ConstraintProto* row = m.add_constraints();
      ConstraintProto* col = m.add_constraints();
      for (int b = 1; b < n; ++b) {
        row->mutable_exactly_one()->add_literals(z[a][b]);
        col->mutable_exactly_one()->add_literals(z[b][a]);
      }
    }
    std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        x[i][j] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    for (int i = 1; i <= k; ++i) {
      ConstraintProto* cl0 = m.add_constraints();
      cl0->mutable_bool_or()->add_literals(NegatedRef(z[i][1]));
      cl0->mutable_bool_or()->add_literals(x[0][i]);
      ConstraintProto* cl1 = m.add_constraints();
      cl1->mutable_bool_or()->add_literals(NegatedRef(z[i][k]));
      cl1->mutable_bool_or()->add_literals(x[i][0]);
      for (int j = 1; j <= k; ++j) {
        if (i == j) continue;
        for (int s = 1; s < k; ++s) {
          ConstraintProto* st = m.add_constraints();
          st->mutable_bool_or()->add_literals(NegatedRef(z[i][s]));
          st->mutable_bool_or()->add_literals(NegatedRef(z[j][s + 1]));
          st->mutable_bool_or()->add_literals(x[i][j]);
        }
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* out = m.add_constraints();
      ConstraintProto* in = m.add_constraints();
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        out->mutable_exactly_one()->add_literals(x[i][j]);
        in->mutable_exactly_one()->add_literals(x[j][i]);
      }
    }
    const int costs[4][4] = {
        {0, 10, 15, 20}, {5, 0, 9, 10}, {6, 13, 0, 12}, {8, 8, 9, 0}};
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        m.mutable_objective()->add_vars(x[i][j]);
        m.mutable_objective()->add_coeffs(costs[i][j]);
      }
    }
    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto presolved = PresolveForTest(m);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kCircuit), 1);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kBoolOr), 0);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kBoolAnd), 0);
    EXPECT_EQ(presolved.variables_size(), n * (n - 1));

    // Negative control: an extra side constraint coupling different rows and
    // slots (`z[1][1] + z[2][2] <= 1`) prevents grid removal while keeping
    // `kCircuit` detection and postsolve soundness intact.
    {
      CpModelProto constrained = m;
      ConstraintProto* side = constrained.add_constraints();
      side->mutable_linear()->add_vars(z[1][1]);
      side->mutable_linear()->add_vars(z[2][2]);
      side->mutable_linear()->add_coeffs(1);
      side->mutable_linear()->add_coeffs(1);
      side->mutable_linear()->add_domain(0);
      side->mutable_linear()->add_domain(1);
      const CpModelProto constrained_presolved = PresolveForTest(constrained);
      EXPECT_EQ(
          CountConstraintType(constrained_presolved, ConstraintProto::kCircuit),
          1);
      EXPECT_GT(constrained_presolved.variables_size(), n * (n - 1));
      SatParameters no_presolve_side;
      no_presolve_side.set_cp_model_presolve(false);
      SatParameters no_probe_side;
      no_probe_side.set_cp_model_probing_level(0);
      const CpSolverResponse ref_side =
          SolveWithParameters(constrained, no_presolve_side);
      const CpSolverResponse opt_side =
          SolveWithParameters(constrained, no_probe_side);
      ASSERT_EQ(ref_side.status(), CpSolverStatus::OPTIMAL);
      ASSERT_EQ(opt_side.status(), CpSolverStatus::OPTIMAL);
      EXPECT_EQ(ref_side.objective_value(), opt_side.objective_value());
      EXPECT_TRUE(SolutionIsFeasible(constrained, opt_side.solution()));
    }

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
    const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(opt_resp.objective_value(), 35.0);
    EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
  }

  // Part 3: Negative control — missing node out-degree bound `at_most_one`
  // must NOT emit `kCircuit`.
  {
    CpModelProto m;
    const int n = 3;
    std::vector<std::vector<int>> z(n, std::vector<int>(n));
    for (int i = 0; i < n; ++i) {
      for (int k = 0; k < n; ++k) {
        z[i][k] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    for (int i = 0; i < n; ++i) {
      ConstraintProto* row = m.add_constraints();
      ConstraintProto* col = m.add_constraints();
      for (int k = 0; k < n; ++k) {
        row->mutable_exactly_one()->add_literals(z[i][k]);
        col->mutable_exactly_one()->add_literals(z[k][i]);
      }
    }
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        const int xij = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        for (int k = 0; k < n; ++k) {
          ConstraintProto* cl = m.add_constraints();
          cl->mutable_bool_or()->add_literals(NegatedRef(z[i][k]));
          cl->mutable_bool_or()->add_literals(NegatedRef(z[j][(k + 1) % n]));
          cl->mutable_bool_or()->add_literals(xij);
        }
      }
    }
    const CpModelProto presolved = PresolveForTest(m);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kCircuit), 0);
  }
}

TEST(DetectRoutesConstraintsTest, RandomizedPositionalAndCountingFuzzer) {
  std::mt19937 rng(20261214);
  for (int trial = 0; trial < 12; ++trial) {
    CpModelProto m;
    const int n = 4 + (trial % 2);
    const int mode =
        trial % 3;  // 0: MTZ+counting, 1: cyclic z, 2: fixed-start z
    std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
    for (int i = 0; i < n; ++i) {
      for (int j = 0; j < n; ++j) {
        if (i == j) continue;
        x[i][j] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        m.mutable_objective()->add_vars(x[i][j]);
        m.mutable_objective()->add_coeffs(
            std::uniform_int_distribution<int64_t>(5, 30)(rng));
      }
    }

    if (mode == 0) {
      std::vector<int> u(n);
      for (int i = 1; i < n; ++i) {
        u[i] = m.variables_size();
        FillDomainInProto(Domain(1, n - 1), m.add_variables());
      }
      for (int i = 0; i < n; ++i) {
        ConstraintProto* out = m.add_constraints();
        ConstraintProto* in = m.add_constraints();
        for (int j = 0; j < n; ++j) {
          if (i == j) continue;
          out->mutable_exactly_one()->add_literals(x[i][j]);
          in->mutable_at_most_one()->add_literals(x[j][i]);
        }
      }
      for (int i = 1; i < n; ++i) {
        for (int j = 1; j < n; ++j) {
          if (i == j) continue;
          ConstraintProto* mtz = m.add_constraints();
          mtz->mutable_linear()->add_vars(u[i]);
          mtz->mutable_linear()->add_vars(u[j]);
          mtz->mutable_linear()->add_vars(x[i][j]);
          mtz->mutable_linear()->add_coeffs(1);
          mtz->mutable_linear()->add_coeffs(-1);
          mtz->mutable_linear()->add_coeffs(n);
          mtz->mutable_linear()->add_domain(
              std::numeric_limits<int64_t>::min());
          mtz->mutable_linear()->add_domain(n - 1);
        }
      }
    } else if (mode == 1) {
      std::vector<std::vector<int>> z(n, std::vector<int>(n));
      for (int i = 0; i < n; ++i) {
        for (int s = 0; s < n; ++s) {
          z[i][s] = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
        }
      }
      for (int i = 0; i < n; ++i) {
        ConstraintProto* r = m.add_constraints();
        ConstraintProto* c = m.add_constraints();
        ConstraintProto* out = m.add_constraints();
        ConstraintProto* in = m.add_constraints();
        for (int s = 0; s < n; ++s) {
          r->mutable_exactly_one()->add_literals(z[i][s]);
          c->mutable_at_most_one()->add_literals(z[s][i]);
          if (i != s) {
            out->mutable_at_most_one()->add_literals(x[i][s]);
            in->mutable_at_most_one()->add_literals(x[s][i]);
          }
        }
      }
      for (int i = 0; i < n; ++i) {
        for (int j = 0; j < n; ++j) {
          if (i == j) continue;
          for (int s = 0; s < n; ++s) {
            ConstraintProto* cl = m.add_constraints();
            cl->mutable_bool_or()->add_literals(NegatedRef(z[i][s]));
            cl->mutable_bool_or()->add_literals(NegatedRef(z[j][(s + 1) % n]));
            cl->mutable_bool_or()->add_literals(x[i][j]);
          }
        }
      }
    } else {
      const int k = n - 1;
      std::vector<std::vector<int>> z(n, std::vector<int>(n, -1));
      for (int i = 1; i <= k; ++i) {
        for (int s = 1; s <= k; ++s) {
          z[i][s] = m.variables_size();
          FillDomainInProto(Domain(0, 1), m.add_variables());
        }
      }
      for (int a = 1; a <= k; ++a) {
        ConstraintProto* r = m.add_constraints();
        ConstraintProto* c = m.add_constraints();
        for (int b = 1; b <= k; ++b) {
          r->mutable_exactly_one()->add_literals(z[a][b]);
          c->mutable_exactly_one()->add_literals(z[b][a]);
        }
      }
      for (int i = 0; i < n; ++i) {
        ConstraintProto* out = m.add_constraints();
        ConstraintProto* in = m.add_constraints();
        for (int j = 0; j < n; ++j) {
          if (i == j) continue;
          out->mutable_at_most_one()->add_literals(x[i][j]);
          in->mutable_at_most_one()->add_literals(x[j][i]);
        }
      }
      for (int i = 1; i <= k; ++i) {
        ConstraintProto* d0 = m.add_constraints();
        d0->mutable_bool_or()->add_literals(NegatedRef(z[i][1]));
        d0->mutable_bool_or()->add_literals(x[0][i]);
        ConstraintProto* d1 = m.add_constraints();
        d1->mutable_bool_or()->add_literals(NegatedRef(z[i][k]));
        d1->mutable_bool_or()->add_literals(x[i][0]);
        for (int j = 1; j <= k; ++j) {
          if (i == j) continue;
          for (int s = 1; s < k; ++s) {
            ConstraintProto* st = m.add_constraints();
            st->mutable_bool_or()->add_literals(NegatedRef(z[i][s]));
            st->mutable_bool_or()->add_literals(NegatedRef(z[j][s + 1]));
            st->mutable_bool_or()->add_literals(x[i][j]);
          }
        }
      }
    }

    ASSERT_EQ(ValidateCpModel(m), "");
    const CpModelProto presolved = PresolveForTest(m);
    if (mode == 0) {
      EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kRoutes), 1);
    } else {
      EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kCircuit), 1);
    }

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
    const CpSolverResponse probe0_resp = SolveWithParameters(m, no_probe);
    const CpSolverResponse full_resp = Solve(m);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(probe0_resp.status(), CpSolverStatus::OPTIMAL);
    ASSERT_EQ(full_resp.status(), CpSolverStatus::OPTIMAL);
    EXPECT_EQ(ref_resp.objective_value(), probe0_resp.objective_value());
    EXPECT_EQ(ref_resp.objective_value(), full_resp.objective_value());
    EXPECT_TRUE(SolutionIsFeasible(m, probe0_resp.solution()));
    EXPECT_TRUE(SolutionIsFeasible(m, full_resp.solution()));
  }
}

TEST(DetectRoutesConstraintsTest,
     DetectsRoutesFromEnforcedLinear2WithBothVariableOrders) {
  // Enforced linear2 MTZ rows `u[i] - u[j] <= -1` where `i > j` get sorted by
  // variable index during canonicalization to `[-1, 1]` (`coeffs(0) < 0`).
  // Regression test ensuring both directions keep their true orientation
  // instead of colliding as parallel arcs.
  CpModelProto m;
  const int n = 5;  // Depot 0 + customers 1..4.
  std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
  }
  std::vector<int> u(n, -1);
  for (int i = 1; i < n; ++i) {
    u[i] = m.variables_size();
    FillDomainInProto(Domain(1, n - 1), m.add_variables());
  }
  for (int i = 1; i < n; ++i) {
    ConstraintProto* out = m.add_constraints();
    ConstraintProto* in = m.add_constraints();
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      out->mutable_exactly_one()->add_literals(x[i][j]);
      in->mutable_exactly_one()->add_literals(x[j][i]);
    }
  }
  for (int i = 1; i < n; ++i) {
    for (int j = 1; j < n; ++j) {
      if (i == j) continue;
      ConstraintProto* mtz = m.add_constraints();
      mtz->add_enforcement_literal(x[i][j]);
      mtz->mutable_linear()->add_vars(u[i]);
      mtz->mutable_linear()->add_vars(u[j]);
      mtz->mutable_linear()->add_coeffs(1);
      mtz->mutable_linear()->add_coeffs(-1);
      mtz->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      mtz->mutable_linear()->add_domain(-1);
    }
  }
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      m.mutable_objective()->add_vars(x[i][j]);
      m.mutable_objective()->add_coeffs((i + 1) * (j + 2) + (i < j ? 1 : 7));
    }
  }

  ASSERT_EQ(ValidateCpModel(m), "");
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  const CpModelProto presolved = PresolveForTest(m, no_probe);
  EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kRoutes), 1);

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectRoutesConstraintsTest,
     SkipsIncompleteMtzComponentWithMissingInternalArcs) {
  // First MTZ variable set `t` misses one internal edge (1 -> 2), which would
  // otherwise make `x[1][2]` look like an extra depot arc out of node 1 and
  // into node 2. The second MTZ set `q` has all internal edges and must be
  // selected cleanly without creating spurious `routes: depot arc aggregation`
  // vars.
  CpModelProto m;
  const int n = 5;
  std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = m.variables_size();
      FillDomainInProto(Domain(0, 1), m.add_variables());
    }
  }
  std::vector<int> t(n, -1);
  std::vector<int> q(n, -1);
  for (int i = 1; i < n; ++i) {
    t[i] = m.variables_size();
    FillDomainInProto(Domain(0, 100), m.add_variables());
  }
  for (int i = 1; i < n; ++i) {
    q[i] = m.variables_size();
    FillDomainInProto(Domain(1, n - 1), m.add_variables());
  }
  for (int i = 1; i < n; ++i) {
    ConstraintProto* out = m.add_constraints();
    ConstraintProto* in = m.add_constraints();
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      out->mutable_exactly_one()->add_literals(x[i][j]);
      in->mutable_exactly_one()->add_literals(x[j][i]);
    }
  }
  for (int i = 1; i < n; ++i) {
    for (int j = 1; j < n; ++j) {
      if (i == j) continue;
      if (!(i == 1 && j == 2)) {
        ConstraintProto* ct_t = m.add_constraints();
        ct_t->add_enforcement_literal(x[i][j]);
        ct_t->mutable_linear()->add_vars(t[i]);
        ct_t->mutable_linear()->add_vars(t[j]);
        ct_t->mutable_linear()->add_coeffs(1);
        ct_t->mutable_linear()->add_coeffs(-1);
        ct_t->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
        ct_t->mutable_linear()->add_domain(-3);
      }
      ConstraintProto* ct_q = m.add_constraints();
      ct_q->add_enforcement_literal(x[i][j]);
      ct_q->mutable_linear()->add_vars(q[i]);
      ct_q->mutable_linear()->add_vars(q[j]);
      ct_q->mutable_linear()->add_coeffs(1);
      ct_q->mutable_linear()->add_coeffs(-1);
      ct_q->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
      ct_q->mutable_linear()->add_domain(-1);
    }
  }
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      m.mutable_objective()->add_vars(x[i][j]);
      m.mutable_objective()->add_coeffs(3 * i + 5 * j + 1);
    }
  }

  ASSERT_EQ(ValidateCpModel(m), "");
  Model model;
  SatParameters no_probe;
  no_probe.set_cp_model_probing_level(0);
  model.Add(NewSatParameters(no_probe));
  CpModelProto working_model = m;
  CpModelProto mapping_model;
  std::vector<int> postsolve_mapping;
  PresolveContext context(&model, &working_model, &mapping_model);
  ASSERT_EQ(PresolveCpModel(&context, &postsolve_mapping),
            CpSolverStatus::UNKNOWN);
  EXPECT_EQ(CountConstraintType(working_model, ConstraintProto::kRoutes), 1);
  EXPECT_FALSE(context.stats_by_rule_name().contains(
      "new_bool: routes: depot arc aggregation"));

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
  const CpSolverResponse opt_resp = SolveWithParameters(m, no_probe);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(opt_resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), opt_resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(m, opt_resp.solution()));
}

TEST(DetectRoutesConstraintsTest, RandomizedMultiDepotVrpFuzzer) {
  std::mt19937 rng(20261215);
  for (int trial = 0; trial < 12; ++trial) {
    CpModelProto m;
    const int num_customers = 4 + (trial % 2);
    const int num_depots = 2 + (trial % 2);  // 2 or 3 depots.
    const bool enforce_same_depot = (trial % 2 == 0);
    const bool with_explicit_depot_mtz = ((trial / 2) % 2 == 1);
    const bool allow_optional = ((trial / 4) % 2 == 1);
    const bool use_enforced_mtz = ((trial / 3) % 2 == 1);

    // Build depot eligibility: customer 0 always gets all depots; others get at
    // least one depot (with at least two depots on most customers so parallel
    // depot arc collapse is heavily exercised).
    std::vector<std::vector<int>> cust_depots(num_customers);
    for (int i = 0; i < num_customers; ++i) {
      for (int d = 0; d < num_depots; ++d) {
        if (i == 0 || (rng() % 4 != 0) || d == (i % num_depots)) {
          cust_depots[i].push_back(d);
        }
      }
    }

    std::vector<std::vector<int>> x_out(num_depots,
                                        std::vector<int>(num_customers, -1));
    std::vector<std::vector<int>> x_in(num_customers,
                                       std::vector<int>(num_depots, -1));
    for (int i = 0; i < num_customers; ++i) {
      for (const int d : cust_depots[i]) {
        x_out[d][i] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        x_in[i][d] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    std::vector<std::vector<int>> x(num_customers,
                                    std::vector<int>(num_customers, -1));
    for (int i = 0; i < num_customers; ++i) {
      for (int j = 0; j < num_customers; ++j) {
        if (i == j && !allow_optional) continue;
        x[i][j] = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
      }
    }
    if (allow_optional) {
      // Force customer 0 mandatory so depot routing remains active.
      ConstraintProto* mandatory = m.add_constraints();
      mandatory->mutable_linear()->add_vars(x[0][0]);
      mandatory->mutable_linear()->add_coeffs(1);
      mandatory->mutable_linear()->add_domain(0);
      mandatory->mutable_linear()->add_domain(0);
    }

    // Customer degree-1 exo constraints.
    for (int i = 0; i < num_customers; ++i) {
      ConstraintProto* out = m.add_constraints();
      ConstraintProto* in = m.add_constraints();
      for (int j = 0; j < num_customers; ++j) {
        if (x[i][j] != -1) out->mutable_exactly_one()->add_literals(x[i][j]);
        if (x[j][i] != -1) in->mutable_exactly_one()->add_literals(x[j][i]);
      }
      for (const int d : cust_depots[i]) {
        out->mutable_exactly_one()->add_literals(x_in[i][d]);
        in->mutable_exactly_one()->add_literals(x_out[d][i]);
      }
    }

    // Per-depot vehicle conservation: sum_i x_out[d][i] == sum_i x_in[d][i],
    // bounded by [0, 2].
    for (int d = 0; d < num_depots; ++d) {
      ConstraintProto* flow = m.add_constraints();
      ConstraintProto* cap = m.add_constraints();
      for (int i = 0; i < num_customers; ++i) {
        if (x_out[d][i] == -1) continue;
        flow->mutable_linear()->add_vars(x_out[d][i]);
        flow->mutable_linear()->add_coeffs(1);
        flow->mutable_linear()->add_vars(x_in[i][d]);
        flow->mutable_linear()->add_coeffs(-1);
        cap->mutable_linear()->add_vars(x_out[d][i]);
        cap->mutable_linear()->add_coeffs(1);
      }
      flow->mutable_linear()->add_domain(0);
      flow->mutable_linear()->add_domain(0);
      cap->mutable_linear()->add_domain(0);
      cap->mutable_linear()->add_domain(2);
    }

    // Optional strict same-depot-return tracking variable per customer.
    if (enforce_same_depot) {
      std::vector<int> depot_of(num_customers);
      for (int i = 0; i < num_customers; ++i) {
        depot_of[i] = m.variables_size();
        FillDomainInProto(Domain(0, num_depots - 1), m.add_variables());
        for (const int d : cust_depots[i]) {
          for (const int lit : {x_out[d][i], x_in[i][d]}) {
            ConstraintProto* eq_d = m.add_constraints();
            eq_d->add_enforcement_literal(lit);
            eq_d->mutable_linear()->add_vars(depot_of[i]);
            eq_d->mutable_linear()->add_coeffs(1);
            eq_d->mutable_linear()->add_domain(d);
            eq_d->mutable_linear()->add_domain(d);
          }
        }
      }
      for (int i = 0; i < num_customers; ++i) {
        for (int j = 0; j < num_customers; ++j) {
          if (i == j || x[i][j] == -1) continue;
          ConstraintProto* same_d = m.add_constraints();
          same_d->add_enforcement_literal(x[i][j]);
          same_d->mutable_linear()->add_vars(depot_of[i]);
          same_d->mutable_linear()->add_vars(depot_of[j]);
          same_d->mutable_linear()->add_coeffs(1);
          same_d->mutable_linear()->add_coeffs(-1);
          same_d->mutable_linear()->add_domain(0);
          same_d->mutable_linear()->add_domain(0);
        }
      }
    }

    // Customer load MTZ (plus optional explicit start/end depot MTZ vars that
    // must be peeled by `PeelAndFindComponents`).
    const int cap = 10;
    std::vector<int> demand(num_customers);
    std::vector<int> q(num_customers);
    for (int i = 0; i < num_customers; ++i) {
      demand[i] = 2 + (i % 3);
      q[i] = m.variables_size();
      FillDomainInProto(Domain(demand[i], cap), m.add_variables());
    }
    if (with_explicit_depot_mtz) {
      for (int d = 0; d < num_depots; ++d) {
        const int u_start = m.variables_size();
        FillDomainInProto(Domain(0, 1), m.add_variables());
        const int u_end = m.variables_size();
        FillDomainInProto(Domain(1, cap + 5), m.add_variables());
        for (int i = 0; i < num_customers; ++i) {
          if (x_out[d][i] == -1) continue;
          ConstraintProto* ds = m.add_constraints();
          ds->add_enforcement_literal(x_out[d][i]);
          ds->mutable_linear()->add_vars(u_start);
          ds->mutable_linear()->add_vars(q[i]);
          ds->mutable_linear()->add_coeffs(1);
          ds->mutable_linear()->add_coeffs(-1);
          ds->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
          ds->mutable_linear()->add_domain(-1);

          ConstraintProto* de = m.add_constraints();
          de->add_enforcement_literal(x_in[i][d]);
          de->mutable_linear()->add_vars(q[i]);
          de->mutable_linear()->add_vars(u_end);
          de->mutable_linear()->add_coeffs(1);
          de->mutable_linear()->add_coeffs(-1);
          de->mutable_linear()->add_domain(std::numeric_limits<int64_t>::min());
          de->mutable_linear()->add_domain(-1);
        }
      }
    }
    for (int i = 0; i < num_customers; ++i) {
      for (int j = 0; j < num_customers; ++j) {
        if (i == j) continue;
        ConstraintProto* mtz = m.add_constraints();
        if (use_enforced_mtz) {
          mtz->add_enforcement_literal(x[i][j]);
          mtz->mutable_linear()->add_vars(q[i]);
          mtz->mutable_linear()->add_vars(q[j]);
          mtz->mutable_linear()->add_coeffs(1);
          mtz->mutable_linear()->add_coeffs(-1);
          mtz->mutable_linear()->add_domain(
              std::numeric_limits<int64_t>::min());
          mtz->mutable_linear()->add_domain(-demand[j]);
        } else {
          mtz->mutable_linear()->add_vars(q[i]);
          mtz->mutable_linear()->add_vars(q[j]);
          mtz->mutable_linear()->add_vars(x[i][j]);
          mtz->mutable_linear()->add_coeffs(1);
          mtz->mutable_linear()->add_coeffs(-1);
          mtz->mutable_linear()->add_coeffs(cap);
          mtz->mutable_linear()->add_domain(
              std::numeric_limits<int64_t>::min());
          mtz->mutable_linear()->add_domain(cap - demand[j]);
        }
      }
    }

    // Randomized routing + optional-skip costs.
    std::uniform_int_distribution<int64_t> cost_dist(5, 40);
    for (int i = 0; i < num_customers; ++i) {
      for (const int d : cust_depots[i]) {
        m.mutable_objective()->add_vars(x_out[d][i]);
        m.mutable_objective()->add_coeffs(cost_dist(rng));
        m.mutable_objective()->add_vars(x_in[i][d]);
        m.mutable_objective()->add_coeffs(cost_dist(rng));
      }
      for (int j = 0; j < num_customers; ++j) {
        if (x[i][j] == -1) continue;
        m.mutable_objective()->add_vars(x[i][j]);
        m.mutable_objective()->add_coeffs(i == j ? 25 : cost_dist(rng));
      }
    }

    ASSERT_EQ(ValidateCpModel(m), "");
    SatParameters no_probe;
    no_probe.set_cp_model_probing_level(0);
    const CpModelProto presolved = PresolveForTest(m, no_probe);
    EXPECT_EQ(CountConstraintType(presolved, ConstraintProto::kRoutes), 1)
        << "trial=" << trial;

    SatParameters no_presolve;
    no_presolve.set_cp_model_presolve(false);
    const CpSolverResponse ref_resp = SolveWithParameters(m, no_presolve);
    const CpSolverResponse probe0_resp = SolveWithParameters(m, no_probe);
    const CpSolverResponse full_resp = Solve(m);
    ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL) << "trial=" << trial;
    ASSERT_EQ(probe0_resp.status(), CpSolverStatus::OPTIMAL)
        << "trial=" << trial;
    ASSERT_EQ(full_resp.status(), CpSolverStatus::OPTIMAL) << "trial=" << trial;
    EXPECT_EQ(ref_resp.objective_value(), probe0_resp.objective_value())
        << "trial=" << trial;
    EXPECT_EQ(ref_resp.objective_value(), full_resp.objective_value())
        << "trial=" << trial;
    EXPECT_TRUE(SolutionIsFeasible(m, probe0_resp.solution()))
        << "trial=" << trial;
    EXPECT_TRUE(SolutionIsFeasible(m, full_resp.solution()))
        << "trial=" << trial;
  }
}

TEST(DetectRoutesConstraintsTest, MergedDepotLiteralBecomesSelfLoop) {
  // Lemma 1 self-loop rule: customer 3 uses the same literal s3 for its depot
  // arcs 0 -> 3 and 3 -> 0 (as if presolve merged them). s3 is in both degree
  // groups of customer 3, so it becomes the self-loop (3, 3): if s3 = 1,
  // customer 3 has no other true arc, which `routes` accepts.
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
      name: "d10"
      domain: [ 0, 1 ]
    }
    variables {
      name: "d20"
      domain: [ 0, 1 ]
    }
    variables {
      name: "s3"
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
    constraints { exactly_one { literals: [ 0, 1, 8 ] } }
    constraints { exactly_one { literals: [ 2, 3, 9 ] } }
    constraints { exactly_one { literals: [ 4, 5, 10 ] } }
    constraints { exactly_one { literals: [ 2, 4, 6 ] } }
    constraints { exactly_one { literals: [ 0, 5, 7 ] } }
    constraints { exactly_one { literals: [ 1, 3, 10 ] } }
    constraints {
      linear {
        vars: [ 11, 12, 0 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 11, 13, 1 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 12, 11, 2 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 12, 13, 3 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 13, 11, 4 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    constraints {
      linear {
        vars: [ 13, 12, 5 ]
        coeffs: [ 1, -1, 10 ]
        domain: [ -1000, 9 ]
      }
    }
    objective {
      vars: [ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10 ]
      coeffs: [ 1, 2, 3, 1, 2, 1, 10, 10, 10, 10, 15 ]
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

  SatParameters no_presolve;
  no_presolve.set_cp_model_presolve(false);
  const CpSolverResponse ref_resp =
      SolveWithParameters(initial_model, no_presolve);
  const CpSolverResponse resp = Solve(initial_model);
  ASSERT_EQ(ref_resp.status(), CpSolverStatus::OPTIMAL);
  ASSERT_EQ(resp.status(), CpSolverStatus::OPTIMAL);
  EXPECT_EQ(ref_resp.objective_value(), resp.objective_value());
  EXPECT_TRUE(SolutionIsFeasible(initial_model, resp.solution()));
}

TEST(DetectRoutesConstraintsTest, PositionalSearchAdvancesDeterministicTime) {
  // Cyclic 4x4 positional matrix (Example 4 of the header). The grid search
  // accounts its work as deterministic time.
  CpModelProto cp_model;
  const int n = 4;
  std::vector<std::vector<int>> z(n, std::vector<int>(n));
  for (int i = 0; i < n; ++i) {
    for (int t = 0; t < n; ++t) {
      z[i][t] = cp_model.variables_size();
      FillDomainInProto(Domain(0, 1), cp_model.add_variables());
    }
  }
  for (int i = 0; i < n; ++i) {
    ConstraintProto* row = cp_model.add_constraints();
    ConstraintProto* col = cp_model.add_constraints();
    for (int t = 0; t < n; ++t) {
      row->mutable_exactly_one()->add_literals(z[i][t]);
      col->mutable_at_most_one()->add_literals(z[t][i]);
    }
  }
  std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      x[i][j] = cp_model.variables_size();
      FillDomainInProto(Domain(0, 1), cp_model.add_variables());
      for (int t = 0; t < n; ++t) {
        ConstraintProto* cl = cp_model.add_constraints();
        cl->mutable_bool_or()->add_literals(NegatedRef(z[i][t]));
        cl->mutable_bool_or()->add_literals(NegatedRef(z[j][(t + 1) % n]));
        cl->mutable_bool_or()->add_literals(x[i][j]);
      }
    }
  }
  for (int i = 0; i < n; ++i) {
    ConstraintProto* out_amo = cp_model.add_constraints();
    ConstraintProto* in_amo = cp_model.add_constraints();
    for (int j = 0; j < n; ++j) {
      if (i == j) continue;
      out_amo->mutable_at_most_one()->add_literals(x[i][j]);
      in_amo->mutable_at_most_one()->add_literals(x[j][i]);
    }
  }
  ASSERT_EQ(ValidateCpModel(cp_model), "");

  CpModelProto mapping_model;
  Model model;
  PresolveContext context(&model, &cp_model, &mapping_model);
  SolverLogger logger;
  TimeLimit time_limit;
  ASSERT_EQ(context.InitializeNewDomains(), kOk);
  ASSERT_EQ(context.CanonicalizeConstraintsLazily(), kOk);
  const double dtime_before = time_limit.GetElapsedDeterministicTime();
  ASSERT_EQ(DetectRoutesConstraints(&context, &logger, &time_limit), kOk);
  EXPECT_GT(time_limit.GetElapsedDeterministicTime(), dtime_before);
  EXPECT_EQ(context.ConstraintsOfType(ConstraintProto::kCircuit).size(), 1);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
