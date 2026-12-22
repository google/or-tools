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

// Differential (on/off) adversarial testing of `convert_encoded_constraints`.
//
// Each test builds small random models mixing the MIP encodings recognized by
// the passes in this directory, then applies adversarial perturbations that
// must either be recognized soundly or rejected: literals shared by several
// rows, negated literals, big-M constants that are too small to be implied,
// zero durations, missing or extra rows, duplicated constraints, fixed
// variables, enforcement literals and structures sharing variables. The
// optimum (or infeasibility) must not depend on whether the conversion runs.

#include <algorithm>
#include <bit>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "absl/flags/flag.h"
#include "absl/log/log.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "gtest/gtest.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_checker.h"
#include "ortools/sat/cp_model_solver.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"

ABSL_FLAG(int, differential_num_seeds, 12,
          "Number of seeds per family combination in the deterministic sweep.");
ABSL_FLAG(
    int, differential_max_families, 2,
    "Maximum number of mixed encoding families in the deterministic sweep.");

namespace operations_research {
namespace sat {
namespace {

class ModelBuilder {
 public:
  explicit ModelBuilder(uint64_t seed) : rng_(seed) {}

  int Rand(int lo, int hi) {  // Inclusive.
    return std::uniform_int_distribution<int>(lo, hi)(rng_);
  }
  bool Coin(int percent) { return Rand(0, 99) < percent; }

  int NewVar(int64_t lb, int64_t ub) {
    const int v = model_.variables_size();
    FillDomainInProto(Domain(lb, ub), model_.add_variables());
    return v;
  }
  int NewBool() { return NewVar(0, 1); }
  // Returns a literal, negated with probability `neg_percent`.
  int NewLiteral(int neg_percent) {
    const int b = NewBool();
    return Coin(neg_percent) ? NegatedRef(b) : b;
  }

  // Adds `[enf] => lb <= sum coeffs * vars <= ub`, where negative refs in
  // `vars` are interpreted as `1 - var` (rewritten into canonical form).
  void AddLinear(std::vector<int> enf, std::vector<int> refs,
                 std::vector<int64_t> coeffs, int64_t lb, int64_t ub) {
    ConstraintProto* ct = model_.add_constraints();
    for (const int e : enf) ct->add_enforcement_literal(e);
    LinearConstraintProto* lin = ct->mutable_linear();
    int64_t offset = 0;
    for (int i = 0; i < refs.size(); ++i) {
      if (RefIsPositive(refs[i])) {
        lin->add_vars(refs[i]);
        lin->add_coeffs(coeffs[i]);
      } else {
        lin->add_vars(PositiveRef(refs[i]));
        lin->add_coeffs(-coeffs[i]);
        offset += coeffs[i];
      }
    }
    lin->add_domain(lb == kint64min ? lb : lb - offset);
    lin->add_domain(ub == kint64max ? ub : ub - offset);
  }
  void AddExactlyOne(const std::vector<int>& lits) {
    ConstraintProto* ct = model_.add_constraints();
    for (const int l : lits) ct->mutable_exactly_one()->add_literals(l);
  }
  void AddAtMostOne(const std::vector<int>& lits) {
    ConstraintProto* ct = model_.add_constraints();
    for (const int l : lits) ct->mutable_at_most_one()->add_literals(l);
  }
  void AddBoolOr(const std::vector<int>& lits) {
    ConstraintProto* ct = model_.add_constraints();
    for (const int l : lits) ct->mutable_bool_or()->add_literals(l);
  }
  void AddObjectiveTerm(int var, int64_t coeff) {
    model_.mutable_objective()->add_vars(var);
    model_.mutable_objective()->add_coeffs(coeff);
  }
  // Randomly duplicates a constraint (a duplicated encoding row must not be
  // removed twice nor break the recognition).
  void MaybeDuplicateLastConstraint(int percent) {
    if (model_.constraints_size() == 0 || !Coin(percent)) return;
    *model_.add_constraints() =
        model_.constraints(model_.constraints_size() - 1);
  }

  CpModelProto& model() { return model_; }

