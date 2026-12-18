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

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <queue>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/presolve/cp_constraint_presolve.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/logging.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

namespace {

// A Boolean cardinality row: `lb <= sum_{lit in lits} lit <= ub`.
struct SetCandidateRow {
  std::vector<int> lits;  // Sorted, distinct literals.
  int64_t lb = 0;
  int64_t ub = 0;
  int source_ct = -1;
};

// A cardinality constraint over literals `r_0, ..., r_{V-1}` that may represent
// the element-wise intersection of two candidate rows.
struct SetCandidateIntersection {
  int ct_index = -1;
  std::vector<int> lits;  // Distinct literals (not necessarily sorted).
  int64_t lb = 0;
  int64_t ub = 0;
};

// Pairwise intersection constraint between `row_i` and `row_j` (`row_i <
// row_j`) with column bijection `match_i_to_j` and intersection cardinality in
// [lb, ub].
struct SetIntersectionEdge {
  std::vector<int> match_i_to_j;  // Maps index in row_i to index in row_j.
  int64_t lb = 0;
  int64_t ub = kint64max;
};

// Output of scanning linear constraints for Boolean cardinality rows.
struct ScannedRows {
  std::vector<SetCandidateRow> rows;
  std::vector<SetCandidateIntersection> linear_intersections;
  absl::flat_hash_map<std::vector<int>, int> lits_to_row_index;
};

// Implication tables extracted from `bool_and`, small `bool_or`, and AMO/EXO
// constraints for building the intersection graph and column implication
// chains.
struct IntersectionImplications {
  // Maps `r` -> pairs `(a, b)` such that `a ∧ b => r` (up to 4 pairs per `r`).
  absl::flat_hash_map<int, std::vector<std::pair<int, int>>> upward_conjunction;
  // Maps `r` -> literals `x` such that `r => x`.
  absl::flat_hash_map<int, absl::flat_hash_set<int>> downward_implications;
  // Maps row literal `p` -> row literals `q` such that `p => q`.
  absl::flat_hash_map<int, std::vector<int>> row_lit_implies;
};

// Binary-searches `lit` in `row.lits` (sorted); returns its index or -1.
int IndexInSortedRow(const SetCandidateRow& row, int lit) {
  const auto it = std::lower_bound(row.lits.begin(), row.lits.end(), lit);
  if (it != row.lits.end() && *it == lit) {
    return it - row.lits.begin();
  }
  return -1;
}

// -----------------------------------------------------------------------------
// Step 1: Scan Boolean cardinality rows & falsify violating `bool_and` literals
//
// State entering Step 1: raw CP-SAT constraints (linear, bool_and, bool_or,
// at_most_one, exactly_one) after model expansion and ConvertToBoolAnd().
// State leaving Step 1:
//   - Every candidate set X_i (and its complement U \ X_i) is extracted with
//     sorted literals and bounds [lb_i, ub_i].
//   - Example 1 is already resolved here (enf fixed to false).
//   - For Examples 2-6, we now have the set definitions X_1, ..., X_m, e.g.:
//     * Example 2:  4 rows of V = 4 literals with [3, 4] (+ complements [0,
//     1]).
//     * Example 3a: 10 rows of V = 5 literals with [3, 5].
//     * Example 3b: 7 rows of V = 11 literals with [3, 3].
//     * Example 4b: 8 rows of V = 11 literals with [3, 3].
//     * Example 5:  7 rows of V = 7 literals with [3, 7].
// -----------------------------------------------------------------------------

// Inserts `row_lits` with bounds `[r_lb, r_ub]` into `scanned`, tightening
// bounds if the same literal set was already seen. Returns false on UNSAT.
bool AddOrTightenCandidateRow(std::vector<int> row_lits, int64_t r_lb,
                              int64_t r_ub, int source_ct,
                              PresolveContext* context, ScannedRows* scanned) {
  const int num_lits = row_lits.size();
  if (r_lb <= 0 && r_ub >= num_lits) return true;
  std::sort(row_lits.begin(), row_lits.end());
  if (std::adjacent_find(row_lits.begin(), row_lits.end()) != row_lits.end()) {
    return true;
  }
  const auto [it, inserted] =
      scanned->lits_to_row_index.insert({row_lits, scanned->rows.size()});
  if (inserted) {
    scanned->rows.push_back({std::move(row_lits), r_lb, r_ub, source_ct});
    return true;
  }
  SetCandidateRow& row = scanned->rows[it->second];
  if (r_lb > row.lb) row.lb = r_lb;
  if (r_ub < row.ub) {
    row.ub = r_ub;
    row.source_ct = source_ct;
  }
  if (row.lb > row.ub) {
    (void)context->NotifyUnsat(
        "set_intersection: conflicting row cardinality bounds");
    return false;
  }
  return true;
}

// Scans all unenforced linear constraints of the form
// `sum_k (±1) * x_k (+ (±1) * card_var) in rhs` where each `x_k` is Boolean,
// normalizing `-x_k` to `(1 - ~x_k)`. Populates both the set X_i and its
// complement U \ X_i in `scanned`, and also records `linear_intersections`
// (linear cardinality bounds such as `sum_v r_v <= 2` in Example 3a).
// Returns `kUnsat` if conflicting bounds are found for the same literal set.
FeasibilityStatus ScanBooleanCardinalityRows(PresolveContext* context,
                                             ScannedRows* scanned) {
  const int num_constraints = context->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kLinear) continue;
    if (!ct.enforcement_literal().empty()) continue;
    const int num_terms = ct.linear().vars_size();
    if (num_terms < 2) continue;

    const Domain rhs = ReadDomainFromProto(ct.linear());
    if (rhs.IsEmpty()) continue;

    // ValidateCpModel() and CanonicalizeLinear() guarantee that every linear
    // constraint's variable domains and partial sums lie in
    // [-kint64max / 2, kint64max / 2], so accumulating `neg_offset` and
    // negating `DomainOf(card_var)` cannot overflow `int64_t`.
    DCHECK(!context->PossibleIntegerOverflow(ct.linear().vars(),
                                             ct.linear().coeffs()));

    std::vector<int> tmp_lits;
    tmp_lits.reserve(num_terms);
    int card_var = -1;
    int64_t card_coeff = 0;
    int64_t neg_offset = 0;
    int prev_var = -1;
    bool strictly_increasing_vars = true;
    bool ok = true;
    for (int i = 0; i < num_terms; ++i) {
      const int var = ct.linear().vars(i);
      const int64_t coeff = ct.linear().coeffs(i);
      if (!RefIsPositive(var) || (coeff != 1 && coeff != -1)) {
        ok = false;
        break;
      }
      if (var <= prev_var) strictly_increasing_vars = false;
      prev_var = var;
      if (context->IsFixed(var)) {
        const int64_t fixed_val = context->FixedValue(var);
        neg_offset += (coeff == 1) ? -fixed_val : fixed_val;
        continue;
      }
      if (!context->CanBeUsedAsLiteral(var)) {
        if (card_var != -1) {
          ok = false;
          break;
        }
        card_var = var;
        card_coeff = coeff;
        continue;
      }
      if (coeff == 1) {
        tmp_lits.push_back(var);
      } else {
        tmp_lits.push_back(NegatedRef(var));
        ++neg_offset;
      }
    }
    const int num_lits = tmp_lits.size();
    if (!ok || num_lits < 2) {
      continue;
    }
    if (!strictly_increasing_vars) {
      std::vector<int> used_vars;
      used_vars.reserve(num_lits + (card_var != -1 ? 1 : 0));
      if (card_var != -1) used_vars.push_back(card_var);
      for (const int lit : tmp_lits) used_vars.push_back(PositiveRef(lit));
      std::sort(used_vars.begin(), used_vars.end());
      if (std::adjacent_find(used_vars.begin(), used_vars.end()) !=
          used_vars.end()) {
        continue;
      }
    }

    Domain sum_domain = rhs;
    if (card_var != -1) {
      sum_domain = sum_domain.AdditionWith(
          context->DomainOf(card_var).MultiplicationBy(-card_coeff));
    }
    sum_domain = sum_domain.AdditionWith(Domain(neg_offset))
                     .IntersectionWith(Domain(0, num_lits));
    if (sum_domain.IsEmpty()) continue;
    const int64_t lb = sum_domain.Min();
    const int64_t ub = sum_domain.Max();

    std::vector<int> comp_lits;
    comp_lits.reserve(num_lits);
    for (const int lit : tmp_lits) comp_lits.push_back(NegatedRef(lit));

    if (lb > 0 || ub < num_lits || card_var != -1) {
      scanned->linear_intersections.push_back({c, tmp_lits, lb, ub});
    }
    if (num_lits - ub > 0 || num_lits - lb < num_lits || card_var != -1) {
      scanned->linear_intersections.push_back(
          {c, comp_lits, num_lits - ub, num_lits - lb});
    }
    if (!AddOrTightenCandidateRow(std::move(tmp_lits), lb, ub, c, context,
                                  scanned)) {
      return kUnsat;
    }
    if (!AddOrTightenCandidateRow(std::move(comp_lits), num_lits - ub,
                                  num_lits - lb, c, context, scanned)) {
      return kUnsat;
    }
  }
  return kOk;
}

// Applies Lemma 1: falsifies `enf` of any single-enforcement `bool_and`
// (`enf => l_1 ∧ ... ∧ l_k`) whenever the number of distinct unfixed implied
// literals belonging to some set X_r exceeds ub_r.
// Example 1: given X_1 with ub_1 = 2 and `enf => (0 ∈ X_1 ∧ 1 ∈ X_1 ∧ 2 ∈
// X_1)`, we count 3 distinct literals in X_1 (> ub_1 = 2) and immediately fix
// `enf = false`.
FeasibilityStatus FalsifyBoolAndExceedingRowUb(
    absl::Span<const SetCandidateRow> rows,
    const absl::flat_hash_map<int, std::vector<int>>& lit_to_rows,
    PresolveContext* context, bool* fixed_any_out) {
  bool fixed_any = false;
  absl::flat_hash_map<int, int> row_counts;
  absl::flat_hash_set<int> seen_lits;
  const int num_constraints = context->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context->Constraint(c);
    if (ct.constraint_case() != ConstraintProto::kBoolAnd ||
        ct.enforcement_literal_size() != 1 ||
        ct.bool_and().literals_size() < 2) {
      continue;
    }
    const int enf = ct.enforcement_literal(0);
    if (context->IsFixed(enf)) continue;
    row_counts.clear();
    seen_lits.clear();
    for (const int lit : ct.bool_and().literals()) {
      if (context->IsFixed(lit)) continue;
      if (!seen_lits.insert(lit).second) continue;
      const auto it = lit_to_rows.find(lit);
      if (it == lit_to_rows.end()) continue;
      for (const int r : it->second) {
        ++row_counts[r];
      }
    }
    for (const auto [r, count] : row_counts) {
      if (count > rows[r].ub) {
        context->UpdateRuleStats(
            "set_intersection: bool_and exceeds row cardinality bound");
        if (context->SetLiteralToFalse(enf).unsat()) return kUnsat;
        fixed_any = true;
        break;
      }
    }
  }
  *fixed_any_out = fixed_any;
  return kOk;
}

// -----------------------------------------------------------------------------
// Step 2: Collect intersection candidates & index binary/ternary implications
//
// State entering Step 2: we have the candidate sets X_i (and `lit_to_rows`),
// but no pairwise intersection graph yet.
// State leaving Step 2:
//   - `candidate_intersections` holds every cardinality bound on a length-V
//     literal vector `r_0..r_{V-1}` that could represent `X_i ∩ X_j` (e.g.,
//     `at_most_one` for k = 1 in Example 2, `exactly_one` for exact k = 1 in
//     Examples 3b & 4b, linear `sum r_v <= 2` for k = 2 in Example 3a).
//   - `imp` indexes all upward conjunctions (`a ∧ b => r`), downward
//     implications (`r => x`), and binary implications between set literals
//     (`p => q`, needed for Example 6's chains and for k = 0 mutexes).
// -----------------------------------------------------------------------------

// Collects candidate intersection cardinality constraints from `at_most_one`,
// `exactly_one`, and `linear_intersections` whose size matches a repeated row
// size in `valid_sizes`. Also records existing AMO/EXO literal sets (for
// deduplicating newly implied column cardinality constraints).
void CollectIntersectionCandidates(
    int num_rows, const absl::flat_hash_set<int>& valid_sizes,
    std::vector<SetCandidateIntersection> linear_intersections,
    PresolveContext* context,
    std::vector<SetCandidateIntersection>* candidate_intersections,
    absl::flat_hash_set<int>* candidate_r_lits,
    absl::flat_hash_set<std::vector<int>>* existing_amo_lits,
    absl::flat_hash_set<std::vector<int>>* existing_exo_lits) {
  std::vector<int> unfixed_vars;
  const int num_constraints = context->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context->Constraint(c);
    if (!ct.enforcement_literal().empty()) continue;
    absl::Span<const int> lits;
    int64_t lb = 0;
    int64_t ub = 1;
    bool is_exo = false;
    if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
      lits = ct.at_most_one().literals();
    } else if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
      lits = ct.exactly_one().literals();
      lb = 1;
      is_exo = true;
    } else {
      continue;
    }

    std::vector<int> unfixed_lits;
    unfixed_lits.reserve(lits.size());
    bool satisfied = false;
    for (const int r : lits) {
      if (context->IsFixed(r)) {
        if (context->LiteralIsTrue(r)) {
          satisfied = true;
          break;
        }
        continue;
      }
      unfixed_lits.push_back(r);
    }
    if (satisfied || unfixed_lits.size() < 2) continue;

    const bool in_valid_sizes = valid_sizes.contains(unfixed_lits.size());
    const bool can_match_col = unfixed_lits.size() <= num_rows;
    if (!in_valid_sizes && !can_match_col) continue;

    unfixed_vars.clear();
    unfixed_vars.reserve(unfixed_lits.size());
    for (const int r : unfixed_lits) unfixed_vars.push_back(PositiveRef(r));
    std::sort(unfixed_vars.begin(), unfixed_vars.end());
    if (std::adjacent_find(unfixed_vars.begin(), unfixed_vars.end()) !=
        unfixed_vars.end()) {
      continue;
    }
    if (can_match_col) {
      std::vector<int> sorted_unfixed = unfixed_lits;
      std::sort(sorted_unfixed.begin(), sorted_unfixed.end());
      if (is_exo) {
        existing_exo_lits->insert(std::move(sorted_unfixed));
      } else {
        existing_amo_lits->insert(std::move(sorted_unfixed));
      }
    }
    if (!in_valid_sizes) continue;
    for (const int r : unfixed_lits) candidate_r_lits->insert(r);
    candidate_intersections->push_back({c, std::move(unfixed_lits), lb, ub});
  }

  for (SetCandidateIntersection& lin_cand : linear_intersections) {
    if (!valid_sizes.contains(lin_cand.lits.size())) continue;
    for (const int r : lin_cand.lits) candidate_r_lits->insert(r);
    candidate_intersections->push_back(std::move(lin_cand));
  }
}

// Fast check when no explicit intersection candidates exist: returns true iff
// at least two non-empty rows of a repeated size participate in Boolean
// constraints that could encode element-wise mutexes (disjoint sets).
bool HasPotentialDisjointRows(absl::Span<const SetCandidateRow> rows,
                              const absl::flat_hash_set<int>& valid_sizes,
                              PresolveContext* context) {
  int potential_disjoint_rows = 0;
  for (int i = 0; i < rows.size(); ++i) {
    if (rows[i].lb <= 0 || !valid_sizes.contains(rows[i].lits.size())) {
      continue;
    }
    const int v0 = PositiveRef(rows[i].lits[0]);
    for (const int c : context->VarToConstraints(v0)) {
      if (c < 0) continue;
      const auto cs = context->Constraint(c).constraint_case();
      if (cs == ConstraintProto::kBoolAnd || cs == ConstraintProto::kBoolOr ||
          cs == ConstraintProto::kAtMostOne ||
          cs == ConstraintProto::kExactlyOne) {
        ++potential_disjoint_rows;
        break;
      }
    }
    if (potential_disjoint_rows >= 2) return true;
  }
  return false;
}