 private:
  std::mt19937_64 rng_;
  CpModelProto model_;
};

// Value rows `P_i = sum_k v_{i,k} * x_{e(i),k}` channeled by `exactly_one`
// rows `e(i)`, sometimes SHARED by several `P_i`, with random column
// `at_most_one` (the assignment-matrix `all_diff` encoding).
void AddValueChannelRows(ModelBuilder* b) {
  const int num_exos = b->Rand(3, 5);
  const int num_vals = b->Rand(2, 4);
  std::vector<std::vector<int>> exos(num_exos);
  for (int e = 0; e < num_exos; ++e) {
    for (int k = 0; k < num_vals; ++k) exos[e].push_back(b->NewLiteral(15));
    b->AddExactlyOne(exos[e]);
  }
  const int num_rows = b->Rand(3, 6);
  std::vector<int> p_vars;
  for (int i = 0; i < num_rows; ++i) {
    // Mostly one `exactly_one` per row; sometimes a shared one (adversarial).
    const int e = b->Coin(25) ? b->Rand(0, num_exos - 1) : i % num_exos;
    const int p = b->NewVar(-2, 12);
    p_vars.push_back(p);
    std::vector<int> refs = {p};
    const int64_t alpha = b->Coin(20) ? -1 : (b->Coin(20) ? 2 : 1);
    std::vector<int64_t> coeffs = {-alpha};
    for (int k = 0; k < num_vals; ++k) {
      refs.push_back(exos[e][k]);
      coeffs.push_back(alpha * (b->Coin(92) ? k + 1 : b->Rand(0, num_vals)));
    }
    b->AddLinear({}, refs, coeffs, 0, 0);
    b->MaybeDuplicateLastConstraint(10);
    b->AddObjectiveTerm(p, b->Rand(-2, 3));
  }
  // Column at_most_one over random literal subsets of the same value index.
  for (int k = 0; k < num_vals; ++k) {
    if (!b->Coin(90)) continue;
    std::vector<int> col;
    for (int e = 0; e < num_exos; ++e) {
      if (b->Coin(95)) col.push_back(exos[e][k]);
    }
    if (col.size() >= 2) b->AddAtMostOne(col);
  }
}

// Disjunctions between tasks `s_i + d_i <= s_j \/ s_j + d_j <= s_i`, encoded
// as 1-bool big-M, enforced 2-sided, or 2-bool + clause, with adversarial
// constants (too small big-M, zero durations, optional tasks).
std::vector<int> AddDisjunctiveTasks(ModelBuilder* b, int horizon) {
  const int n = b->Rand(3, 5);
  std::vector<int> s(n), d(n), presence(n, -1);
  for (int i = 0; i < n; ++i) {
    s[i] = b->NewVar(0, horizon);
    d[i] = b->Coin(15) ? 0 : b->Rand(1, 3);
    if (b->Coin(15)) presence[i] = b->NewBool();
    b->AddObjectiveTerm(s[i], b->Rand(1, 3));
  }
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      if (b->Coin(10)) continue;  // Missing pair.
      std::vector<int> enf;
      if (presence[i] >= 0) enf.push_back(presence[i]);
      if (presence[j] >= 0) enf.push_back(presence[j]);
      const int big_m = b->Coin(15) ? b->Rand(1, horizon) : horizon + 4;
      switch (b->Rand(0, 2)) {
        case 0: {  // 1-bool big-M.
          const int x = b->NewLiteral(20);
          // s_i + d_i <= s_j + M * (1 - x).
          b->AddLinear(enf, {s[i], s[j], x}, {1, -1, big_m}, kint64min,
                       big_m - d[i]);
          // s_j + d_j <= s_i + M * x.
          b->AddLinear(enf, {s[j], s[i], x}, {1, -1, -big_m}, kint64min, -d[j]);
          break;
        }
        case 1: {  // Enforced 2-sided with one literal.
          const int x = b->NewLiteral(20);
          std::vector<int> e1 = enf, e2 = enf;
          e1.push_back(x);
          e2.push_back(NegatedRef(x));
          b->AddLinear(e1, {s[i], s[j]}, {1, -1}, kint64min, -d[i]);
          if (!b->Coin(10)) {
            b->AddLinear(e2, {s[j], s[i]}, {1, -1}, kint64min, -d[j]);
          }
          break;
        }
        default: {  // 2-bool + clause (sometimes + at_most_one).
          const int x = b->NewLiteral(20);
          const int y = b->NewLiteral(20);
          std::vector<int> e1 = enf, e2 = enf;
          e1.push_back(x);
          e2.push_back(y);
          b->AddLinear(e1, {s[i], s[j]}, {1, -1}, kint64min, -d[i]);
          b->AddLinear(e2, {s[j], s[i]}, {1, -1}, kint64min, -d[j]);
          if (!b->Coin(10)) {
            std::vector<int> clause = {x, y};
            for (const int e : enf) clause.push_back(NegatedRef(e));
            b->AddBoolOr(clause);
          }
          if (b->Coin(30)) b->AddAtMostOne({x, y});
          break;
        }
      }
      b->MaybeDuplicateLastConstraint(5);
    }
  }
  return s;
}

// Small MTZ VRP/TSP: arcs `x_{i,j}`, degree `exactly_one`s, MTZ ranks.
void AddMtzRoutes(ModelBuilder* b) {
  const int n = b->Rand(3, 5);  // Nodes 0..n-1, 0 is the depot.
  std::vector<std::vector<int>> x(n, std::vector<int>(n, -1));
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      if (i == j || b->Coin(5)) continue;
      x[i][j] = b->NewBool();
      b->AddObjectiveTerm(x[i][j], b->Rand(1, 9));
    }
  }
  const bool multi_vehicle = b->Coin(40);
  for (int i = 1; i < n; ++i) {
    std::vector<int> out, in;
    for (int j = 0; j < n; ++j) {
      if (x[i][j] >= 0) out.push_back(x[i][j]);
      if (x[j][i] >= 0) in.push_back(x[j][i]);
    }
    if (!b->Coin(5)) b->AddExactlyOne(out);
    if (b->Coin(20)) {
      b->AddAtMostOne(in);
    } else {
      b->AddExactlyOne(in);
    }
  }
  std::vector<int> depot_out, depot_in;
  for (int j = 1; j < n; ++j) {
    if (x[0][j] >= 0) depot_out.push_back(x[0][j]);
    if (x[j][0] >= 0) depot_in.push_back(x[j][0]);
  }
  if (!multi_vehicle) {
    b->AddExactlyOne(depot_out);
    b->AddExactlyOne(depot_in);
  } else {
    std::vector<int64_t> ones_out(depot_out.size(), 1);
    std::vector<int64_t> ones_in(depot_in.size(), 1);
    b->AddLinear({}, depot_out, ones_out, 1, 2);
    b->AddLinear({}, depot_in, ones_in, 1, 2);
  }
  std::vector<int> u(n, -1);
  for (int i = 1; i < n; ++i) u[i] = b->NewVar(1, n - 1);
  for (int i = 1; i < n; ++i) {
    for (int j = 1; j < n; ++j) {
      if (i == j || x[i][j] < 0) continue;
      const int big_m = b->Coin(10) ? b->Rand(1, n - 2) : n;
      if (b->Coin(30)) {
        b->AddLinear({x[i][j]}, {u[i], u[j]}, {1, -1}, kint64min, -1);
      } else {
        // u_i - u_j + M x_ij <= M - 1.
        b->AddLinear({}, {u[i], u[j], x[i][j]}, {1, -1, big_m}, kint64min,
                     big_m - 1);
      }
    }
  }
}