// Scans `bool_and`, size-2/3 `bool_or`, and `at_most_one`/`exactly_one`
// constraints to populate:
// - `upward_conjunction`: `(a, b)` with `a ∧ b => r_v` (detects intersections
//   in Examples 2, 3a, 3b, 4b).
// - `downward_implications`: `r_v => x` (certifies exact `r_v = a ∧ b` so we
//   keep `lb_{i,j} = 1` in Examples 3b & 4b).
// - `row_lit_implies`: `p => q` between set literals (used for disjoint-set
//   mutexes `u ∈ X_i => pi(u) ∉ X_j`, and for the forward/reverse implication
//   chains `(u ∈ X_1) => (u ∈ X_2) => ...` in Example 6).
void IndexIntersectionImplications(
    const absl::flat_hash_map<int, std::vector<int>>& lit_to_rows,
    const absl::flat_hash_set<int>& candidate_r_lits, PresolveContext* context,
    IntersectionImplications* imp) {
  auto add_upward = [&](int r, int a, int b) {
    if (a == b || a == NegatedRef(b)) return;
    if (a > b) std::swap(a, b);
    auto& vec = imp->upward_conjunction[r];
    if (vec.size() >= 4) return;
    const std::pair<int, int> pair = {a, b};
    if (!absl::c_linear_search(vec, pair)) vec.push_back(pair);
  };
  auto add_row_implication = [&](int p, int q) {
    if (p == q || p == NegatedRef(q)) return;
    if (lit_to_rows.contains(p) && lit_to_rows.contains(q)) {
      imp->row_lit_implies[p].push_back(q);
    }
    if (lit_to_rows.contains(NegatedRef(q)) &&
        lit_to_rows.contains(NegatedRef(p))) {
      imp->row_lit_implies[NegatedRef(q)].push_back(NegatedRef(p));
    }
  };

  const int num_constraints = context->NumConstraints();
  for (int c = 0; c < num_constraints; ++c) {
    const ConstraintProto& ct = context->Constraint(c);
    if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      if (ct.enforcement_literal_size() == 2) {
        const int a = ct.enforcement_literal(0);
        const int b = ct.enforcement_literal(1);
        if (!lit_to_rows.contains(a) || !lit_to_rows.contains(b)) continue;
        for (const int r : ct.bool_and().literals()) {
          if (candidate_r_lits.contains(r)) add_upward(r, a, b);
        }
      } else if (ct.enforcement_literal_size() == 1) {
        const int enf = ct.enforcement_literal(0);
        const bool enf_is_r = candidate_r_lits.contains(enf);
        const bool neg_enf_in_rows = lit_to_rows.contains(NegatedRef(enf));
        const bool enf_in_rows = lit_to_rows.contains(enf);
        if (!enf_is_r && !neg_enf_in_rows && !enf_in_rows) continue;
        for (const int x : ct.bool_and().literals()) {
          if (enf_is_r && lit_to_rows.contains(x)) {
            imp->downward_implications[enf].insert(x);
          }
          if (neg_enf_in_rows && candidate_r_lits.contains(NegatedRef(x))) {
            imp->downward_implications[NegatedRef(x)].insert(NegatedRef(enf));
          }
          add_row_implication(enf, x);
        }
      }
    } else if (ct.constraint_case() == ConstraintProto::kBoolOr) {
      const int total_size =
          ct.enforcement_literal_size() + ct.bool_or().literals_size();
      if (total_size != 2 && total_size != 3) continue;
      int clause[3];
      int idx = 0;
      for (const int e : ct.enforcement_literal())
        clause[idx++] = NegatedRef(e);
      for (const int l : ct.bool_or().literals()) clause[idx++] = l;
      if (total_size == 2) {
        if (candidate_r_lits.contains(NegatedRef(clause[0])) &&
            lit_to_rows.contains(clause[1])) {
          imp->downward_implications[NegatedRef(clause[0])].insert(clause[1]);
        }
        if (candidate_r_lits.contains(NegatedRef(clause[1])) &&
            lit_to_rows.contains(clause[0])) {
          imp->downward_implications[NegatedRef(clause[1])].insert(clause[0]);
        }
        add_row_implication(NegatedRef(clause[0]), clause[1]);
      } else {
        for (int k = 0; k < 3; ++k) {
          const int r = clause[k];
          if (!candidate_r_lits.contains(r)) continue;
          const int a = NegatedRef(clause[(k + 1) % 3]);
          const int b = NegatedRef(clause[(k + 2) % 3]);
          if (!lit_to_rows.contains(a) || !lit_to_rows.contains(b)) continue;
          add_upward(r, a, b);
        }
      }
    } else if ((ct.constraint_case() == ConstraintProto::kAtMostOne ||
                ct.constraint_case() == ConstraintProto::kExactlyOne) &&
               ct.enforcement_literal().empty()) {
      const auto& lits = ct.constraint_case() == ConstraintProto::kAtMostOne
                             ? ct.at_most_one().literals()
                             : ct.exactly_one().literals();
      if (lits.size() == 2) {
        const int l0 = lits.Get(0);
        const int l1 = lits.Get(1);
        if (candidate_r_lits.contains(l0) &&
            lit_to_rows.contains(NegatedRef(l1))) {
          imp->downward_implications[l0].insert(NegatedRef(l1));
        }
        if (candidate_r_lits.contains(l1) &&
            lit_to_rows.contains(NegatedRef(l0))) {
          imp->downward_implications[l1].insert(NegatedRef(l0));
        }
        add_row_implication(l0, NegatedRef(l1));
      } else if (lits.size() >= 3 && lits.size() <= 64) {
        std::vector<int> in_rows;
        for (const int l : lits) {
          if (!context->IsFixed(l) && lit_to_rows.contains(l)) {
            in_rows.push_back(l);
          }
        }
        for (int i = 0; i < in_rows.size(); ++i) {
          for (int j = i + 1; j < in_rows.size(); ++j) {
            add_row_implication(in_rows[i], NegatedRef(in_rows[j]));
          }
        }
      }
    }
  }
}

// -----------------------------------------------------------------------------
// Step 3: Build the pairwise set-intersection graph
//
// State entering Step 3: we have candidate sets X_i, candidate intersection
// cardinality constraints on `r_0..r_{V-1}`, and implication tables `imp`.
// State leaving Step 3: an undirected graph `(edges, adj)` on candidate sets
// where each edge `(i, j)` stores the recovered element bijection `pi`
// (`match_i_to_j`) and bounds `[lb_{i,j}, ub_{i,j}]`:
//   - Example 2:  K_4 clique with edge bounds [0, 1].
//   - Example 3a: K_10 clique with edge bounds [0, 2].
//   - Example 3b: K_7 clique with exact edge bounds [1, 1].
//   - Example 4b: K_8 clique with exact edge bounds [1, 1].
// -----------------------------------------------------------------------------

// Inserts or tightens the undirected intersection edge `(row_i, row_j)` with
// bijection `match_i_to_j` and bounds `[eff_lb, eff_ub]`. Returns false on
// UNSAT.
bool UpsertIntersectionEdge(
    int row_i, int row_j, std::vector<int> match_i_to_j, int64_t eff_lb,
    int64_t eff_ub, PresolveContext* context,
    absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>* edges,
    std::vector<std::vector<int>>* adj) {
  const std::pair<int, int> key = {row_i, row_j};
  auto [edge_it, inserted] = edges->try_emplace(key);
  if (inserted) {
    edge_it->second.match_i_to_j = std::move(match_i_to_j);
    edge_it->second.lb = eff_lb;
    edge_it->second.ub = eff_ub;
    (*adj)[row_i].push_back(row_j);
    (*adj)[row_j].push_back(row_i);
    return true;
  }
  if (edge_it->second.match_i_to_j == match_i_to_j) {
    edge_it->second.lb = std::max(edge_it->second.lb, eff_lb);
    edge_it->second.ub = std::min(edge_it->second.ub, eff_ub);
    if (edge_it->second.lb > edge_it->second.ub) {
      (void)context->NotifyUnsat(
          "set_intersection: conflicting pairwise intersection bounds");
      return false;
    }
  }
  return true;
}