// Time-indexed tasks: `exactly_one_t y_{i,t}`, `s_i = sum t * y_{i,t}`, and
// pulse capacity rows `sum_{i, t - d_i < t' <= t} q_i * y_{i,t'} <= C`.
void AddTimeIndexed(ModelBuilder* b) {
  const int n = b->Rand(2, 4);
  const int horizon = b->Rand(3, 6);
  const int capacity = b->Rand(1, 3);
  std::vector<std::vector<int>> y(n);
  std::vector<int> d(n), q(n);
  for (int i = 0; i < n; ++i) {
    d[i] = b->Coin(10) ? 0 : b->Rand(1, 2);
    q[i] = b->Rand(1, capacity + (b->Coin(10) ? 1 : 0));
    for (int t = 0; t < horizon; ++t) y[i].push_back(b->NewBool());
    b->AddExactlyOne(y[i]);
    const int s = b->NewVar(0, horizon - 1);
    std::vector<int> refs = {s};
    std::vector<int64_t> coeffs = {-1};
    for (int t = 0; t < horizon; ++t) {
      refs.push_back(y[i][t]);
      coeffs.push_back(t);
    }
    b->AddLinear({}, refs, coeffs, 0, 0);
    b->AddObjectiveTerm(s, b->Rand(1, 3));
  }
  for (int t = 0; t < horizon; ++t) {
    if (b->Coin(3)) continue;  // Missing pulse row.
    std::vector<int> refs;
    std::vector<int64_t> coeffs;
    for (int i = 0; i < n; ++i) {
      for (int tp = std::max(0, t - d[i] + 1); tp <= t; ++tp) {
        refs.push_back(y[i][tp]);
        coeffs.push_back(q[i]);
      }
    }
    if (refs.size() >= 2) b->AddLinear({}, refs, coeffs, kint64min, capacity);
  }
}