// Matches a candidate intersection `cand` (`lb <= sum_v r_v <= ub`) against
// sets `(r_i, r_j)` via `upward_conjunction` to recover the element bijection
// `match_i_to_j` (`pi`). Sets `*all_down_both` to true iff `r_v => u ∈ X_i`
// and `r_v => pi(u) ∈ X_j` hold for every v (certifying `lb_{i,j} = cand.lb`,
// as needed for exact `= 1` edges in Examples 3b and 4b).
bool MatchConjunctionIntersection(const SetCandidateRow& r_i,
                                  const SetCandidateRow& r_j,
                                  const SetCandidateIntersection& cand,
                                  const IntersectionImplications& imp,
                                  std::vector<int>* match_i_to_j,
                                  bool* all_down_both) {
  const int V = cand.lits.size();
  match_i_to_j->assign(V, -1);
  std::vector<bool> seen_j(V, false);
  bool all_down_i = true;
  bool all_down_j = true;

  for (int w = 0; w < V; ++w) {
    const int r_w = cand.lits[w];
    const auto it_w = imp.upward_conjunction.find(r_w);
    if (it_w == imp.upward_conjunction.end()) return false;

    int pos_i = -1;
    int pos_j = -1;
    int matched_aw = 0;
    int matched_bw = 0;
    for (const auto [aw, bw] : it_w->second) {
      int pi = IndexInSortedRow(r_i, aw);
      int pj = (pi != -1) ? IndexInSortedRow(r_j, bw) : -1;
      if (pi != -1 && pj != -1) {
        pos_i = pi;
        pos_j = pj;
        matched_aw = aw;
        matched_bw = bw;
        break;
      }
      pi = IndexInSortedRow(r_i, bw);
      pj = (pi != -1) ? IndexInSortedRow(r_j, aw) : -1;
      if (pi != -1 && pj != -1) {
        pos_i = pi;
        pos_j = pj;
        matched_aw = bw;
        matched_bw = aw;
        break;
      }
    }
    if (pos_i == -1 || pos_j == -1 || (*match_i_to_j)[pos_i] != -1 ||
        seen_j[pos_j]) {
      return false;
    }
    (*match_i_to_j)[pos_i] = pos_j;
    seen_j[pos_j] = true;

    if (all_down_i || all_down_j) {
      const auto it_down = imp.downward_implications.find(r_w);
      if (it_down == imp.downward_implications.end()) {
        all_down_i = false;
        all_down_j = false;
      } else {
        if (!it_down->second.contains(matched_aw)) all_down_i = false;
        if (!it_down->second.contains(matched_bw)) all_down_j = false;
      }
    }
  }
  *all_down_both = all_down_i && all_down_j;
  return true;
}

// Adds pairwise intersection edges induced by conjunction-encoded cardinality
// constraints (`candidate_intersections`). Returns false on UNSAT.
bool AddConjunctionIntersectionEdges(
    absl::Span<const SetCandidateRow> rows,
    const absl::flat_hash_map<int, std::vector<int>>& lit_to_rows,
    absl::Span<const SetCandidateIntersection> candidate_intersections,
    const IntersectionImplications& imp, PresolveContext* context,
    TimeLimit* time_limit,
    absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>* edges,
    std::vector<std::vector<int>>* adj) {
  std::vector<int> match_i_to_j;
  for (const SetCandidateIntersection& cand : candidate_intersections) {
    if (time_limit->LimitReached()) return true;
    const int V = cand.lits.size();
    const auto it0 = imp.upward_conjunction.find(cand.lits[0]);
    if (it0 == imp.upward_conjunction.end()) continue;

    for (const auto [a0, b0] : it0->second) {
      const auto it_ra = lit_to_rows.find(a0);
      if (it_ra == lit_to_rows.end()) continue;
      for (const int r_a : it_ra->second) {
        if (rows[r_a].lits.size() != V) continue;
        const auto it_rb = lit_to_rows.find(b0);
        if (it_rb == lit_to_rows.end()) continue;
        for (const int r_b : it_rb->second) {
          if (time_limit->LimitReached()) return true;
          if (r_a == r_b || rows[r_b].lits.size() != V) continue;
          const int row_i = std::min(r_a, r_b);
          const int row_j = std::max(r_a, r_b);
          if (rows[row_i].source_ct == cand.ct_index ||
              rows[row_j].source_ct == cand.ct_index) {
            continue;
          }
          time_limit->AdvanceDeterministicTime(1e-8 * static_cast<double>(V));
          bool all_down_both = false;
          if (!MatchConjunctionIntersection(rows[row_i], rows[row_j], cand, imp,
                                            &match_i_to_j, &all_down_both)) {
            continue;
          }
          const int64_t eff_lb = all_down_both ? cand.lb : 0;
          const int64_t eff_ub = cand.ub;
          if (eff_lb == 0 &&
              eff_ub >= std::min(rows[row_i].ub, rows[row_j].ub)) {
            continue;
          }
          if (!UpsertIntersectionEdge(row_i, row_j, match_i_to_j, eff_lb,
                                      eff_ub, context, edges, adj)) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

// Adds edges with `lb = 0, ub = 0` (disjoint sets, k = 0) between set pairs
// whose elements are bijectively linked by mutex implications
// `(u ∈ X_i) => (pi(u) ∉ X_j)` in `row_lit_implies`. Returns false on UNSAT.
bool AddDisjointMutexEdges(
    absl::Span<const SetCandidateRow> rows,
    const absl::flat_hash_map<int, std::vector<int>>& lit_to_rows,
    const IntersectionImplications& imp, PresolveContext* context,
    TimeLimit* time_limit,
    absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>* edges,
    std::vector<std::vector<int>>* adj) {
  for (int row_i = 0; row_i < rows.size(); ++row_i) {
    if (time_limit->LimitReached()) return true;
    if (rows[row_i].lb <= 0) continue;
    const int V = rows[row_i].lits.size();
    const auto it_imp0 = imp.row_lit_implies.find(rows[row_i].lits[0]);
    if (it_imp0 == imp.row_lit_implies.end()) continue;
    for (const int neg_b0 : it_imp0->second) {
      const auto it_rj = lit_to_rows.find(NegatedRef(neg_b0));
      if (it_rj == lit_to_rows.end()) continue;
      for (const int row_j : it_rj->second) {
        if (time_limit->LimitReached()) return true;
        if (row_j <= row_i || rows[row_j].lits.size() != V ||
            rows[row_j].lb <= 0 ||
            rows[row_j].source_ct == rows[row_i].source_ct) {
          continue;
        }
        time_limit->AdvanceDeterministicTime(1e-8 * static_cast<double>(V));
        std::vector<int> match_i_to_j(V, -1);
        std::vector<bool> seen_j(V, false);
        bool all_mutex = true;
        for (int w = 0; w < V; ++w) {
          const auto it_w = imp.row_lit_implies.find(rows[row_i].lits[w]);
          if (it_w == imp.row_lit_implies.end()) {
            all_mutex = false;
            break;
          }
          int found_pos = -1;
          for (const int neg_bw : it_w->second) {
            const int pos = IndexInSortedRow(rows[row_j], NegatedRef(neg_bw));
            if (pos != -1 && !seen_j[pos]) {
              found_pos = pos;
              break;
            }
          }
          if (found_pos == -1) {
            all_mutex = false;
            break;
          }
          match_i_to_j[w] = found_pos;
          seen_j[found_pos] = true;
        }
        if (!all_mutex) continue;
        if (!UpsertIntersectionEdge(row_i, row_j, std::move(match_i_to_j),
                                    /*eff_lb=*/0, /*eff_ub=*/0, context, edges,
                                    adj)) {
          return false;
        }
      }
    }
  }
  return true;
}

// -----------------------------------------------------------------------------
// Step 4: Clique alignment, Lemmas 2-6 bounds, UNSAT checks & column fixing
//
// State entering Step 4: pairwise intersection graph `(edges, adj)`.
// State during Step 4 (per extracted clique of m sets over V elements):
//   1. `AlignCliqueColumns` checks consistent bijections across all triples,
//      yielding a shared universe U of size V (`col_pos[u][s]`).
//   2. `ComputeCliqueMaxColDegree` computes D (`max_col_degree`) via Lemma 3a
//      (Example 3a: D = 6; Example 3b: D = 5) and tightens via Lemma 3b
//      (Examples 3b & 4b: D = 5 -> 3).
//   3. `CheckCliqueFeasibility` checks Lemma 2 (Example 2: 12 > 6 -> UNSAT)
//      and Lemma 4 (Example 4a: 15 > 12 -> UNSAT; Example 4b: 7 > 6 -> UNSAT).
//   4. `MaybeAddColumnCardinalityConstraint` adds `L <= deg(u) <= D` via
//      Lemma 5 (Example 5: adds `3 <= deg(u) <= 3` for all 7 elements).
//   5. `FixColumnLiteralsByImplicationChains` runs BFS on `row_lit_implies`
//      via Lemma 6 (Example 6: fixes `u ∉ X_1` and `u ∈ X_3`).
// -----------------------------------------------------------------------------

// Computes the convexity lower bound J(S, V) from Lemma 2 on `sum_u C(deg(u),
// 2)`, where `S = total_elements` and `V = num_cols`.
// Example 2: `MinPairwiseIntersections(12, 4)` returns `4 * C(3, 2) = 12`.
int64_t MinPairwiseIntersections(int64_t total_elements, int64_t num_cols) {
  if (total_elements <= num_cols || num_cols <= 0) return 0;
  const int64_t d = total_elements / num_cols;
  const int64_t r = total_elements % num_cols;
  const int64_t pairs_hi = d * (d + 1) / 2;
  const int64_t pairs_lo = d * (d - 1) / 2;
  return r * pairs_hi + (num_cols - r) * pairs_lo;
}

// Verifies that pairwise bijections `match_i_to_j` compose consistently across
// all triples `(0, s, t)` in a sorted `clique`. On success, `col_pos[u][s]` is
// the literal index in `rows[clique[s]]` aligned with column `u` of
// `clique[0]`.
bool AlignCliqueColumns(
    const absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>& edges,
    absl::Span<const int> clique, int V,
    std::vector<std::vector<int>>* col_pos) {
  const int m = clique.size();
  col_pos->assign(V, std::vector<int>(m, -1));
  for (int u = 0; u < V; ++u) {
    (*col_pos)[u][0] = u;
    for (int s = 1; s < m; ++s) {
      (*col_pos)[u][s] = edges.at({clique[0], clique[s]}).match_i_to_j[u];
    }
    for (int s = 1; s < m; ++s) {
      for (int t = s + 1; t < m; ++t) {
        const auto& edge_st = edges.at({clique[s], clique[t]});
        if (edge_st.match_i_to_j[(*col_pos)[u][s]] != (*col_pos)[u][t]) {
          return false;
        }
      }
    }
  }
  return true;
}

// Computes the element-multiplicity upper bound D (`max_col_degree`) from
// Lemma 3a (induction on shared r-subsets) and Lemma 3b (exact-1 refinement).
// - Example 3a (V=5, m=10, lb=3, k=2): steps r=2 -> f(2)=3, r=1 -> D=6.
// - Example 3b (V=11, m=7, lb=ub=3, exact k=1): Lemma 3a gives D=5, then
//   Lemma 3b tightens D from 5 down to 3.
int64_t ComputeCliqueMaxColDegree(absl::Span<const SetCandidateRow> rows,
                                  absl::Span<const int> clique, int V,
                                  int64_t max_inter_ub, bool all_edges_exact) {
  const int m = clique.size();
  int64_t max_sets_sharing_r = (max_inter_ub == 0) ? 1 : m;
  std::vector<int64_t> rem_lbs(m);
  for (int64_t r = max_inter_ub; r >= 1; --r) {
    if (r >= V) {
      max_sets_sharing_r = 0;
      continue;
    }
    for (int s = 0; s < m; ++s) {
      rem_lbs[s] = std::max<int64_t>(0, rows[clique[s]].lb - r);
    }
    std::sort(rem_lbs.begin(), rem_lbs.end());
    int64_t sum_rem = 0;
    int64_t best_n = 0;
    const int64_t rem_cols = V - r;
    const int64_t max_cap = rem_cols * max_sets_sharing_r;
    for (int n = 1; n <= m; ++n) {
      sum_rem += rem_lbs[n - 1];
      if (sum_rem > max_cap) break;
      const int64_t n_pairs =
          static_cast<int64_t>(n) * static_cast<int64_t>(n - 1) / 2;
      const int64_t max_pairs = n_pairs * (max_inter_ub - r);
      if (MinPairwiseIntersections(sum_rem, rem_cols) > max_pairs) break;
      best_n = n;
    }
    max_sets_sharing_r = best_n;
  }

  int64_t max_col_degree = max_sets_sharing_r;
  if (all_edges_exact && max_inter_ub == 1 && max_col_degree < m) {
    std::vector<int64_t> row_ubs;
    row_ubs.reserve(m);
    for (const int row_idx : clique) row_ubs.push_back(rows[row_idx].ub);
    std::sort(row_ubs.begin(), row_ubs.end());
    while (max_col_degree > 0 && max_col_degree < m &&
           row_ubs[max_col_degree] < max_col_degree) {
      max_col_degree = row_ubs[max_col_degree];
    }
  }
  return max_col_degree;
}

// Applies Lemma 2 and Lemma 4 to check global feasibility of `clique`.
// - Example 2:  J(12, 4) = 12 > C(4, 2) * 1 = 6 -> returns false (UNSAT).
// - Example 4a: S = 15 > V * D = 4 * 3 = 12 -> returns false (UNSAT).
// - Example 4b: (8 - 1) * 1 = 7 > 3 * (3 - 1) = 6 -> returns false (UNSAT).
// Returns false and notifies UNSAT if infeasible.
bool CheckCliqueFeasibility(absl::Span<const SetCandidateRow> rows,
                            absl::Span<const int> clique, int V,
                            int64_t max_inter_ub, int64_t max_col_degree,
                            bool all_edges_exact, int64_t sum_row_lbs,
                            PresolveContext* context) {
  const int m = clique.size();
  const int64_t m_pairs =
      static_cast<int64_t>(m) * static_cast<int64_t>(m - 1) / 2;
  const int64_t max_total_pairs = m_pairs * max_inter_ub;
  if (sum_row_lbs > static_cast<int64_t>(V) * max_col_degree ||
      MinPairwiseIntersections(sum_row_lbs, V) > max_total_pairs) {
    context->UpdateRuleStats("set_intersection: unsat by column degree bound");
    (void)context->NotifyUnsat(
        "set_intersection: total row cardinality exceeds column capacity");
    return false;
  }
  if (all_edges_exact) {
    const int64_t max_other_intersections =
        std::max<int64_t>(0, max_col_degree - 1);
    const int64_t required_intersections =
        static_cast<int64_t>(m - 1) * max_inter_ub;
    for (const int row_idx : clique) {
      if (required_intersections > max_other_intersections * rows[row_idx].ub) {
        context->UpdateRuleStats(
            "set_intersection: unsat by intersection degree bound");
        (void)context->NotifyUnsat(
            "set_intersection: number of sets exceeds max intersections");
        return false;
      }
    }
  }
  return true;
}

// Applies Lemma 5: adds `col_lb <= deg(u) <= max_col_degree` if not already
// subsumed by an existing row, AMO, or EXO constraint.
// Example 5 (V=7, m=7, S=21, D=3): computes `col_lb = 21 - 6*3 = 3` and adds
// `3 <= sum_{i=1}^7 (u ∈ X_i) <= 3` for each element u. Returns false on UNSAT.
bool MaybeAddColumnCardinalityConstraint(
    absl::Span<const SetCandidateRow> rows,
    const absl::flat_hash_map<std::vector<int>, int>& lits_to_row_index,
    const absl::flat_hash_set<std::vector<int>>& existing_amo_lits,
    const absl::flat_hash_set<std::vector<int>>& existing_exo_lits,
    absl::Span<const int> col_lits, const std::vector<int>& sorted_col_lits,
    bool all_unfixed_representatives, int64_t col_lb, int64_t max_col_degree,
    PresolveContext* context, CpConstraintPresolver* constraint_presolver,
    int* num_added_out) {
  if (!all_unfixed_representatives) return true;
  const auto it_existing = lits_to_row_index.find(sorted_col_lits);
  if (it_existing != lits_to_row_index.end()) {
    const SetCandidateRow& existing_row = rows[it_existing->second];
    if (existing_row.lb >= col_lb && existing_row.ub <= max_col_degree) {
      return true;
    }
  }
  if (max_col_degree == 1) {
    if (col_lb == 0 && (existing_amo_lits.contains(sorted_col_lits) ||
                        existing_exo_lits.contains(sorted_col_lits))) {
      return true;
    }
    if (col_lb == 1 && existing_exo_lits.contains(sorted_col_lits)) {
      return true;
    }
  }

  const int new_c = context->AddConstraint([&](ConstraintProto* ct) {
    LinearConstraintProto* lin = ct->mutable_linear();
    int64_t lb = col_lb;
    int64_t ub = max_col_degree;
    for (const int lit : col_lits) {
      if (RefIsPositive(lit)) {
        lin->add_vars(lit);
        lin->add_coeffs(1);
      } else {
        lin->add_vars(PositiveRef(lit));
        lin->add_coeffs(-1);
        --lb;
        --ub;
      }
    }
    lin->add_domain(lb);
    lin->add_domain(ub);
  });
  if (context->CanonicalizeConstraint(new_c).unsat()) return false;
  if (constraint_presolver->PresolveOneConstraint(new_c).unsat()) return false;
  ++(*num_added_out);
  return true;
}

// Counts reachable nodes from `start` in `g`, stopping early once `> limit`.
int64_t CountReachableBounded(int start, const std::vector<std::vector<int>>& g,
                              int64_t limit, std::vector<int>* bfs_visited,
                              int* bfs_stamp) {
  ++(*bfs_stamp);
  std::queue<int> bfs_q;
  bfs_q.push(start);
  (*bfs_visited)[start] = *bfs_stamp;
  int64_t count = 1;
  while (!bfs_q.empty() && count <= limit) {
    const int curr = bfs_q.front();
    bfs_q.pop();
    for (const int nxt : g[curr]) {
      if ((*bfs_visited)[nxt] != *bfs_stamp) {
        (*bfs_visited)[nxt] = *bfs_stamp;
        ++count;
        if (count > limit) break;
        bfs_q.push(nxt);
      }
    }
  }
  return count;
}

// Applies Lemma 6: runs BFS over binary implications restricted to element u
// (`col_lits`), fixing literals whose forward (resp. reverse) reachability
// exceeds `max_col_degree` (resp. `m - col_lb`).
// Example 6 (m=5, L=3, D=3): forward BFS from `u ∈ X_1` reaches 4 > 3 sets and
// fixes `u ∉ X_1`; reverse BFS from `u ∈ X_3` reaches 3 > 2 sets and fixes
// `u ∈ X_3`. Returns false on UNSAT.
bool FixColumnLiteralsByImplicationChains(
    absl::Span<const int> col_lits,
    const absl::flat_hash_map<int, int>& col_lit_to_idx,
    const absl::flat_hash_map<int, std::vector<int>>& row_lit_implies,
    int64_t col_lb, int64_t max_col_degree, PresolveContext* context,
    std::vector<std::vector<int>>* col_adj,
    std::vector<std::vector<int>>* col_rev_adj, std::vector<int>* bfs_visited,
    int* bfs_stamp, bool* fixed_any) {
  const int m = col_lits.size();
  bool has_col_implications = false;
  for (int s = 0; s < m; ++s) {
    const auto it_imp = row_lit_implies.find(col_lits[s]);
    if (it_imp == row_lit_implies.end()) continue;
    for (const int target : it_imp->second) {
      const auto it_t = col_lit_to_idx.find(target);
      if (it_t != col_lit_to_idx.end() && it_t->second != s) {
        (*col_adj)[s].push_back(it_t->second);
        (*col_rev_adj)[it_t->second].push_back(s);
        has_col_implications = true;
      }
    }
  }
  if (!has_col_implications) return true;

  for (int s = 0; s < m; ++s) {
    const int lit = col_lits[s];
    if (context->IsFixed(lit)) continue;
    if (max_col_degree < m && !(*col_adj)[s].empty() &&
        CountReachableBounded(s, *col_adj, max_col_degree, bfs_visited,
                              bfs_stamp) > max_col_degree) {
      context->UpdateRuleStats(
          "set_intersection: fixed column literal by implication chain");
      if (context->SetLiteralToFalse(lit).unsat()) return false;
      *fixed_any = true;
      continue;
    }
    if (col_lb > 0 && !(*col_rev_adj)[s].empty() &&
        CountReachableBounded(s, *col_rev_adj, m - col_lb, bfs_visited,
                              bfs_stamp) > m - col_lb) {
      context->UpdateRuleStats(
          "set_intersection: fixed column literal by implication chain");
      if (context->SetLiteralToTrue(lit).unsat()) return false;
      *fixed_any = true;
    }
  }
  return true;
}

// Processes a single clique of mutually constrained rows: aligns columns,
// computes Johnson / exact-1 column degree bounds, checks feasibility, adds
// implied column cardinality constraints, and propagates column implication
// chains. Returns false on UNSAT.
bool ProcessSingleClique(
    absl::Span<const SetCandidateRow> rows,
    const absl::flat_hash_map<std::vector<int>, int>& lits_to_row_index,
    const absl::flat_hash_set<std::vector<int>>& existing_amo_lits,
    const absl::flat_hash_set<std::vector<int>>& existing_exo_lits,
    const absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>& edges,
    const absl::flat_hash_map<int, std::vector<int>>& row_lit_implies,
    std::vector<int> clique, PresolveContext* context,
    CpConstraintPresolver* constraint_presolver, TimeLimit* time_limit,
    int64_t* out_min_ub, int64_t* out_max_ub, bool* fixed_column_literals) {
  const int m = clique.size();
  if (m < 2) return true;
  std::sort(clique.begin(), clique.end());

  const int V = rows[clique[0]].lits.size();
  time_limit->AdvanceDeterministicTime(1e-8 * static_cast<double>(V) *
                                       static_cast<double>(m) *
                                       static_cast<double>(m));

  std::vector<std::vector<int>> col_pos;
  if (!AlignCliqueColumns(edges, clique, V, &col_pos)) return true;

  int64_t max_inter_ub = 0;
  int64_t min_inter_ub = kint64max;
  int64_t min_inter_lb = kint64max;
  bool all_edges_exact = true;
  for (int s = 0; s < m; ++s) {
    for (int t = s + 1; t < m; ++t) {
      const auto& e = edges.at({clique[s], clique[t]});
      max_inter_ub = std::max(max_inter_ub, e.ub);
      min_inter_ub = std::min(min_inter_ub, e.ub);
      min_inter_lb = std::min(min_inter_lb, e.lb);
      if (e.lb != e.ub || e.lb <= 0) all_edges_exact = false;
    }
  }
  if (out_min_ub != nullptr) *out_min_ub = min_inter_ub;
  if (out_max_ub != nullptr) *out_max_ub = max_inter_ub;
  if (max_inter_ub < 0 || max_inter_ub >= V) return true;
  if (all_edges_exact && min_inter_lb != max_inter_ub) all_edges_exact = false;

  const int64_t max_col_degree =
      ComputeCliqueMaxColDegree(rows, clique, V, max_inter_ub, all_edges_exact);

  int64_t sum_row_lbs = 0;
  for (const int row_idx : clique) {
    sum_row_lbs += rows[row_idx].lb;
  }
  if (!CheckCliqueFeasibility(rows, clique, V, max_inter_ub, max_col_degree,
                              all_edges_exact, sum_row_lbs, context)) {
    return false;
  }

  const int64_t other_cols_cap = static_cast<int64_t>(V - 1) * max_col_degree;
  const int64_t col_lb =
      sum_row_lbs > other_cols_cap ? sum_row_lbs - other_cols_cap : 0;
  if (max_col_degree >= m && col_lb <= 0) return true;

  absl::flat_hash_map<int, int> col_lit_to_idx;
  std::vector<int> col_lits(m);
  std::vector<int> sorted_col_lits(m);
  std::vector<std::vector<int>> col_adj(m);
  std::vector<std::vector<int>> col_rev_adj(m);
  std::vector<int> bfs_visited(m, -1);
  int bfs_stamp = 0;
  int num_added_col_constraints = 0;

  for (int u = 0; u < V; ++u) {
    col_lit_to_idx.clear();
    bool all_unfixed_representatives = true;
    for (int s = 0; s < m; ++s) {
      const int lit = rows[clique[s]].lits[col_pos[u][s]];
      if (!context->VariableIsUnfixedRepresentative(lit)) {
        all_unfixed_representatives = false;
        *fixed_column_literals = true;
      }
      col_lit_to_idx[lit] = s;
      col_lits[s] = lit;
      sorted_col_lits[s] = lit;
      col_adj[s].clear();
      col_rev_adj[s].clear();
    }
    std::sort(sorted_col_lits.begin(), sorted_col_lits.end());
    if (std::adjacent_find(sorted_col_lits.begin(), sorted_col_lits.end()) !=
        sorted_col_lits.end()) {
      continue;
    }
    if (!MaybeAddColumnCardinalityConstraint(
            rows, lits_to_row_index, existing_amo_lits, existing_exo_lits,
            col_lits, sorted_col_lits, all_unfixed_representatives, col_lb,
            max_col_degree, context, constraint_presolver,
            &num_added_col_constraints)) {
      return false;
    }
    if (!FixColumnLiteralsByImplicationChains(
            col_lits, col_lit_to_idx, row_lit_implies, col_lb, max_col_degree,
            context, &col_adj, &col_rev_adj, &bfs_visited, &bfs_stamp,
            fixed_column_literals)) {
      return false;
    }
  }
  if (num_added_col_constraints > 0) {
    context->UpdateRuleStats("set_intersection: added column cardinality bound",
                             num_added_col_constraints);
  }
  return true;
}

// Greedily extends `{seed}` to a maximal clique within `comp`.
std::vector<int> ExtractGreedyClique(
    absl::Span<const int> comp,
    const absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>& edges,
    int seed) {
  std::vector<int> clique = {seed};
  for (const int u : comp) {
    if (u == seed) continue;
    bool connected_to_all = true;
    for (const int v : clique) {
      if (!edges.contains({std::min(u, v), std::max(u, v)})) {
        connected_to_all = false;
        break;
      }
    }
    if (connected_to_all) clique.push_back(u);
  }
  return clique;
}

// Greedily extracts a subclique of `clique` whose pairwise edges all satisfy
// `ub <= min_ub`.
std::vector<int> ExtractTightSubclique(
    absl::Span<const int> clique,
    const absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>& edges,
    int64_t min_ub) {
  std::vector<int> tight_clique;
  for (const int u : clique) {
    bool connected_tight = true;
    for (const int v : tight_clique) {
      if (edges.at({std::min(u, v), std::max(u, v)}).ub > min_ub) {
        connected_tight = false;
        break;
      }
    }
    if (connected_tight) tight_clique.push_back(u);
  }
  return tight_clique;
}

// Finds connected components of the intersection graph, extracts up to 8 greedy
// cliques per component (plus a tight subclique whenever `min_ub < max_ub`),
// and runs `ProcessSingleClique` on each.
FeasibilityStatus ProcessSetIntersectionCliques(
    absl::Span<const SetCandidateRow> rows,
    const absl::flat_hash_map<std::vector<int>, int>& lits_to_row_index,
    const absl::flat_hash_set<std::vector<int>>& existing_amo_lits,
    const absl::flat_hash_set<std::vector<int>>& existing_exo_lits,
    const absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge>& edges,
    absl::Span<const std::vector<int>> adj,
    const absl::flat_hash_map<int, std::vector<int>>& row_lit_implies,
    PresolveContext* context, CpConstraintPresolver* constraint_presolver,
    TimeLimit* time_limit, bool* fixed_column_literals_out) {
  bool fixed_column_literals = false;
  std::vector<bool> visited(rows.size(), false);
  std::vector<bool> covered(rows.size(), false);

  for (int start_row = 0; start_row < rows.size(); ++start_row) {
    if (time_limit->LimitReached()) break;
    if (visited[start_row] || adj[start_row].empty()) continue;

    // BFS connected component.
    std::vector<int> comp;
    std::queue<int> q;
    q.push(start_row);
    visited[start_row] = true;
    while (!q.empty()) {
      const int u = q.front();
      q.pop();
      comp.push_back(u);
      for (const int v : adj[u]) {
        if (!visited[v]) {
          visited[v] = true;
          q.push(v);
        }
      }
    }
    if (comp.size() < 2) continue;

    std::sort(comp.begin(), comp.end(), [&](int a, int b) {
      if (adj[a].size() != adj[b].size()) return adj[a].size() > adj[b].size();
      return a < b;
    });

    int num_cliques = 0;
    for (const int seed : comp) {
      if (covered[seed]) continue;
      if (++num_cliques > 8) break;
      std::vector<int> clique = ExtractGreedyClique(comp, edges, seed);
      for (const int v : clique) covered[v] = true;
      if (clique.size() < 2) continue;

      int64_t min_ub = 0;
      int64_t max_ub = 0;
      if (!ProcessSingleClique(
              rows, lits_to_row_index, existing_amo_lits, existing_exo_lits,
              edges, row_lit_implies, clique, context, constraint_presolver,
              time_limit, &min_ub, &max_ub, &fixed_column_literals)) {
        return kUnsat;
      }
      if (min_ub >= 0 && min_ub < max_ub) {
        std::vector<int> tight = ExtractTightSubclique(clique, edges, min_ub);
        if (tight.size() >= 2 && tight.size() < clique.size()) {
          if (!ProcessSingleClique(rows, lits_to_row_index, existing_amo_lits,
                                   existing_exo_lits, edges, row_lit_implies,
                                   std::move(tight), context,
                                   constraint_presolver, time_limit, nullptr,
                                   nullptr, &fixed_column_literals)) {
            return kUnsat;
          }
        }
      }
    }
  }
  *fixed_column_literals_out = fixed_column_literals;
  return kOk;
}

// -----------------------------------------------------------------------------
// Step 5: Domain-change propagation between passes
//
// State entering Step 5: newly fixed literals (e.g. `enf = false` from
// Example 1, or `u ∉ X_1` / `u ∈ X_3` from Example 6) and newly added column
// constraints (from Example 5) are propagated through incident constraints so
// the next pass sees tightened domains and newly exposed rows/edges.
// -----------------------------------------------------------------------------

// Simplifies domains/affine relations for all variables in
// `context->ModifiedDomains()` and enqueues incident constraints.
FeasibilityStatus ProcessChangedVariables(
    PresolveContext* context, CpConstraintPresolver* constraint_presolver,
    std::vector<bool>* in_queue, std::deque<int>* queue) {
  TimeLimit* time_limit = context->time_limit();
  if (time_limit->LimitReached()) return kOk;
  in_queue->resize(context->NumConstraints(), false);
  const auto& vector_that_can_grow_during_iter = context->ModifiedDomains();
  for (int i = 0; i < vector_that_can_grow_during_iter.size(); ++i) {
    const int v = vector_that_can_grow_during_iter[i];
    context->ClearModifiedDomain(v);
    if (context->VariableIsNotUsedAnymore(v)) continue;
    if (constraint_presolver->PresolveAffineRelationIfAny(v).unsat()) {
      return kUnsat;
    }
    if (context->VariableIsNotUsedAnymore(v)) continue;
    if (constraint_presolver->TryToSimplifyDomain(v).unsat()) return kUnsat;
    if (context->CanonicalizeOneObjectiveVariable(v).unsat()) return kUnsat;

    in_queue->resize(context->NumConstraints(), false);
    const int size_before = queue->size();
    for (const int c : context->VarToConstraints(v)) {
      if (c >= 0 && !(*in_queue)[c]) {
        (*in_queue)[c] = true;
        queue->push_back(c);
      }
    }
    std::sort(queue->begin() + size_before, queue->end());
  }
  context->ResetModifiedDomains();
  return kOk;
}

// Propagates modified variable domains through incident constraints until
// fixpoint (bounded by `kMaxNumLoops`, time limit, and presolve op limit).
FeasibilityStatus PropagateChangedVariables(
    PresolveContext* context, CpConstraintPresolver* constraint_presolver) {
  TimeLimit* time_limit = context->time_limit();
  const int64_t max_num_operations =
      context->params().debug_max_num_presolve_operations() > 0
          ? context->params().debug_max_num_presolve_operations()
          : kint64max;
  std::vector<bool> in_queue(context->NumConstraints(), false);
  std::deque<int> queue;
  constexpr int kMaxNumLoops = 1000;
  for (int loop = 0; loop < kMaxNumLoops && !time_limit->LimitReached() &&
                     context->num_presolve_operations() <= max_num_operations;
       ++loop) {
    if (ProcessChangedVariables(context, constraint_presolver, &in_queue,
                                &queue)
            .unsat()) {
      return kUnsat;
    }
    if (queue.empty()) break;
    while (!queue.empty() && !time_limit->LimitReached() &&
           context->num_presolve_operations() <= max_num_operations) {
      const int c = queue.front();
      in_queue[c] = false;
      queue.pop_front();
      const int old_num_constraints = context->NumConstraints();
      if (constraint_presolver->PresolveOneConstraint(c).unsat()) {
        return kUnsat;
      }
      const int new_num_constraints = context->NumConstraints();
      if (new_num_constraints > old_num_constraints) {
        in_queue.resize(new_num_constraints, true);
        for (int new_c = old_num_constraints; new_c < new_num_constraints;
             ++new_c) {
          if (context->CanonicalizeConstraint(new_c).unsat()) return kUnsat;
          queue.push_back(new_c);
        }
      }
    }
  }
  return kOk;
}

}  // namespace

FeasibilityStatus ProcessSetIntersections(
    PresolveContext* context, CpConstraintPresolver* constraint_presolver) {
  TimeLimit* time_limit = context->time_limit();
  std::optional<ScopedTimeLogger> logger;
  bool logged_initial_graph_stats = false;

  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  if (time_limit->LimitReached()) return kOk;
  if (!context->ModifiedDomains().empty()) {
    if (PropagateChangedVariables(context, constraint_presolver).unsat()) {
      return kUnsat;
    }
  }

  for (int pass = 0; pass < 32; ++pass) {
    if (time_limit->LimitReached()) return kOk;
    if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;

    // 1. Scan Boolean cardinality rows and falsify violating `bool_and` lits.
    ScannedRows scanned;
    if (ScanBooleanCardinalityRows(context, &scanned).unsat()) return kUnsat;
    if (scanned.rows.empty()) return kOk;

    absl::flat_hash_map<int, std::vector<int>> lit_to_rows;
    for (int i = 0; i < scanned.rows.size(); ++i) {
      for (const int lit : scanned.rows[i].lits) {
        lit_to_rows[lit].push_back(i);
      }
    }

    bool fixed_bool_and_enf = false;
    if (FalsifyBoolAndExceedingRowUb(scanned.rows, lit_to_rows, context,
                                     &fixed_bool_and_enf)
            .unsat()) {
      return kUnsat;
    }
    if (fixed_bool_and_enf) {
      if (PropagateChangedVariables(context, constraint_presolver).unsat()) {
        return kUnsat;
      }
      if (time_limit->LimitReached()) return kOk;
      bool row_lit_changed = false;
      for (const auto& [lit, _] : lit_to_rows) {
        if (!context->VariableIsUnfixedRepresentative(lit)) {
          row_lit_changed = true;
          break;
        }
      }
      if (row_lit_changed) continue;
    }

    if (scanned.rows.size() < 2) return kOk;

    // 2. Filter to row sizes with >= 2 rows and collect intersection
    // candidates.
    absl::flat_hash_map<int, int> size_counts;
    for (const SetCandidateRow& row : scanned.rows) {
      ++size_counts[row.lits.size()];
    }
    absl::flat_hash_set<int> valid_sizes;
    for (const auto [size, count] : size_counts) {
      if (count >= 2) valid_sizes.insert(size);
    }
    if (valid_sizes.empty()) return kOk;

    std::vector<SetCandidateIntersection> candidate_intersections;
    absl::flat_hash_set<int> candidate_r_lits;
    absl::flat_hash_set<std::vector<int>> existing_amo_lits;
    absl::flat_hash_set<std::vector<int>> existing_exo_lits;
    CollectIntersectionCandidates(scanned.rows.size(), valid_sizes,
                                  std::move(scanned.linear_intersections),
                                  context, &candidate_intersections,
                                  &candidate_r_lits, &existing_amo_lits,
                                  &existing_exo_lits);
    if (candidate_intersections.empty() &&
        !HasPotentialDisjointRows(scanned.rows, valid_sizes, context)) {
      return kOk;
    }

    if (!logger.has_value()) {
      logger.emplace(__FUNCTION__, context->logger(), time_limit);
    }
    time_limit->AdvanceDeterministicTime(
        1e-8 * static_cast<double>(context->NumConstraints() +
                                   candidate_r_lits.size()));

    // 3. Index implications and build the pairwise set-intersection graph.
    IntersectionImplications imp;
    IndexIntersectionImplications(lit_to_rows, candidate_r_lits, context, &imp);
    if (imp.upward_conjunction.empty() && imp.downward_implications.empty() &&
        imp.row_lit_implies.empty()) {
      return kOk;
    }

    absl::flat_hash_map<std::pair<int, int>, SetIntersectionEdge> edges;
    std::vector<std::vector<int>> adj(scanned.rows.size());
    if (!AddConjunctionIntersectionEdges(scanned.rows, lit_to_rows,
                                         candidate_intersections, imp, context,
                                         time_limit, &edges, &adj) ||
        !AddDisjointMutexEdges(scanned.rows, lit_to_rows, imp, context,
                               time_limit, &edges, &adj)) {
      return kUnsat;
    }

    if (!logged_initial_graph_stats) {
      logged_initial_graph_stats = true;
      logger->AddCounter("rows", scanned.rows.size());
      logger->AddCounter("edges", edges.size());
    }
    if (edges.empty()) return kOk;

    // 4. Extract cliques, check bounds, and propagate column constraints.
    bool fixed_column_literals = false;
    if (ProcessSetIntersectionCliques(
            scanned.rows, scanned.lits_to_row_index, existing_amo_lits,
            existing_exo_lits, edges, adj, imp.row_lit_implies, context,
            constraint_presolver, time_limit, &fixed_column_literals)
            .unsat()) {
      return kUnsat;
    }
    if (!fixed_column_literals && context->ModifiedDomains().empty()) {
      break;
    }
    if (PropagateChangedVariables(context, constraint_presolver).unsat()) {
      return kUnsat;
    }
  }
  return kOk;
}

}  // namespace sat
}  // namespace operations_research