// 2D boxes with 4-bool clause disjunctions (sometimes missing a direction).
void AddBoxes(ModelBuilder* b) {
  const int n = b->Rand(3, 4);
  const int side = b->Rand(3, 6);
  std::vector<int> x(n), y(n), w(n), h(n);
  for (int i = 0; i < n; ++i) {
    w[i] = b->Rand(1, 3);
    h[i] = b->Rand(1, 3);
    x[i] = b->NewVar(0, std::max(0, side - w[i]));
    y[i] = b->NewVar(0, std::max(0, side - h[i]));
    b->AddObjectiveTerm(x[i], 1);
    b->AddObjectiveTerm(y[i], b->Rand(1, 2));
  }
  for (int i = 0; i < n; ++i) {
    for (int j = i + 1; j < n; ++j) {
      std::vector<int> lits;
      const int dirs = b->Coin(10) ? 3 : 4;
      for (int k = 0; k < dirs; ++k) {
        const int l = b->NewLiteral(10);
        lits.push_back(l);
        switch (k) {
          case 0:
            b->AddLinear({l}, {x[i], x[j]}, {1, -1}, kint64min, -w[i]);
            break;
          case 1:
            b->AddLinear({l}, {x[j], x[i]}, {1, -1}, kint64min, -w[j]);
            break;
          case 2:
            b->AddLinear({l}, {y[i], y[j]}, {1, -1}, kint64min, -h[i]);
            break;
          default:
            b->AddLinear({l}, {y[j], y[i]}, {1, -1}, kint64min, -h[j]);
            break;
        }
      }
      b->AddBoolOr(lits);
    }
  }
}

// Dyer-Wolsey / Potts linear ordering: `S_a = sum_b d_b * delta_{b,a}` with
// tournament literals `delta_{a,b} = ~delta_{b,a}` and transitivity clauses,
// plus adversarial extra terms, inconsistent durations, missing clauses and
// weaker existing `no_overlap`s.
void AddLinearOrdering(ModelBuilder* b) {
  const int n = b->Rand(3, 4);
  std::vector<int> d(n);
  int total = 0;
  for (int a = 0; a < n; ++a) {
    d[a] = b->Rand(1, 3);
    total += d[a];
  }
  std::vector<int> s(n);
  for (int a = 0; a < n; ++a) {
    // Random (possibly tight) start windows and objective signs so that an
    // over-strong conversion changes the optimum or the feasibility.
    const int lo = b->Coin(30) ? b->Rand(0, total) : 0;
    const int hi = b->Coin(30) ? b->Rand(lo, total + 1) : total + 1;
    s[a] = b->NewVar(lo, hi);
    b->AddObjectiveTerm(s[a], b->Rand(-3, 3));
  }
  // before[a][b] is the literal "a before b".
  std::vector<std::vector<int>> before(n, std::vector<int>(n, -1));
  for (int a = 0; a < n; ++a) {
    for (int c = a + 1; c < n; ++c) {
      before[a][c] = b->NewBool();
      before[c][a] = NegatedRef(before[a][c]);
    }
  }
  for (int a = 0; a < n; ++a) {
    std::vector<int> refs = {s[a]};
    std::vector<int64_t> coeffs = {1};
    for (int c = 0; c < n; ++c) {
      if (c == a) continue;
      refs.push_back(before[c][a]);
      coeffs.push_back(-(b->Coin(3) ? d[c] + 1 : d[c]));
    }
    if (b->Coin(10)) {  // Extra Boolean term.
      refs.push_back(b->NewBool());
      coeffs.push_back(-b->Rand(1, 3));
    }
    b->AddLinear({}, refs, coeffs, 0, 0);
  }
  for (int a = 0; a < n; ++a) {
    for (int c = 0; c < n; ++c) {
      for (int e = 0; e < n; ++e) {
        if (a == c || c == e || a == e || b->Coin(1)) continue;
        b->AddBoolOr(
            {NegatedRef(before[a][c]), NegatedRef(before[c][e]), before[a][e]});
      }
    }
  }
  if (b->Coin(20)) {  // Weaker existing no_overlap (unit sizes).
    CpModelProto& m = b->model();
    std::vector<int> intervals;
    for (int a = 0; a < n; ++a) {
      intervals.push_back(m.constraints_size());
      IntervalConstraintProto* iv = m.add_constraints()->mutable_interval();
      iv->mutable_start()->add_vars(s[a]);
      iv->mutable_start()->add_coeffs(1);
      iv->mutable_size()->set_offset(1);
      iv->mutable_end()->add_vars(s[a]);
      iv->mutable_end()->add_coeffs(1);
      iv->mutable_end()->set_offset(1);
    }
    NoOverlapConstraintProto* no_overlap =
        m.add_constraints()->mutable_no_overlap();
    for (const int i : intervals) no_overlap->add_intervals(i);
  }
}

CpModelProto BuildAdversarialModel(uint64_t seed, int family_mask) {
  ModelBuilder b(seed);
  std::vector<int> starts;
  if (family_mask & 1) AddValueChannelRows(&b);
  if (family_mask & 2) starts = AddDisjunctiveTasks(&b, /*horizon=*/12);
  if (family_mask & 4) AddMtzRoutes(&b);
  if (family_mask & 8) AddTimeIndexed(&b);
  if (family_mask & 16) AddBoxes(&b);
  if (family_mask & 32) AddLinearOrdering(&b);
  // Structures sharing variables: tie some task starts to fresh value rows.
  if ((family_mask & 2) && b.Coin(30) && starts.size() >= 2) {
    b.AddLinear({}, {starts[0], starts[1]}, {1, -1}, -6, 6);
  }
  // Randomly fix one variable.
  if (b.Coin(20) && b.model().variables_size() > 0) {
    const int v = b.Rand(0, b.model().variables_size() - 1);
    const Domain dom = ReadDomainFromProto(b.model().variables(v));
    const int64_t value = b.Coin(50) ? dom.Min() : dom.Max();
    FillDomainInProto(Domain(value), b.model().mutable_variables(v));
  }
  return b.model();
}

void ExpectConversionIsSound(const CpModelProto& model,
                             const std::string& label) {
  ASSERT_EQ(ValidateCpModel(model), "") << label;
  SatParameters on;
  on.set_num_workers(1);
  on.set_max_time_in_seconds(20.0);
  on.set_convert_encoded_constraints(true);
  SatParameters off = on;
  off.set_convert_encoded_constraints(false);
  SatParameters no_presolve = off;
  no_presolve.set_cp_model_presolve(false);

  const CpSolverResponse r_on = SolveWithParameters(model, on);
  const CpSolverResponse r_off = SolveWithParameters(model, off);
  const CpSolverResponse r_ref = SolveWithParameters(model, no_presolve);
  ASSERT_TRUE(r_ref.status() == CpSolverStatus::OPTIMAL ||
              r_ref.status() == CpSolverStatus::INFEASIBLE)
      << label;
  EXPECT_EQ(r_on.status(), r_ref.status()) << label;
  EXPECT_EQ(r_off.status(), r_ref.status()) << label;
  if (r_ref.status() == CpSolverStatus::OPTIMAL &&
      r_on.status() == CpSolverStatus::OPTIMAL) {
    EXPECT_NEAR(r_on.objective_value(), r_ref.objective_value(), 1e-6) << label;
    EXPECT_TRUE(SolutionIsFeasible(model, r_on.solution())) << label;
  }
}

constexpr int kAllFamilies = 63;

// Deterministic sweep: every family alone and all pairs (by default), a few
// seeds each. Use the flags above for long adversarial runs.
TEST(ConstraintEncodingsDifferentialTest, DeterministicFamilySweep) {
  const int num_seeds = absl::GetFlag(FLAGS_differential_num_seeds);
  const int max_families = absl::GetFlag(FLAGS_differential_max_families);
  for (int mask = 1; mask <= kAllFamilies; ++mask) {
    if (std::popcount(static_cast<unsigned int>(mask)) > max_families) continue;
    for (uint64_t seed = 1; seed <= num_seeds; ++seed) {
      ExpectConversionIsSound(BuildAdversarialModel(seed, mask),
                              absl::StrCat("mask=", mask, " seed=", seed));
      if (::testing::Test::HasFailure()) return;
    }
  }
}

// Returns the number of conversion rules (`... detected from ...` or
// `... removed redundant ...` of the encoding passes) applied by the solver
// presolve (going through the same model copy as a real solve).
int NumConversionRulesApplied(const CpModelProto& model_proto) {
  Model model;
  SatParameters params;
  params.set_num_workers(1);
  params.set_stop_after_presolve(true);
  params.set_log_search_progress(true);
  params.set_log_to_stdout(false);
  model.Add(NewSatParameters(params));
  int num_applied = 0;
  model.GetOrCreate<SolverLogger>()->AddInfoLoggingCallback(
      [&num_applied](absl::string_view line) {
        const bool is_encoding_rule = absl::StrContains(line, "'routes:") ||
                                      absl::StrContains(line, "'circuit:") ||
                                      absl::StrContains(line, "'no_overlap") ||
                                      absl::StrContains(line, "'all_diff:") ||
                                      absl::StrContains(line, "'cumulative:");
        if (is_encoding_rule &&
            (absl::StrContains(line, "detected from") ||
             absl::StrContains(line, "removed redundant"))) {
          ++num_applied;
        }
      });
  SolveCpModel(model_proto, &model);
  return num_applied;
}

// Guards against vacuous fuzzing: every family must actually trigger the
// conversion on a good fraction of the generated models.
TEST(ConstraintEncodingsDifferentialTest, GeneratorsTriggerConversions) {
  constexpr int kNumSeeds = 40;
  for (int family = 0; family < 6; ++family) {
    int num_triggered = 0;
    for (uint64_t seed = 1; seed <= kNumSeeds; ++seed) {
      if (NumConversionRulesApplied(BuildAdversarialModel(seed, 1 << family)) >
          0) {
        ++num_triggered;
      }
    }
    LOG(INFO) << "family=" << family << " triggered=" << num_triggered << "/"
              << kNumSeeds;
    // Adversarial perturbations make some models non-recognizable on purpose.
    EXPECT_GE(num_triggered, kNumSeeds / 5) << "family=" << family;
  }
}

// Returns the number of feasible solutions of the satisfaction version of
// `model` (or -1 if the enumeration did not finish).
int64_t CountSolutions(CpModelProto model, bool convert) {
  model.clear_objective();
  Model sat_model;
  SatParameters params;
  params.set_num_workers(1);
  params.set_enumerate_all_solutions(true);
  params.set_max_time_in_seconds(5.0);
  params.set_convert_encoded_constraints(convert);
  sat_model.Add(NewSatParameters(params));
  int64_t num_solutions = 0;
  sat_model.Add(NewFeasibleSolutionObserver(
      [&num_solutions](const CpSolverResponse&) { ++num_solutions; }));
  const CpSolverResponse response = SolveCpModel(model, &sat_model);
  if (response.status() != CpSolverStatus::OPTIMAL &&
      response.status() != CpSolverStatus::INFEASIBLE) {
    return -1;
  }
  return num_solutions;
}

// With `enumerate_all_solutions` presolve must keep every feasible solution:
// the conversion may add implied constraints but never cut a solution.
TEST(ConstraintEncodingsDifferentialTest, SameNumberOfSolutions) {
  int num_compared = 0;
  for (int family = 0; family < 6; ++family) {
    for (uint64_t seed = 1; seed <= 6; ++seed) {
      const CpModelProto model = BuildAdversarialModel(seed, 1 << family);
      const int64_t off = CountSolutions(model, /*convert=*/false);
      if (off < 0 || off > 3000) continue;
      const int64_t on = CountSolutions(model, /*convert=*/true);
      EXPECT_EQ(on, off) << "family=" << family << " seed=" << seed;
      ++num_compared;
    }
  }
  EXPECT_GE(num_compared, 10);
}

}  // namespace
}  // namespace sat
}  // namespace operations_research
