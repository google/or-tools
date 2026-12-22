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

#include "ortools/sat/constraint_encodings/detect_cumulative.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/numeric/int128.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/sat/constraint_encodings/encoding_utils.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/sat_status.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {
namespace {

// Upper bound on `|T_i|` (see the header). Every task stores `O(|T_i|)` values
// and Step 6 scans `U = ∪_i T_i`, so this bounds the memory and the work per
// task.
// TODO(user): Replace by a deterministic work limit.
constexpr int64_t kMaxTaskDomainValues = 10'000;

// Encoding of a time-indexed task (Lemmas 1-3 of the header).
enum class TiEncodingKind { kPulse, kStep, kOnOff };

// One indicator literal of a task together with the start values `s ∈ T_i` on
// which it is true.
struct IndicatorEntry {
  // `x_{i, t}`, `y_{i, k}` or `u_{i, t}`. May be a negated literal.
  int lit = kNoLiteral;
  // kPulse: start value `t` (`lit ⇔ S_i = t`).
  // kStep: threshold `θ_k` (`lit ⇔ S_i ≤ θ_k`).
  // kOnOff: active instant `t` (`lit ⇔ S_i ∈ [t - p_i + 1, t]`).
  int64_t value = 0;
  // kPulse only: index of `value` in `TimeIndexedTask::values`; -1 otherwise.
  int start_idx = -1;
};

// A recognized time-indexed task `i`.
struct TimeIndexedTask {
  TiEncodingKind kind = TiEncodingKind::kPulse;
  // `S_i`: a positive, non-fixed, non-Boolean variable.
  int start_var = -1;
  // `p_i` for kOnOff (fixed by the encoding, Lemma 3); -1 otherwise.
  int64_t onoff_p = -1;
  // `T_i`: sorted distinct candidate start values. `S_i ∈ T_i` holds in every
  // feasible solution; `T_i` may contain values that are not in `dom(S_i)`.
  std::vector<int64_t> values;
  std::vector<IndicatorEntry> entries;
  // `PositiveRef(entries[k].lit) -> k`.
  absl::flat_hash_map<int, int> pos_var_to_entry;
};

// ----------------------------------------------------------------------------
// Step 1: Raw structure collection.
//
// Entering: canonical constraints.
// Leaving: `RawTaskCollection`, i.e. every primitive relation that Step 2
// needs, collected in one pass over the linear constraints. In Example 1 of the
// header, this records the linear value equation `-S_i + x_1 + 2 x_2 + 3 x_3 =
// 0`; in Example 3 it records `u_t ⇒ S_i ∈ [t - 1, t]` and `Σ_t u_t ≥ 2`.
// ----------------------------------------------------------------------------

struct RawTaskCollection {
  // `alpha * p_var + Σ_j β_j b_j = rhs` with Boolean variables `b_j`.
  struct LinearValueEq {
    int p_var;
    int64_t alpha;
    int64_t rhs;
    std::vector<std::pair<int, int64_t>> bool_terms;  // (b_j, β_j).
  };
  // `lit ⇒ p_var = val`.
  struct EnforcedEq {
    int p_var;
    int lit;
    int64_t val;
  };
  // `lit ⇒ p_var ≤ bound` (is_ub) or `lit ⇒ p_var ≥ bound` (!is_ub).
  struct EnforcedBound {
    int p_var;
    int lit;
    bool is_ub;
    int64_t bound;
  };
  // exactly_one (is_exo) or at_most_one over sorted distinct literals.
  struct UnitCard {
    bool is_exo;
    std::vector<int> lits;
  };
  // `Σ lits ≥ min_active` with `min_active ≥ 2`, over sorted distinct positive
  // literals.
  struct OnOffCard {
    int64_t min_active;
    std::vector<int> lits;
  };

  std::vector<LinearValueEq> linear_value_eqs;
  std::vector<EnforcedEq> enforced_eqs;
  std::vector<EnforcedBound> enforced_bounds;
  std::vector<UnitCard> linear_cards;
  std::vector<OnOffCard> linear_onoff_cards;
  // `a ⇒ b` from 2-variable linear constraints over Booleans.
  std::vector<std::pair<int, int>> binary_impls;
};

// Classifies the unenforced linear constraint `lin`, whose terms all have
// Boolean variables and coefficients ±1, as a cardinality constraint. With the
// literals `l_j = var_j` (coefficient +1) or `l_j = ¬var_j` (coefficient -1),
// `Σ_j l_j = activity + num_neg`, so `lin` records:
//   - `exactly_one(l)` when `Σ_j l_j = 1`;
//   - `at_most_one(l)` when `Σ_j l_j ≤ 1`;
//   - `at_most_one(¬l)` when `Σ_j l_j ≥ n - 1`;
//   - `OnOffCard` when all coefficients are +1 and `activity ≥ lb ≥ 2`.
// Records nothing for any other shape.
void CollectLinearUnitCards(const PresolveContext& context,
                            const LinearConstraintProto& lin,
                            RawTaskCollection* raw) {
  if (lin.domain_size() != 2 || lin.vars_size() < 2) return;
  const int n = lin.vars_size();
  int num_neg = 0;
  std::vector<int> lits;
  lits.reserve(n);
  for (int i = 0; i < n; ++i) {
    const int var = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    if (!context.CanBeUsedAsLiteral(var) || std::abs(coeff) != 1) return;
    if (coeff == -1) {
      ++num_neg;
      lits.push_back(NegatedRef(var));
    } else {
      lits.push_back(var);
    }
  }
  const int64_t lb = lin.domain(0);
  const int64_t ub = lin.domain(1);
  const int num_pos = n - num_neg;
  if (lb == 1 - num_neg && ub == 1 - num_neg) {
    gtl::STLSortAndRemoveDuplicates(&lits);
    raw->linear_cards.push_back({/*is_exo=*/true, std::move(lits)});
  } else if (ub == 1 - num_neg && lb <= -num_neg) {
    gtl::STLSortAndRemoveDuplicates(&lits);
    raw->linear_cards.push_back({/*is_exo=*/false, std::move(lits)});
  } else if (lb == num_pos - 1 && ub >= num_pos) {
    for (int& lit : lits) lit = NegatedRef(lit);
    gtl::STLSortAndRemoveDuplicates(&lits);
    raw->linear_cards.push_back({/*is_exo=*/false, std::move(lits)});
  } else if (num_neg == 0 && lb >= 2 && ub >= lb) {
    gtl::STLSortAndRemoveDuplicates(&lits);
    raw->linear_onoff_cards.push_back({lb, std::move(lits)});
  }
}

// Records the bounds implied by `lit ⇒ coeff * var ∈ [lhs, rhs]`, where
// `lhs = kint64min` (resp. `rhs = kint64max`) means unbounded:
// `lit ⇒ var ∈ [ceil(lhs / coeff), floor(rhs / coeff)]` for `coeff > 0`, and
// the mirrored bounds for `coeff < 0`. When both bounds are equal it also
// records `lit ⇒ var = bound`.
void RecordImpliedBound(int var, int lit, int64_t coeff, int64_t lhs,
                        int64_t rhs, RawTaskCollection* raw) {
  // Canonical and validated: non-zero, and `-coeff` does not overflow.
  DCHECK_NE(coeff, 0);
  DCHECK_NE(coeff, kint64min);
  int64_t lb = kint64min;
  int64_t ub = kint64max;
  if (coeff > 0) {
    if (lhs > kint64min) {
      lb = lhs > 0 ? (lhs - 1) / coeff + 1 : lhs / coeff;
    }
    if (rhs < kint64max) {
      ub = rhs >= 0 ? rhs / coeff : (rhs + 1) / coeff - 1;
    }
  } else {
    const int64_t abs_c = -coeff;
    if (rhs < kint64max && rhs > kint64min) {
      const int64_t num = -rhs;
      lb = num > 0 ? (num - 1) / abs_c + 1 : num / abs_c;
    }
    if (lhs > kint64min && lhs < kint64max) {
      const int64_t num = -lhs;
      ub = num >= 0 ? num / abs_c : (num + 1) / abs_c - 1;
    }
  }
  if (lb == ub && lb > kint64min && lb < kint64max) {
    raw->enforced_eqs.push_back({var, lit, lb});
    raw->enforced_bounds.push_back({var, lit, /*is_ub=*/true, lb});
    raw->enforced_bounds.push_back({var, lit, /*is_ub=*/false, lb});
    return;
  }
  if (ub < kint64max) {
    raw->enforced_bounds.push_back({var, lit, /*is_ub=*/true, ub});
  }
  if (lb > kint64min) {
    raw->enforced_bounds.push_back({var, lit, /*is_ub=*/false, lb});
  }
}

// Collects the binary implications of the 2-Boolean linear constraint
// `c0 * v0 + c1 * v1 ∈ [lin.domain(0), lin.domain(1)]` and its contrapositive:
// `v0 - v1 ≤ 0` gives `v0 ⇒ v1`, and `v0 + v1 ≥ 1` gives `¬v0 ⇒ v1`.
void CollectBinaryImplications(const LinearConstraintProto& lin,
                               RawTaskCollection* raw) {
  const int v0 = lin.vars(0);
  const int v1 = lin.vars(1);
  const int64_t c0 = lin.coeffs(0);
  const int64_t c1 = lin.coeffs(1);
  if (c0 == 1 && c1 == -1 && lin.domain(1) == 0 && lin.domain(0) <= -1) {
    raw->binary_impls.push_back({v0, v1});
    raw->binary_impls.push_back({NegatedRef(v1), NegatedRef(v0)});
  } else if (c0 == -1 && c1 == 1 && lin.domain(0) == 0 && lin.domain(1) >= 1) {
    raw->binary_impls.push_back({v1, v0});
    raw->binary_impls.push_back({NegatedRef(v0), NegatedRef(v1)});
  } else if (c0 == 1 && c1 == 1 && lin.domain(0) >= 1 && lin.domain(1) >= 2) {
    raw->binary_impls.push_back({NegatedRef(v0), v1});
    raw->binary_impls.push_back({NegatedRef(v1), v0});
  }
}

// Handles an unenforced linear constraint with at least 3 terms: a pure
// Boolean one may be a cardinality constraint, and one with exactly one
// non-Boolean variable `p_var` and at least two Booleans that is an equality
// is recorded as a `LinearValueEq`.
void CollectWideLinear(const PresolveContext& context,
                       const LinearConstraintProto& lin,
                       RawTaskCollection* raw) {
  int p_var = -1;
  int64_t alpha = 0;
  std::vector<std::pair<int, int64_t>> bool_terms;
  for (int i = 0; i < lin.vars_size(); ++i) {
    const int var = lin.vars(i);
    const int64_t coeff = lin.coeffs(i);
    DCHECK_NE(coeff, 0);
    if (context.IsFixed(var)) return;
    if (context.CanBeUsedAsLiteral(var)) {
      bool_terms.push_back({var, coeff});
    } else if (p_var == -1) {
      p_var = var;
      alpha = coeff;
    } else {
      return;
    }
  }
  if (p_var == -1) {
    CollectLinearUnitCards(context, lin, raw);
  } else if (lin.domain(0) == lin.domain(1) && bool_terms.size() >= 2) {
    raw->linear_value_eqs.push_back({
        .p_var = p_var,
        .alpha = alpha,
        .rhs = lin.domain(0),
        .bool_terms = std::move(bool_terms),
    });
  }
}

// Step 1 driver: one pass over the `kLinear` constraints with a single domain
// interval. Advances the deterministic time by the number of scanned
// constraints.
RawTaskCollection CollectRawTaskStructures(const PresolveContext& context,
                                           TimeLimit* time_limit) {
  RawTaskCollection raw;
  const absl::Span<const int> linear_cts =
      context.ConstraintsOfType(ConstraintProto::kLinear);
  DeterministicTimer<{.scale = 1.5e-8}> timer(time_limit, linear_cts.size());
  for (const int c : linear_cts) {
    if (time_limit->LimitReached()) break;
    const ConstraintProto& ct = context.Constraint(c);
    const LinearConstraintProto& lin = ct.linear();
    if (lin.domain_size() != 2) continue;
    const int num_vars = lin.vars_size();
    const int num_enfs = ct.enforcement_literal_size();

    // `lit ⇒ coeff * var ∈ domain`.
    if (num_enfs == 1 && num_vars == 1) {
      const int var = lin.vars(0);
      if (context.IsFixed(var) || context.CanBeUsedAsLiteral(var)) continue;
      RecordImpliedBound(var, ct.enforcement_literal(0), lin.coeffs(0),
                         lin.domain(0), lin.domain(1), &raw);
      continue;
    }
    if (num_enfs != 0) continue;

    if (num_vars >= 3) {
      CollectWideLinear(context, lin, &raw);
      continue;
    }
    if (num_vars != 2) continue;
    const int v0 = lin.vars(0);
    const int v1 = lin.vars(1);
    if (context.IsFixed(v0) || context.IsFixed(v1)) continue;
    const bool b0 = context.CanBeUsedAsLiteral(v0);
    const bool b1 = context.CanBeUsedAsLiteral(v1);
    if (b0 && b1) {
      CollectLinearUnitCards(context, lin, &raw);
      CollectBinaryImplications(lin, &raw);
    } else if (b0 != b1) {
      // `int_c * int_var + b_c * b ∈ [lb, ub]` gives `b ⇒ int_c * int_var ∈
      // [lb - b_c, ub - b_c]` and `¬b ⇒ int_c * int_var ∈ [lb, ub]`.
      const int int_var = b0 ? v1 : v0;
      const int64_t int_c = b0 ? lin.coeffs(1) : lin.coeffs(0);
      const int b_var = b0 ? v0 : v1;
      const int64_t b_c = b0 ? lin.coeffs(0) : lin.coeffs(1);
      const int64_t lb_true =
          lin.domain(0) == kint64min ? kint64min : CapSub(lin.domain(0), b_c);
      const int64_t ub_true =
          lin.domain(1) == kint64max ? kint64max : CapSub(lin.domain(1), b_c);
      RecordImpliedBound(int_var, b_var, int_c, lb_true, ub_true, &raw);
      RecordImpliedBound(int_var, NegatedRef(b_var), int_c, lin.domain(0),
                         lin.domain(1), &raw);
    }
  }
  return raw;
}

// ----------------------------------------------------------------------------
// Step 2: Task discovery (Lemmas 1-3).
//
// Entering: `RawTaskCollection` from Step 1 plus the `kExactlyOne`,
// `kBoolOr` and `kBoolAnd` constraints of the model.
// Leaving: the tasks `i` with their `S_i`, `T_i` and indicator entries. The
// detectors run in the order 2A, 2B, 2C (Pulse), 2D, 2E (Step), 2F (On/Off);
// the first detector that claims a start variable or an indicator variable
// owns it. Examples 1, 2 and 3 of the header leave this step as one Pulse, one
// Step and one On/Off task respectively.
// ----------------------------------------------------------------------------

// Accumulates the discovered tasks. A start variable and an indicator variable
// can each belong to at most one task.
class TaskRegistry {
 public:
  bool StartIsUsed(int start_var) const {
    return used_start_vars_.contains(start_var);
  }

  // Registers `task` unless `|T_i| ∉ [2, kMaxTaskDomainValues]` or its start
  // variable or one of its indicator variables already belongs to a
  // registered task. Fills `task.pos_var_to_entry`.
  void TryRegister(TimeIndexedTask task) {
    if (used_start_vars_.contains(task.start_var)) return;
    if (task.values.size() < 2 || task.values.size() > kMaxTaskDomainValues) {
      return;
    }
    for (const IndicatorEntry& e : task.entries) {
      if (used_indicator_vars_.contains(PositiveRef(e.lit))) return;
    }
    for (int idx = 0; idx < task.entries.size(); ++idx) {
      const int bvar = PositiveRef(task.entries[idx].lit);
      task.pos_var_to_entry[bvar] = idx;
      used_indicator_vars_.insert(bvar);
    }
    used_start_vars_.insert(task.start_var);
    tasks_.push_back(std::move(task));
  }

  std::vector<TimeIndexedTask> Release() { return std::move(tasks_); }

 private:
  std::vector<TimeIndexedTask> tasks_;
  absl::flat_hash_set<int> used_start_vars_;
  absl::flat_hash_set<int> used_indicator_vars_;
};

// Builds a Pulse task for `start_var` from `(t, x_{i, t})` pairs (Lemma 1).
// Returns std::nullopt if two literals share the same start value `t`.
std::optional<TimeIndexedTask> MakePulseTask(
    int start_var, std::vector<std::pair<int64_t, int>> value_lits) {
  std::sort(value_lits.begin(), value_lits.end());
  for (int i = 1; i < value_lits.size(); ++i) {
    if (value_lits[i].first == value_lits[i - 1].first) return std::nullopt;
  }
  TimeIndexedTask task;
  task.kind = TiEncodingKind::kPulse;
  task.start_var = start_var;
  task.values.reserve(value_lits.size());
  task.entries.reserve(value_lits.size());
  for (int i = 0; i < value_lits.size(); ++i) {
    task.values.push_back(value_lits[i].first);
    task.entries.push_back({.lit = value_lits[i].second,
                            .value = value_lits[i].first,
                            .start_idx = i});
  }
  return task;
}

// Unenforced exactly_one constraints of size ≥ 2 (from `kExactlyOne` and from
// linear `Σ l_j = 1`), each as sorted distinct literals, with an index from
// positive variable to the exactly_ones that contain it.
struct ExactlyOneIndex {
  std::vector<std::vector<int>> exos;
  absl::flat_hash_map<int, std::vector<int>> var_to_exos;
};

ExactlyOneIndex BuildExactlyOneIndex(const PresolveContext& context,
                                     const RawTaskCollection& raw) {
  ExactlyOneIndex index;
  const absl::Span<const int> exo_cts =
      context.ConstraintsOfType(ConstraintProto::kExactlyOne);
  index.exos.reserve(exo_cts.size() + raw.linear_cards.size());
  for (const int c : exo_cts) {
    const ConstraintProto& ct = context.Constraint(c);
    if (!ct.enforcement_literal().empty() ||
        ct.exactly_one().literals().size() < 2) {
      continue;
    }
    std::vector<int> lits(ct.exactly_one().literals().begin(),
                          ct.exactly_one().literals().end());
    gtl::STLSortAndRemoveDuplicates(&lits);
    index.exos.push_back(std::move(lits));
  }
  for (const RawTaskCollection::UnitCard& uc : raw.linear_cards) {
    if (uc.is_exo) index.exos.push_back(uc.lits);
  }
  for (int ei = 0; ei < index.exos.size(); ++ei) {
    for (const int lit : index.exos[ei]) {
      index.var_to_exos[PositiveRef(lit)].push_back(ei);
    }
  }
  return index;
}

// Lemma 1(b): maps every literal `l` of `exo` to the value of `p_var` forced
// by `alpha * p_var + Σ_j β_j b_j = rhs` when `l` is the true literal of the
// exactly_one. `exo` must contain every `b_j` (as `b_j` or `¬b_j`) plus at most
// one extra literal. Returns std::nullopt if `exo` does not match or a forced
// value is not an integer.
std::optional<std::vector<std::pair<int64_t, int>>> PulseValuesFromLinear(
    const RawTaskCollection::LinearValueEq& cand,
    const absl::flat_hash_map<int, int64_t>& var_coeff,
    absl::Span<const int> exo) {
  const int num_bools = cand.bool_terms.size();
  if (exo.size() < num_bools || exo.size() > num_bools + 1) return std::nullopt;
  // `base_const = Σ_{¬b_j ∈ exo} β_j`: the activity when all exo literals are
  // false, since then every negated `b_j` is 1.
  int num_matched = 0;
  int64_t base_const = 0;
  for (const int lit : exo) {
    const auto it = var_coeff.find(PositiveRef(lit));
    if (it == var_coeff.end()) continue;
    ++num_matched;
    if (RefIsPositive(lit)) continue;
    if (AddOverflows(base_const, it->second)) return std::nullopt;
    base_const += it->second;
  }
  if (num_matched != num_bools) return std::nullopt;

  std::vector<std::pair<int64_t, int>> value_lits;
  value_lits.reserve(exo.size());
  for (const int lit : exo) {
    const auto it = var_coeff.find(PositiveRef(lit));
    const int64_t c = it == var_coeff.end() ? 0 : it->second;
    // Making `lit` true flips its variable: `+c` if positive, `-c` if negated.
    const int64_t delta = RefIsPositive(lit) ? c : -c;
    if (AddOverflows(base_const, delta)) return std::nullopt;
    const int64_t active_sum = base_const + delta;
    if (SubOverflows(cand.rhs, active_sum)) return std::nullopt;
    const int64_t num = cand.rhs - active_sum;
    // `num == kint64min` is never a valid start value, and excluding it avoids
    // the undefined `kint64min / -1`.
    if (num == kint64min || num % cand.alpha != 0) return std::nullopt;
    value_lits.push_back({num / cand.alpha, lit});
  }
  return value_lits;
}

// Step 2A: Pulse tasks from `alpha * S_i + Σ_j β_j b_j = rhs` matched with an
// exactly_one over the `b_j` (Lemma 1(b), Example 1).
void DetectPulseTasksFromLinearValue(const RawTaskCollection& raw,
                                     const ExactlyOneIndex& exo_index,
                                     TaskRegistry* registry,
                                     TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1e-8}> timer(time_limit);
  for (const auto& cand : raw.linear_value_eqs) {
    if (time_limit->LimitReached()) return;
    if (registry->StartIsUsed(cand.p_var)) continue;
    const auto it_exo = exo_index.var_to_exos.find(cand.bool_terms[0].first);
    if (it_exo == exo_index.var_to_exos.end()) continue;
    const absl::flat_hash_map<int, int64_t> var_coeff(cand.bool_terms.begin(),
                                                      cand.bool_terms.end());
    for (const int ei : it_exo->second) {
      timer.Advance(exo_index.exos[ei].size());
      std::optional<std::vector<std::pair<int64_t, int>>> value_lits =
          PulseValuesFromLinear(cand, var_coeff, exo_index.exos[ei]);
      if (!value_lits.has_value()) continue;
      std::optional<TimeIndexedTask> task =
          MakePulseTask(cand.p_var, *std::move(value_lits));
      if (!task.has_value()) continue;
      registry->TryRegister(*std::move(task));
      break;
    }
  }
}

// Step 2B: Pulse tasks from `x_{i, t} ⇒ S_i = t` where the `x_{i, t}` form an
// exactly_one (Lemma 1(a)).
void DetectPulseTasksFromEnforcedEqualities(const RawTaskCollection& raw,
                                            const ExactlyOneIndex& exo_index,
                                            TaskRegistry* registry,
                                            TimeLimit* time_limit) {
  // `S_i -> [(x_{i, t}, t)]`.
  absl::flat_hash_map<int, std::vector<std::pair<int, int64_t>>>
      var_to_lit_vals;
  for (const auto& eq : raw.enforced_eqs) {
    if (!registry->StartIsUsed(eq.p_var)) {
      var_to_lit_vals[eq.p_var].push_back({eq.lit, eq.val});
    }
  }
  // Sorted for determinism, as the first claimant of an indicator wins.
  std::vector<int> start_vars;
  start_vars.reserve(var_to_lit_vals.size());
  for (const auto& [p_var, _] : var_to_lit_vals) start_vars.push_back(p_var);
  std::sort(start_vars.begin(), start_vars.end());

  DeterministicTimer<{.scale = 1e-8}> timer(time_limit);
  for (const int p_var : start_vars) {
    if (time_limit->LimitReached()) return;
    const std::vector<std::pair<int, int64_t>>& lit_vals =
        var_to_lit_vals.at(p_var);
    if (lit_vals.size() < 2) continue;
    const auto it_exo =
        exo_index.var_to_exos.find(PositiveRef(lit_vals[0].first));
    if (it_exo == exo_index.var_to_exos.end()) continue;
    // Keeps the first value per literal.
    const absl::flat_hash_map<int, int64_t> lit_val(lit_vals.begin(),
                                                    lit_vals.end());
    for (const int ei : it_exo->second) {
      const std::vector<int>& exo = exo_index.exos[ei];
      if (exo.size() > lit_vals.size()) continue;
      timer.Advance(exo.size());
      std::vector<std::pair<int64_t, int>> value_lits;
      value_lits.reserve(exo.size());
      for (const int lit : exo) {
        const auto vit = lit_val.find(lit);
        if (vit == lit_val.end()) break;
        value_lits.push_back({vit->second, lit});
      }
      if (value_lits.size() != exo.size()) continue;
      std::optional<TimeIndexedTask> task =
          MakePulseTask(p_var, std::move(value_lits));
      if (!task.has_value()) continue;
      registry->TryRegister(*std::move(task));
      break;
    }
  }
}

// Step 2C: Pulse tasks from the full value encodings `x_{i, t} ⇔ S_i = t`
// known by `PresolveContext` (e.g. created by `ExtractEncodingFromLinear()`).
// Here `T_i = dom(S_i)`.
void DetectPulseTasksFromFullEncodings(PresolveContext* context,
                                       TaskRegistry* registry,
                                       TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1e-8}> timer(time_limit,
                                            context->NumVariables());
  for (int var = 0; var < context->NumVariables(); ++var) {
    if (time_limit->LimitReached()) return;
    if (registry->StartIsUsed(var) ||
        context->GetAffineRelation(var).representative != var ||
        context->VariableWasRemoved(var) ||
        context->VariableIsNotUsedAnymore(var) || context->IsFixed(var) ||
        context->CanBeUsedAsLiteral(var) || !context->IsFullyEncoded(var)) {
      continue;
    }
    const Domain& dom = context->DomainOf(var);
    if (dom.Size() < 2 || dom.Size() > kMaxTaskDomainValues) continue;
    timer.Advance(dom.Size());
    std::vector<std::pair<int64_t, int>> value_lits;
    value_lits.reserve(dom.Size());
    for (const int64_t val : dom.Values()) {
      int lit = kNoLiteral;
      if (!context->HasVarValueEncoding(var, val, &lit) ||
          context->VariableWasRemoved(PositiveRef(lit)) ||
          context->VariableIsNotUsedAnymore(PositiveRef(lit)) ||
          context->IsFixed(PositiveRef(lit))) {
        break;
      }
      value_lits.push_back({val, lit});
    }
    if (value_lits.size() != dom.Size()) continue;
    std::optional<TimeIndexedTask> task =
        MakePulseTask(var, std::move(value_lits));
    if (task.has_value()) registry->TryRegister(*std::move(task));
  }
}

// Step 2D: Step tasks from reified bounds `y ⇒ S_i ≤ θ` and `¬y ⇒ S_i ≥ θ + 1`,
// i.e. `y ⇔ S_i ≤ θ` (Lemma 2(a)). Requires at least two such literals and,
// for every pair of consecutive values `v < v'` of `dom(S_i)`, a threshold
// `θ ∈ [v, v')`, so that the indicators separate all start values. Here
// `T_i = dom(S_i)`.
void DetectStepTasksFromReifiedBounds(const PresolveContext& context,
                                      const RawTaskCollection& raw,
                                      TaskRegistry* registry,
                                      TimeLimit* time_limit) {
  // `S_i -> lit -> (tightest lb, tightest ub)` implied by `lit`.
  absl::flat_hash_map<int,
                      absl::flat_hash_map<int, std::pair<int64_t, int64_t>>>
      var_lit_bounds;
  for (const auto& b : raw.enforced_bounds) {
    if (registry->StartIsUsed(b.p_var)) continue;
    auto& entry = var_lit_bounds[b.p_var]
                      .try_emplace(b.lit, kint64min, kint64max)
                      .first->second;
    if (b.is_ub) {
      entry.second = std::min(entry.second, b.bound);
    } else {
      entry.first = std::max(entry.first, b.bound);
    }
  }
  std::vector<int> start_vars;
  start_vars.reserve(var_lit_bounds.size());
  for (const auto& [p_var, _] : var_lit_bounds) start_vars.push_back(p_var);
  std::sort(start_vars.begin(), start_vars.end());

  DeterministicTimer<{.scale = 1e-8}> timer(time_limit,
                                            raw.enforced_bounds.size());
  for (const int p_var : start_vars) {
    if (time_limit->LimitReached()) return;
    if (registry->StartIsUsed(p_var)) continue;
    const Domain& dom = context.DomainOf(p_var);
    if (dom.Size() < 2 || dom.Size() > kMaxTaskDomainValues) continue;
    const auto& lit_map = var_lit_bounds.at(p_var);
    timer.Advance(lit_map.size() + dom.Size());

    // `(θ, y)` with `y ⇔ S_i ≤ θ`, at most one literal per variable.
    std::vector<std::pair<int64_t, int>> step_lits;
    for (const auto& [lit, bounds] : lit_map) {
      if (bounds.second == kint64max) continue;
      const auto neg_it = lit_map.find(NegatedRef(lit));
      if (neg_it == lit_map.end()) continue;
      if (neg_it->second.first == bounds.second + 1) {
        step_lits.push_back({bounds.second, lit});
      }
    }
    std::sort(step_lits.begin(), step_lits.end());
    absl::flat_hash_set<int> seen_vars;
    int new_size = 0;
    for (const auto& step_lit : step_lits) {
      if (!seen_vars.insert(PositiveRef(step_lit.second)).second) continue;
      step_lits[new_size++] = step_lit;
    }
    step_lits.resize(new_size);
    if (step_lits.size() < 2) continue;

    std::vector<int64_t> values;
    values.reserve(dom.Size());
    for (const int64_t v : dom.Values()) values.push_back(v);
    bool covers_all_gaps = true;
    int si = 0;
    for (int vi = 0; vi + 1 < values.size(); ++vi) {
      while (si < step_lits.size() && step_lits[si].first < values[vi]) ++si;
      if (si >= step_lits.size() || step_lits[si].first >= values[vi + 1]) {
        covers_all_gaps = false;
        break;
      }
    }
    if (!covers_all_gaps) continue;

    TimeIndexedTask task;
    task.kind = TiEncodingKind::kStep;
    task.start_var = p_var;
    task.values = std::move(values);
    task.entries.reserve(step_lits.size());
    for (const auto& [theta, lit] : step_lits) {
      task.entries.push_back({.lit = lit, .value = theta, .start_idx = -1});
    }
    registry->TryRegister(std::move(task));
  }
}

// Directed implication graph `a ⇒ b` over literals.
struct ImplicationGraph {
  // Sorted, duplicate-free successor lists.
  absl::flat_hash_map<int, std::vector<int>> successors;

  bool HasArc(int a, int b) const {
    const auto it = successors.find(a);
    return it != successors.end() &&
           std::binary_search(it->second.begin(), it->second.end(), b);
  }
};

// Builds the implication graph from the binary implications of Step 1, from
// size-2 `bool_or` (`a ∨ b` gives `¬a ⇒ b` and `¬b ⇒ a`) and from
// single-enforcement `bool_and` (`e ⇒ l` and `¬l ⇒ ¬e`).
ImplicationGraph BuildImplicationGraph(const PresolveContext& context,
                                       const RawTaskCollection& raw) {
  ImplicationGraph graph;
  const auto add_arc_and_contrapositive = [&graph](int a, int b) {
    graph.successors[a].push_back(b);
    graph.successors[NegatedRef(b)].push_back(NegatedRef(a));
  };
  // `binary_impls` already contains both directions.
  for (const auto& [a, b] : raw.binary_impls) graph.successors[a].push_back(b);
  for (const int c : context.ConstraintsOfType(ConstraintProto::kBoolOr)) {
    const auto& lits = context.Constraint(c).bool_or().literals();
    if (lits.size() != 2) continue;
    add_arc_and_contrapositive(NegatedRef(lits[0]), lits[1]);
  }
  for (const int c : context.ConstraintsOfType(ConstraintProto::kBoolAnd)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (ct.enforcement_literal_size() != 1) continue;
    for (const int l : ct.bool_and().literals()) {
      add_arc_and_contrapositive(ct.enforcement_literal(0), l);
    }
  }
  for (auto& [_, successors] : graph.successors) {
    gtl::STLSortAndRemoveDuplicates(&successors);
  }
  return graph;
}

// Orders the distinct literals `step_lits` into the chain `y_0 ⇒ y_1 ⇒ ... ⇒
// y_{K-1}` of Lemma 2(b). Uses the strict arcs `a ⇒ b` with `b ⇏ a` restricted
// to `step_lits`, and requires a unique source and a unique next literal at
// every step of the topological walk. Every consecutive pair of the returned
// chain is an arc of `graph`. Returns std::nullopt if no such unique chain
// exists. Runs in `O(K + Σ_{y ∈ step_lits} outdeg(y) · log)`.
std::optional<std::vector<int>> OrderStepChain(absl::Span<const int> step_lits,
                                               const ImplicationGraph& graph) {
  const int num_steps = step_lits.size();
  absl::flat_hash_map<int, int> index_of;
  for (int k = 0; k < num_steps; ++k) index_of[step_lits[k]] = k;
  std::vector<int> in_degree(num_steps, 0);
  std::vector<std::vector<int>> out(num_steps);
  for (int k = 0; k < num_steps; ++k) {
    const auto it = graph.successors.find(step_lits[k]);
    if (it == graph.successors.end()) continue;
    for (const int b : it->second) {
      const auto jt = index_of.find(b);
      if (jt == index_of.end() || jt->second == k) continue;
      if (graph.HasArc(b, step_lits[k])) continue;
      out[k].push_back(jt->second);
      ++in_degree[jt->second];
    }
  }
  int source = -1;
  for (int k = 0; k < num_steps; ++k) {
    if (in_degree[k] != 0) continue;
    if (source != -1) return std::nullopt;
    source = k;
  }
  if (source == -1) return std::nullopt;

  std::vector<int> chain;
  chain.reserve(num_steps);
  int cur = source;
  while (true) {
    chain.push_back(step_lits[cur]);
    int next = -1;
    for (const int j : out[cur]) {
      if (--in_degree[j] != 0) continue;
      if (next != -1) return std::nullopt;
      next = j;
    }
    if (chain.size() == num_steps) return chain;
    if (next == -1) return std::nullopt;
    cur = next;
  }
}

// Step 2E: Step tasks from `alpha * S_i + Σ_k β_k b_k = rhs` with
// `β_k = ±alpha` plus an implication chain over the step literals `y_k`
// (`y_k = b_k` if `β_k = alpha`, `y_k = ¬b_k` otherwise), see Lemma 2(b) and
// Example 2. Here `T_i = dom(S_i) = [θ_0, θ_0 + K]`.
void DetectStepTasksFromChains(const PresolveContext& context,
                               const RawTaskCollection& raw,
                               TaskRegistry* registry, TimeLimit* time_limit) {
  if (raw.linear_value_eqs.empty()) return;
  const ImplicationGraph graph = BuildImplicationGraph(context, raw);
  DeterministicTimer<{.scale = 1e-8}> timer(time_limit,
                                            graph.successors.size());
  for (const auto& cand : raw.linear_value_eqs) {
    if (time_limit->LimitReached()) return;
    if (registry->StartIsUsed(cand.p_var)) continue;
    const Domain& dom = context.DomainOf(cand.p_var);
    const int num_steps = cand.bool_terms.size();
    // A single interval with `K + 1` values has `t_max - t_min = K`, which is
    // the only case where `S_i + Σ_k y_k` can take every value exactly once.
    if (dom.NumIntervals() != 1 || dom.Size() != num_steps + 1 ||
        dom.Size() > kMaxTaskDomainValues) {
      continue;
    }
    timer.Advance(num_steps);
    // Rewrites the equation as `alpha * (S_i + Σ_k y_k) = rhs - base_const`.
    int64_t base_const = 0;
    std::vector<int> step_lits;
    step_lits.reserve(num_steps);
    for (const auto& [bvar, c] : cand.bool_terms) {
      if (c == cand.alpha) {
        step_lits.push_back(bvar);
        continue;
      }
      if (c != -cand.alpha || AddOverflows(base_const, c)) break;
      base_const += c;
      step_lits.push_back(NegatedRef(bvar));
    }
    if (step_lits.size() != num_steps) continue;
    if (SubOverflows(cand.rhs, base_const)) continue;
    // Requires `S_i + Σ_k y_k = t_max`.
    if (int64_t prod = 0; MulIntoOverflow(cand.alpha, dom.Max(), &prod) ||
                          cand.rhs - base_const != prod) {
      continue;
    }
    const std::optional<std::vector<int>> chain =
        OrderStepChain(step_lits, graph);
    if (!chain.has_value()) continue;

    const int64_t t_min = dom.Min();
    TimeIndexedTask task;
    task.kind = TiEncodingKind::kStep;
    task.start_var = cand.p_var;
    task.values.reserve(num_steps + 1);
    for (int k = 0; k <= num_steps; ++k) task.values.push_back(t_min + k);
    task.entries.reserve(num_steps);
    for (int k = 0; k < num_steps; ++k) {
      task.entries.push_back(
          {.lit = (*chain)[k], .value = t_min + k, .start_idx = -1});
    }
    registry->TryRegister(std::move(task));
  }
}

// `lit -> S -> (lb, ub)` with `lit ⇒ lb ≤ S ≤ ub` (tightest bounds).
using LitToVarBounds =
    absl::flat_hash_map<int,
                        absl::flat_hash_map<int, std::pair<int64_t, int64_t>>>;

// Lemma 3: returns the sorted `(t, u_{i, t})` pairs for the On/Off cardinality
// `Σ u ≥ p` (`p = card.min_active`) and the candidate start `S_i = start_var`
// with domain `s_dom`. Every literal must imply a window `[t - p + 1, t]` on
// `S_i`, possibly clipped at `min(dom(S_i))` or `max(dom(S_i))`. Returns
// std::nullopt if some literal does not, if two literals share an instant `t`,
// or if some `s ∈ dom(S_i)` has an instant in `{s, ..., s + p - 1}` without a
// literal.
std::optional<std::vector<std::pair<int64_t, int>>> MatchOnOffInstants(
    const RawTaskCollection::OnOffCard& card, int start_var,
    const Domain& s_dom, const LitToVarBounds& lit_to_var_bounds) {
  const int64_t p = card.min_active;
  const int64_t s_min = s_dom.Min();
  const int64_t s_max = s_dom.Max();
  if (AddOverflows(s_max, p - 1)) return std::nullopt;
  std::vector<std::pair<int64_t, int>> instant_lits;
  instant_lits.reserve(card.lits.size());
  for (const int u_lit : card.lits) {
    const auto uit = lit_to_var_bounds.find(u_lit);
    if (uit == lit_to_var_bounds.end()) return std::nullopt;
    const auto vit = uit->second.find(start_var);
    if (vit == uit->second.end()) return std::nullopt;
    const int64_t lb = std::max(vit->second.first, s_min);
    const int64_t ub = std::min(vit->second.second, s_max);
    if (lb > ub || SubOverflows(ub, lb)) return std::nullopt;
    const int64_t width = ub - lb + 1;
    int64_t t = 0;
    if (width == p) {
      t = ub;
    } else if (lb == s_min && ub < s_max && width < p) {
      t = ub;  // `[t - p + 1, t]` clipped at `s_min`.
    } else if (ub == s_max && lb > s_min && width < p) {
      t = lb + p - 1;  // `[t - p + 1, t]` clipped at `s_max`.
    } else {
      return std::nullopt;
    }
    instant_lits.push_back({t, u_lit});
  }
  std::sort(instant_lits.begin(), instant_lits.end());
  const int num_instants = instant_lits.size();
  for (int k = 1; k < num_instants; ++k) {
    if (instant_lits[k].first == instant_lits[k - 1].first) return std::nullopt;
  }
  // The instants are distinct sorted integers, so `{s, ..., s + p - 1}` is
  // covered iff the instants at positions `k` and `k + p - 1` are `s` and
  // `s + p - 1`, where `k` is the position of the first instant `≥ s`.
  for (const int64_t s : s_dom.Values()) {
    const int k = std::lower_bound(instant_lits.begin(), instant_lits.end(),
                                   std::make_pair(s, kint32min)) -
                  instant_lits.begin();
    if (k + p - 1 >= num_instants || instant_lits[k].first != s ||
        instant_lits[k + p - 1].first != s + p - 1) {
      return std::nullopt;
    }
  }
  return instant_lits;
}

// Step 2F: On/Off tasks (Lemma 3, Example 3). For each cardinality `Σ u ≥ p`,
// tries the start variables bounded by its first literal in increasing order
// and registers the first match. Here `T_i = dom(S_i)`.
void DetectOnOffTasks(const PresolveContext& context,
                      const RawTaskCollection& raw, TaskRegistry* registry,
                      TimeLimit* time_limit) {
  if (raw.linear_onoff_cards.empty()) return;
  LitToVarBounds lit_to_var_bounds;
  for (const auto& b : raw.enforced_bounds) {
    auto& entry = lit_to_var_bounds[b.lit]
                      .try_emplace(b.p_var, kint64min, kint64max)
                      .first->second;
    if (b.is_ub) {
      entry.second = std::min(entry.second, b.bound);
    } else {
      entry.first = std::max(entry.first, b.bound);
    }
  }

  DeterministicTimer<{.scale = 1e-8}> timer(time_limit,
                                            raw.enforced_bounds.size());
  std::vector<int> candidates;
  for (const auto& card : raw.linear_onoff_cards) {
    if (time_limit->LimitReached()) return;
    if (card.lits.size() < 2) continue;
    const auto it0 = lit_to_var_bounds.find(card.lits[0]);
    if (it0 == lit_to_var_bounds.end()) continue;
    candidates.clear();
    for (const auto& [var, _] : it0->second) candidates.push_back(var);
    std::sort(candidates.begin(), candidates.end());
    for (const int cand_var : candidates) {
      if (registry->StartIsUsed(cand_var)) continue;
      const Domain& s_dom = context.DomainOf(cand_var);
      if (s_dom.Size() < 2 || s_dom.Size() > kMaxTaskDomainValues) continue;
      timer.Advance(card.lits.size() + s_dom.Size());
      std::optional<std::vector<std::pair<int64_t, int>>> instant_lits =
          MatchOnOffInstants(card, cand_var, s_dom, lit_to_var_bounds);
      if (!instant_lits.has_value()) continue;

      TimeIndexedTask task;
      task.kind = TiEncodingKind::kOnOff;
      task.start_var = cand_var;
      task.onoff_p = card.min_active;
      task.values.reserve(s_dom.Size());
      for (const int64_t s : s_dom.Values()) task.values.push_back(s);
      task.entries.reserve(instant_lits->size());
      for (const auto& [t, u_lit] : *instant_lits) {
        task.entries.push_back({.lit = u_lit, .value = t, .start_idx = -1});
      }
      registry->TryRegister(std::move(task));
      break;
    }
  }
}

// Step 2 driver.
std::vector<TimeIndexedTask> BuildTimeIndexedTasks(PresolveContext* context,
                                                   const RawTaskCollection& raw,
                                                   TimeLimit* time_limit) {
  TaskRegistry registry;
  {
    const ExactlyOneIndex exo_index = BuildExactlyOneIndex(*context, raw);
    DetectPulseTasksFromLinearValue(raw, exo_index, &registry, time_limit);
    DetectPulseTasksFromEnforcedEqualities(raw, exo_index, &registry,
                                           time_limit);
  }
  DetectPulseTasksFromFullEncodings(context, &registry, time_limit);
  DetectStepTasksFromReifiedBounds(*context, raw, &registry, time_limit);
  DetectStepTasksFromChains(*context, raw, &registry, time_limit);
  DetectOnOffTasks(*context, raw, &registry, time_limit);
  return registry.Release();
}

// ----------------------------------------------------------------------------
// Step 3: Resource-row normalization (Lemma 4).
//
// Entering: the tasks of Step 2.
// Leaving: the normalized rows `Σ_i f_{r, i}(S_i) ≤ Cap'_r`, each given by its
// capacity `Cap'_r ≥ 1` and at least two windows `(i, d_{r, i}, W_{r, i})`. In
// Example 4 of the header, the row `amo(x_{A, 2}, ¬y_B)` leaves this step as
// `Cap' = 1` with windows `(A, 1, {2})` and `(B, 1, {2, 3})`.
// ----------------------------------------------------------------------------

// Window of task `i` in the normalized row `r`: `f_{r, i}(s) = demand` for
// `s ∈ W_{r, i} = {values[k] : begin_idx ≤ k < end_idx}` and 0 elsewhere on
// `T_i`.
struct TaskRowWindow {
  int task_id = -1;
  // `d_{r, i}`; 0 only for a task whose contribution is constant on `T_i`.
  int64_t demand = 0;
  int begin_idx = -1;
  int end_idx = -1;
  bool is_interior = false;  // `begin_idx > 0 && end_idx < |T_i|`.
  int64_t min_start = 0;     // `values[begin_idx]`.
  int64_t max_start = 0;     // `values[end_idx - 1]`.
};

struct NormalizedResourceRow {
  int ct_index = -1;
  int64_t cap = 0;  // `Cap'_r ≥ 1`.
  // At least two windows with `demand > 0`, sorted by distinct `task_id`.
  std::vector<TaskRowWindow> windows;
};

// One term `coeff * var` of a resource row, where `var` is an indicator
// variable of task `task_id`.
struct TaskTerm {
  int task_id;
  int var;
  int64_t coeff;
};

// Returns the events `(k, delta)`, sorted by `k ∈ [0, |T_i|)`, such that
// `g_{r, i}(values[k])` is the sum of the deltas of the events with index
// `≤ k`, where `g_{r, i}` is the contribution of the `(var, coeff)` terms of
// `task`. Each term adds `coeff` on the indices where its variable is 1.
std::vector<std::pair<int, int64_t>> ContributionEvents(
    const TimeIndexedTask& task,
    absl::Span<const std::pair<int, int64_t>> var_coeffs) {
  const int num_values = task.values.size();
  std::vector<std::pair<int, int64_t>> events;
  const auto add_on_range = [&](int begin, int end, int64_t c) {
    if (begin >= end) return;
    events.push_back({begin, c});
    if (end < num_values) events.push_back({end, -c});
  };
  for (const auto& [var, c] : var_coeffs) {
    const IndicatorEntry& entry = task.entries[task.pos_var_to_entry.at(var)];
    // `[lo, hi)`: indices of `T_i` where `entry.lit` is true.
    int lo = 0;
    int hi = 0;
    switch (task.kind) {
      case TiEncodingKind::kPulse:
        lo = entry.start_idx;
        hi = lo + 1;
        break;
      case TiEncodingKind::kStep:
        hi = std::upper_bound(task.values.begin(), task.values.end(),
                              entry.value) -
             task.values.begin();
        break;
      case TiEncodingKind::kOnOff:
        lo = std::lower_bound(task.values.begin(), task.values.end(),
                              entry.value - task.onoff_p + 1) -
             task.values.begin();
        hi = std::upper_bound(task.values.begin(), task.values.end(),
                              entry.value) -
             task.values.begin();
        break;
    }
    // `var = lit` if `lit` is positive, and `var = 1 - lit` otherwise.
    if (RefIsPositive(entry.lit)) {
      add_on_range(lo, hi, c);
    } else {
      add_on_range(0, lo, c);
      add_on_range(hi, num_values, c);
    }
  }
  std::sort(events.begin(), events.end());
  return events;
}

// Lemma 4: profiles `g_{r, i}(s)`, the contribution of the `(var, coeff)`
// terms of task `i` in row `r`, over `s ∈ T_i`, where every `var` is an
// indicator variable of `task`. On success, subtracts `c_{r, i} = min_s g_{r,
// i}(s)` from `*cap` (`Cap'_r`) and returns:
//   - a window with `demand = 0` when `g_{r, i}` is constant;
//   - otherwise the window where `g_{r, i} = c_{r, i} + d_{r, i}` with
//     `d_{r, i} > 0`, knowing that `g_{r, i} = c_{r, i}` elsewhere.
// Returns std::nullopt when `g_{r, i} - c_{r, i}` takes a value outside
// `{0, d_{r, i}}`, when the `d_{r, i}` region is not contiguous in `T_i`, or
// when a value is too large (see below). Runs in
// `O(m_{r, i} (log m_{r, i} + log |T_i|))` for `m_{r, i}` terms,
// independently of `|T_i|`.
std::optional<TaskRowWindow> EvaluateTaskWindowInRow(
    int task_id, const TimeIndexedTask& task,
    absl::Span<const std::pair<int, int64_t>> var_coeffs, int64_t* cap) {
  const int num_values = task.values.size();
  const std::vector<std::pair<int, int64_t>> events =
      ContributionEvents(task, var_coeffs);

  // Constant segments `[begin, next begin)` partitioning `[0, |T_i|)`. Values
  // are subset sums of row coefficients, which fit in an int64_t by model
  // validation, but partial sums of the events may not, hence `absl::int128`.
  struct Segment {
    int begin;
    absl::int128 value;
  };
  std::vector<Segment> segments;
  absl::int128 value = 0;
  absl::int128 min_value = 0;
  absl::int128 max_value = 0;
  for (int begin = 0, e = 0; begin < num_values;) {
    while (e < events.size() && events[e].first == begin) {
      value += events[e++].second;
    }
    if (segments.empty() || value < min_value) min_value = value;
    if (segments.empty() || value > max_value) max_value = value;
    segments.push_back({begin, value});
    begin = e < events.size() ? events[e].first : num_values;
  }
  // Keeps every value in `(kint64min / 2, kint64max / 2)`, so that
  // `d_{r, i} = max - min` fits in an int64_t.
  if (min_value <= kint64min / 2 || max_value >= kint64max / 2) {
    return std::nullopt;
  }
  const int64_t c_ri = static_cast<int64_t>(min_value);
  const int64_t d_ri = static_cast<int64_t>(max_value - min_value);
  if (SubOverflows(*cap, c_ri)) return std::nullopt;
  if (d_ri == 0) {
    *cap -= c_ri;
    return TaskRowWindow{.task_id = task_id, .demand = 0};
  }
  int begin_idx = -1;
  int end_idx = num_values;
  for (const Segment& segment : segments) {
    const absl::int128 normalized = segment.value - min_value;
    if (normalized == 0) {
      if (begin_idx != -1 && end_idx == num_values) end_idx = segment.begin;
    } else if (normalized == d_ri) {
      if (end_idx != num_values) return std::nullopt;  // Not contiguous.
      if (begin_idx == -1) begin_idx = segment.begin;
    } else {
      return std::nullopt;
    }
  }
  DCHECK_NE(begin_idx, -1);
  *cap -= c_ri;
  return TaskRowWindow{
      .task_id = task_id,
      .demand = d_ri,
      .begin_idx = begin_idx,
      .end_idx = end_idx,
      .is_interior = (begin_idx > 0 && end_idx < num_values),
      .min_start = task.values[begin_idx],
      .max_start = task.values[end_idx - 1],
  };
}

// Sorts `*terms` by task and returns the number of distinct tasks.
int SortTermsByTask(std::vector<TaskTerm>* terms) {
  std::sort(terms->begin(), terms->end(),
            [](const TaskTerm& a, const TaskTerm& b) {
              return std::tie(a.task_id, a.var) < std::tie(b.task_id, b.var);
            });
  int num_tasks = 0;
  for (int k = 0; k < terms->size(); ++k) {
    if (k == 0 || (*terms)[k].task_id != (*terms)[k - 1].task_id) ++num_tasks;
  }
  return num_tasks;
}

// Normalizes the row `Σ terms ≤ cap` (Lemma 4), where `terms` is sorted by
// task, and appends it to `*rows` if every task window is valid, `Cap'_r ≥ 1`
// and at least two tasks have `d_{r, i} > 0`.
bool AddNormalizedRow(int ct_index, absl::Span<const TaskTerm> terms,
                      int64_t cap, absl::Span<const TimeIndexedTask> tasks,
                      std::vector<NormalizedResourceRow>* rows) {
  NormalizedResourceRow row{.ct_index = ct_index, .cap = cap};
  std::vector<std::pair<int, int64_t>> var_coeffs;
  for (int begin = 0; begin < terms.size();) {
    const int task_id = terms[begin].task_id;
    var_coeffs.clear();
    int end = begin;
    for (; end < terms.size() && terms[end].task_id == task_id; ++end) {
      var_coeffs.push_back({terms[end].var, terms[end].coeff});
    }
    const std::optional<TaskRowWindow> window =
        EvaluateTaskWindowInRow(task_id, tasks[task_id], var_coeffs, &row.cap);
    if (!window.has_value()) return false;
    if (window->demand > 0) row.windows.push_back(*window);
    begin = end;
  }
  if (row.cap < 1 || row.windows.size() < 2) return false;
  rows->push_back(std::move(row));
  return true;
}

// Step 3 driver: profiles every unenforced `at_most_one` and every unenforced
// linear constraint whose variables are all task indicators and that touches
// at least two tasks. A linear constraint yields up to two rows (one per
// finite bound). An at_most_one with `num_neg` negated literals is the row
// `Σ_{pos} var - Σ_{neg} var ≤ 1 - num_neg`. Advances the deterministic time
// by the number of scanned terms.
std::vector<NormalizedResourceRow> CollectResourceRows(
    const PresolveContext& context, absl::Span<const TimeIndexedTask> tasks,
    const absl::flat_hash_map<int, int>& var_to_task,
    absl::flat_hash_set<int>* incomplete_cts, TimeLimit* time_limit) {
  std::vector<NormalizedResourceRow> rows;
  std::vector<TaskTerm> terms;
  DeterministicTimer<{.scale = 2e-8}> timer(time_limit);

  for (const int c : context.ConstraintsOfType(ConstraintProto::kAtMostOne)) {
    if (time_limit->LimitReached()) return rows;
    const ConstraintProto& ct = context.Constraint(c);
    const auto& lits = ct.at_most_one().literals();
    if (!ct.enforcement_literal().empty() || lits.size() < 2) continue;
    timer.Advance(lits.size());
    terms.clear();
    int64_t cap = 1;
    for (const int lit : lits) {
      const auto it = var_to_task.find(PositiveRef(lit));
      if (it == var_to_task.end()) break;
      const bool positive = RefIsPositive(lit);
      if (!positive) --cap;
      terms.push_back({it->second, PositiveRef(lit), positive ? 1 : -1});
    }
    if (terms.size() != lits.size()) continue;
    if (SortTermsByTask(&terms) < 2) continue;
    AddNormalizedRow(c, terms, cap, tasks, &rows);
  }

  for (const int c : context.ConstraintsOfType(ConstraintProto::kLinear)) {
    if (time_limit->LimitReached()) return rows;
    const ConstraintProto& ct = context.Constraint(c);
    const LinearConstraintProto& lin = ct.linear();
    if (HasEnforcementLiteral(ct) || lin.domain_size() != 2) continue;
    if (lin.vars_size() < 2) continue;
    timer.Advance(lin.vars_size());
    terms.clear();
    for (int i = 0; i < lin.vars_size(); ++i) {
      const auto it = var_to_task.find(lin.vars(i));
      if (it == var_to_task.end()) break;
      DCHECK_NE(lin.coeffs(i), kint64min);  // Rejected by model validation.
      terms.push_back({it->second, lin.vars(i), lin.coeffs(i)});
    }
    if (terms.size() != lin.vars_size()) continue;
    if (SortTermsByTask(&terms) < 2) continue;
    // Bounds near ±∞ or trivially satisfied by `[0, 1]` Booleans are skipped.
    int64_t min_bool_sum = 0;
    int64_t max_bool_sum = 0;
    for (const TaskTerm& term : terms) {
      if (term.coeff < 0) {
        min_bool_sum = CapAdd(min_bool_sum, term.coeff);
      } else {
        max_bool_sum = CapAdd(max_bool_sum, term.coeff);
      }
    }
    const int64_t ub = lin.domain(1);
    bool missing_side = false;
    if (ub < max_bool_sum && ub < kint64max / 2 && ub > kint64min / 2) {
      if (!AddNormalizedRow(c, terms, ub, tasks, &rows)) {
        missing_side = true;
      }
    }
    // `activity ≥ lb` is the row `-activity ≤ -lb`.
    const int64_t lb = lin.domain(0);
    if (lb > min_bool_sum && lb > kint64min / 2 && lb < kint64max / 2) {
      for (TaskTerm& term : terms) term.coeff = -term.coeff;
      if (!AddNormalizedRow(c, terms, -lb, tasks, &rows)) {
        missing_side = true;
      }
    }
    if (missing_side) incomplete_cts->insert(c);
  }
  return rows;
}

// ----------------------------------------------------------------------------
// Step 4: Clustering of rows with the same capacity.
//
// Entering: the normalized rows of Step 3, grouped by `Cap'_r`.
// Leaving: clusters of rows with the same capacity `Cap`, connected through
// shared tasks, that agree on `d_i = d_{r, i}` for every shared task. In
// Example 5 of the header, the four rows `r_0, ..., r_3` form one cluster
// with `d = (2, 2, 2)` and `Cap = 4`.
// ----------------------------------------------------------------------------

struct RowCluster {
  std::vector<int> rows;                          // Seed first.
  absl::flat_hash_map<int, int64_t> task_demand;  // `i -> d_i`.
};

// Greedily grows a cluster from row `seed`: repeatedly scans `candidate_rows`
// in order and adds every unused row that shares at least one task with the
// cluster and agrees with it on `d_{r, i}` for every shared task, until a full
// scan adds nothing. Marks the added rows in `*row_used`. Each scan costs the
// total number of windows of the candidate rows, and there are at most
// `|candidate_rows| + 1` scans. Stops early, returning a partial cluster, when
// the time limit is reached.
RowCluster GrowCluster(int seed, absl::Span<const int> candidate_rows,
                       absl::Span<const NormalizedResourceRow> rows,
                       std::vector<bool>* row_used, TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1e-8}> timer(time_limit);
  RowCluster cluster;
  (*row_used)[seed] = true;
  cluster.rows.push_back(seed);
  for (const TaskRowWindow& w : rows[seed].windows) {
    cluster.task_demand[w.task_id] = w.demand;
  }
  bool changed = true;
  while (changed && !time_limit->LimitReached()) {
    changed = false;
    for (const int ri : candidate_rows) {
      if ((*row_used)[ri]) continue;
      timer.Advance(rows[ri].windows.size());
      bool shares_task = false;
      bool compatible = true;
      for (const TaskRowWindow& w : rows[ri].windows) {
        const auto it = cluster.task_demand.find(w.task_id);
        if (it == cluster.task_demand.end()) continue;
        shares_task = true;
        if (it->second != w.demand) {
          compatible = false;
          break;
        }
      }
      if (!shares_task || !compatible) continue;
      (*row_used)[ri] = true;
      cluster.rows.push_back(ri);
      for (const TaskRowWindow& w : rows[ri].windows) {
        cluster.task_demand[w.task_id] = w.demand;
      }
      changed = true;
    }
  }
  return cluster;
}

// ----------------------------------------------------------------------------
// Step 5: Duration inference (heuristic, not needed for soundness).
//
// Entering: one cluster.
// Leaving: `p_i ≥ 1` for the tasks of the cluster where it can be inferred. In
// Example 1 / Example 4 of the header, the interior window `{1, 2}` gives
// `p_i = 2 - 1 + 1 = 2`.
// ----------------------------------------------------------------------------

// Infers `p_i` for every task of `cluster`: `onoff_p` for On/Off tasks;
// otherwise the smallest span `max_start - min_start + step` over the interior
// windows of the cluster rows, or the largest span over the boundary windows
// if there is no interior window, where `step` is the gap from the window to
// the next value of `T_i` (or to the previous one at the end of `T_i`, or 1 if
// the window covers `T_i`). Any value is sound since Step 6 verifies it.
absl::flat_hash_map<int, int64_t> InferDurations(
    const RowCluster& cluster, absl::Span<const TimeIndexedTask> tasks,
    absl::Span<const NormalizedResourceRow> rows) {
  // `i -> (smallest interior span, largest boundary span)`.
  absl::flat_hash_map<int, std::pair<int64_t, int64_t>> spans;
  for (const int ri : cluster.rows) {
    for (const TaskRowWindow& w : rows[ri].windows) {
      const TimeIndexedTask& task = tasks[w.task_id];
      if (task.kind == TiEncodingKind::kOnOff) continue;
      const int num_values = task.values.size();
      int64_t step = 1;
      if (w.end_idx < num_values) {
        step = task.values[w.end_idx] - task.values[w.end_idx - 1];
      } else if (w.begin_idx > 0) {
        step = task.values[w.begin_idx] - task.values[w.begin_idx - 1];
      }
      const int64_t span = (w.max_start - w.min_start) + step;
      DCHECK_GE(span, 1);
      auto& [best_interior, best_boundary] =
          spans.try_emplace(w.task_id, kint64max, 0).first->second;
      if (w.is_interior) {
        best_interior = std::min(best_interior, span);
      } else {
        best_boundary = std::max(best_boundary, span);
      }
    }
  }
  absl::flat_hash_map<int, int64_t> task_p;
  for (const auto& [tid, _] : cluster.task_demand) {
    if (tasks[tid].kind == TiEncodingKind::kOnOff) {
      task_p[tid] = tasks[tid].onoff_p;
      continue;
    }
    const auto it = spans.find(tid);
    if (it == spans.end()) continue;
    const auto [best_interior, best_boundary] = it->second;
    const int64_t p = best_interior < kint64max ? best_interior : best_boundary;
    if (p >= 1) task_p[tid] = p;
  }
  return task_p;
}

// ----------------------------------------------------------------------------
// Step 6: Contested-instant verification (Lemma 5).
//
// Entering: one cluster, the selected tasks `I` (sorted) and their `p_i`.
// Leaving: whether `cumulative(I, d, Cap)` is implied by the cluster rows. In
// Example 5 of the header, every `t ∈ U = {0, 1, 2}` is contested and covered
// by `r_t`.
// ----------------------------------------------------------------------------

// Returns true iff at least one instant `t ∈ U = ∪_{i ∈ I} T_i` is contested
// and every contested instant is covered by a row of `cluster` (Lemma 5).
// Returns false when the time limit is reached.
bool IsKnapsackImplied(absl::Span<const int64_t> e, int64_t cap_ex,
                       absl::Span<const int64_t> d, int64_t cap_new);

bool VerifyContestedInstants(absl::Span<const int> active_tids,
                             const absl::flat_hash_map<int, int64_t>& task_p,
                             const RowCluster& cluster, int64_t cap,
                             absl::Span<const TimeIndexedTask> tasks,
                             absl::Span<const NormalizedResourceRow> rows,
                             absl::Span<const std::vector<int>> task_to_rows,
                             TimeLimit* time_limit) {
  std::vector<int64_t> instants;
  for (const int tid : active_tids) {
    instants.insert(instants.end(), tasks[tid].values.begin(),
                    tasks[tid].values.end());
  }
  gtl::STLSortAndRemoveDuplicates(&instants);

  DeterministicTimer<{.scale = 1e-8}> timer(time_limit);
  int num_contested = 0;
  // `(i, lo, hi)`: `A_i(t) = {values[k] : lo ≤ k < hi}` is not empty.
  std::vector<std::tuple<int, int, int>> needed;
  for (const int64_t t : instants) {
    if (time_limit->LimitReached()) return false;
    timer.Advance(active_tids.size());
    // Saturated: a saturated sum is > `cap` anyway.
    int64_t sum_demands = 0;
    needed.clear();
    for (const int tid : active_tids) {
      const int64_t p_i = task_p.at(tid);
      const std::vector<int64_t>& values = tasks[tid].values;
      const int lo =
          std::lower_bound(values.begin(), values.end(), t - p_i + 1) -
          values.begin();
      const int hi =
          std::upper_bound(values.begin(), values.end(), t) - values.begin();
      if (lo >= hi) continue;
      sum_demands = CapAdd(sum_demands, cluster.task_demand.at(tid));
      needed.push_back({tid, lo, hi});
    }
    if (sum_demands <= cap) continue;
    ++num_contested;

    // Is there a row `r` with `A_i(t) ⊆ W_{r, i}` and `d_{r, i} ≥ d_i` for all
    // `i ∈ N(t)`? Both `needed` and the windows are sorted by task.
    bool instant_covered = false;
    for (const int ri : cluster.rows) {
      const std::vector<TaskRowWindow>& windows = rows[ri].windows;
      if (windows.size() < needed.size()) continue;
      timer.Advance(windows.size());
      bool covers = true;
      int wi = 0;
      for (const auto& [tid, need_lo, need_hi] : needed) {
        while (wi < windows.size() && windows[wi].task_id < tid) ++wi;
        if (wi >= windows.size() || windows[wi].task_id != tid ||
            windows[wi].demand < cluster.task_demand.at(tid) ||
            windows[wi].begin_idx > need_lo || windows[wi].end_idx < need_hi) {
          covers = false;
          break;
        }
      }
      if (covers) {
        instant_covered = true;
        break;
      }
    }
    if (!instant_covered && !needed.empty()) {
      // Fallback: check any row `r` (possibly GCD-divided or strengthened into
      // `at_most_one`) touching `needed[0]` that covers `A_i(t) ⊆ W_{r, i}`
      // for all `i ∈ N(t)` and knapsack-implies `Σ_{N(t)} d_i ≤ cap`.
      const int first_tid = std::get<0>(needed[0]);
      std::vector<int64_t> row_d;
      std::vector<int64_t> cl_d;
      row_d.reserve(needed.size());
      cl_d.reserve(needed.size());
      for (const int ri : task_to_rows[first_tid]) {
        const std::vector<TaskRowWindow>& windows = rows[ri].windows;
        if (windows.size() < needed.size()) continue;
        timer.Advance(windows.size());
        row_d.clear();
        cl_d.clear();
        bool covers = true;
        int wi = 0;
        for (const auto& [tid, need_lo, need_hi] : needed) {
          while (wi < windows.size() && windows[wi].task_id < tid) ++wi;
          if (wi >= windows.size() || windows[wi].task_id != tid ||
              windows[wi].begin_idx > need_lo ||
              windows[wi].end_idx < need_hi) {
            covers = false;
            break;
          }
          row_d.push_back(windows[wi].demand);
          cl_d.push_back(cluster.task_demand.at(tid));
        }
        if (covers && IsKnapsackImplied(row_d, rows[ri].cap, cl_d, cap)) {
          instant_covered = true;
          break;
        }
      }
    }
    if (!instant_covered) return false;
  }
  return num_contested > 0;
}

// ----------------------------------------------------------------------------
// Step 7: Dominance check and emission (Lemmas 6 and 7).
//
// Entering: a verified task set `I` with `(S_i, p_i, d_i)` and `Cap`.
// Leaving: new `kInterval` constraints and one `kNoOverlap` (Lemma 6) or
// `kCumulative`, unless an existing constraint already implies it (Lemma 7).
// Example 5 of the header emits `cumulative` (`2 + 2 ≤ 4`) and Example 6 emits
// `no_overlap` (`3 + 3 > 5`).
// ----------------------------------------------------------------------------

// A candidate task `(S_i, p_i, d_i)`.
struct ResourceItem {
  int start_var;
  int64_t size;
  int64_t demand;
};

// Returns `(var, offset)` when `expr = var + offset`, with `var = -1` when
// `expr` is constant, and std::nullopt for any other form.
std::optional<std::pair<int, int64_t>> AsUnitAffine(
    const LinearExpressionProto& expr) {
  if (expr.vars().empty()) return std::make_pair(-1, expr.offset());
  if (expr.vars_size() == 1 && expr.coeffs(0) == 1) {
    return std::make_pair(expr.vars(0), expr.offset());
  }
  return std::nullopt;
}

// Returns `(S, q)` when `interval` is unenforced with start `S + 0` and
// constant size `q`, and std::nullopt otherwise.
std::optional<std::pair<int, int64_t>> AsFixedSizeInterval(
    const ConstraintProto& interval) {
  if (HasEnforcementLiteral(interval)) return std::nullopt;
  const auto start = AsUnitAffine(interval.interval().start());
  const auto size = AsUnitAffine(interval.interval().size());
  if (!start.has_value() || start->first == -1 || start->second != 0 ||
      !size.has_value() || size->first != -1) {
    return std::nullopt;
  }
  return std::make_pair(start->first, size->second);
}

// Lemma 7(b): returns true if every subset `X` of the items with
// `Σ_{X} e_j ≤ cap_ex` also satisfies `Σ_{X} d_j ≤ cap_new`. Uses the ratio
// test `e_j * cap_new ≥ d_j * cap_ex` for all `j`, then an exact depth-first
// search for a counterexample on small instances. Returns false
// (conservatively, the new constraint is then emitted) when the search is too
// large.
bool IsKnapsackImplied(absl::Span<const int64_t> e, int64_t cap_ex,
                       absl::Span<const int64_t> d, int64_t cap_new) {
  // Limits of the exact fallback search.
  constexpr int kMaxKnapsackItems = 20;
  constexpr int kMaxKnapsackNodes = 1024;
  const int n = e.size();
  bool ratio_dominates = true;
  for (int j = 0; j < n; ++j) {
    int64_t lhs = 0;
    int64_t rhs = 0;
    if (MulIntoOverflow(e[j], cap_new, &lhs) ||
        MulIntoOverflow(d[j], cap_ex, &rhs) || lhs < rhs) {
      ratio_dominates = false;
      break;
    }
  }
  if (ratio_dominates) return true;
  if (n > kMaxKnapsackItems) return false;
  std::vector<int64_t> suffix_d(n + 1, 0);
  for (int j = n - 1; j >= 0; --j) suffix_d[j] = CapAdd(suffix_d[j + 1], d[j]);
  int num_nodes = 0;
  bool budget_exceeded = false;
  const auto has_counterexample = [&](auto& self, int j, int64_t sum_e,
                                      int64_t sum_d) -> bool {
    if (sum_d > cap_new) return true;
    if (j == n || CapAdd(sum_d, suffix_d[j]) <= cap_new) return false;
    if (++num_nodes > kMaxKnapsackNodes) {
      budget_exceeded = true;
      return false;
    }
    if (sum_e + e[j] <= cap_ex &&
        self(self, j + 1, sum_e + e[j], CapAdd(sum_d, d[j]))) {
      return true;
    }
    return !budget_exceeded && self(self, j + 1, sum_e, sum_d);
  };
  const bool found = has_counterexample(has_counterexample, 0, 0, 0);
  return !found && !budget_exceeded;
}

// Lemma 7(a): returns true if an unenforced existing `no_overlap` contains,
// for every item, an interval `[S_i, S_i + q)` with `q ≥ p_i`.
bool IsCoveredByExistingNoOverlap(const PresolveContext& context,
                                  absl::Span<const ResourceItem> items,
                                  TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1e-8}> timer(time_limit);
  for (const int c : context.ConstraintsOfType(ConstraintProto::kNoOverlap)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;
    if (ct.no_overlap().intervals_size() < items.size()) continue;
    timer.Advance(ct.no_overlap().intervals_size());
    // `S -> smallest q` among the intervals of `ct` starting at `S`.
    absl::flat_hash_map<int, int64_t> min_size;
    bool ok = true;
    for (const int idx : ct.no_overlap().intervals()) {
      const auto interval = AsFixedSizeInterval(context.Constraint(idx));
      if (!interval.has_value()) {
        ok = false;
        break;
      }
      const auto [it, inserted] = min_size.insert(*interval);
      if (!inserted) it->second = std::min(it->second, interval->second);
    }
    if (!ok) continue;
    bool all_covered = true;
    for (const ResourceItem& item : items) {
      const auto it = min_size.find(item.start_var);
      if (it == min_size.end() || it->second < item.size) {
        all_covered = false;
        break;
      }
    }
    if (all_covered) return true;
  }
  return false;
}

// Lemma 7(b): returns true if an unenforced existing `cumulative` with
// constant capacity `cap_ex > 0` contains, for every item, an interval
// `[S_i, S_i + q)` with `q ≥ p_i` and constant demand `e_i` such that the
// knapsack implication of `IsKnapsackImplied()` holds.
bool IsCoveredByExistingCumulative(const PresolveContext& context, int64_t cap,
                                   absl::Span<const ResourceItem> items,
                                   TimeLimit* time_limit) {
  DeterministicTimer<{.scale = 1e-8}> timer(time_limit);
  for (const int c : context.ConstraintsOfType(ConstraintProto::kCumulative)) {
    const ConstraintProto& ct = context.Constraint(c);
    if (HasEnforcementLiteral(ct)) continue;
    const CumulativeConstraintProto& cumulative = ct.cumulative();
    if (!cumulative.capacity().vars().empty()) continue;
    const int64_t cap_ex = cumulative.capacity().offset();
    if (cap_ex <= 0 || cumulative.intervals_size() < items.size()) continue;
    timer.Advance(cumulative.intervals_size());
    // `S -> (q, e)` for the first interval of `ct` starting at `S`.
    absl::flat_hash_map<int, std::pair<int64_t, int64_t>> by_start;
    bool ok = true;
    for (int k = 0; k < cumulative.intervals_size(); ++k) {
      const auto interval =
          AsFixedSizeInterval(context.Constraint(cumulative.intervals(k)));
      const auto demand = AsUnitAffine(cumulative.demands(k));
      if (!interval.has_value() || !demand.has_value() || demand->first != -1) {
        ok = false;
        break;
      }
      by_start.insert({interval->first, {interval->second, demand->second}});
    }
    if (!ok) continue;
    std::vector<int64_t> e;
    std::vector<int64_t> d;
    e.reserve(items.size());
    d.reserve(items.size());
    for (const ResourceItem& item : items) {
      const auto it = by_start.find(item.start_var);
      if (it == by_start.end() || it->second.first < item.size) break;
      e.push_back(it->second.second);
      d.push_back(item.demand);
    }
    if (e.size() != items.size()) continue;
    if (IsKnapsackImplied(e, cap_ex, d, cap)) return true;
  }
  return false;
}

// Adds one interval `[S_i, S_i + p_i)` per item and a `kNoOverlap` over them
// (if `emit_no_overlap`), or a `kCumulative` with demands `d_i` and capacity
// `cap`.
void EmitResource(absl::Span<const ResourceItem> items, int64_t cap,
                  bool emit_no_overlap, PresolveContext* context) {
  std::vector<int> interval_indices;
  interval_indices.reserve(items.size());
  for (const ResourceItem& item : items) {
    const int interval_index = context->NumConstraints();
    context->AddConstraint([&](ConstraintProto* new_ct) {
      IntervalConstraintProto* interval = new_ct->mutable_interval();
      interval->mutable_start()->add_vars(item.start_var);
      interval->mutable_start()->add_coeffs(1);
      interval->mutable_size()->set_offset(item.size);
      interval->mutable_end()->add_vars(item.start_var);
      interval->mutable_end()->add_coeffs(1);
      interval->mutable_end()->set_offset(item.size);
    });
    interval_indices.push_back(interval_index);
  }
  if (emit_no_overlap) {
    context->AddConstraint([&](ConstraintProto* new_ct) {
      NoOverlapConstraintProto* no_overlap = new_ct->mutable_no_overlap();
      for (const int idx : interval_indices) no_overlap->add_intervals(idx);
    });
    context->UpdateRuleStats("no_overlap: detected from time-indexed encoding");
    return;
  }
  context->AddConstraint([&](ConstraintProto* new_ct) {
    CumulativeConstraintProto* cumulative = new_ct->mutable_cumulative();
    cumulative->mutable_capacity()->set_offset(cap);
    for (int k = 0; k < interval_indices.size(); ++k) {
      cumulative->add_intervals(interval_indices[k]);
      cumulative->add_demands()->set_offset(items[k].demand);
    }
  });
  context->UpdateRuleStats("cumulative: detected from time-indexed encoding");
}

struct CoveredResource {
  bool is_no_overlap = false;
  int64_t cap = 0;
  // `tid -> (duration p_i, demand d_i)` for every task in the emitted or
  // existing covering `kNoOverlap`/`kCumulative`.
  absl::flat_hash_map<int, std::pair<int64_t, int64_t>> task_to_dur_demand;
};

// Returns true iff `row` is implied by some resource in `covered_resources`.
bool IsResourceRowCovered(const NormalizedResourceRow& row,
                          absl::Span<const CoveredResource> covered_resources) {
  for (const CoveredResource& res : covered_resources) {
    if (!res.is_no_overlap && res.cap > row.cap) continue;
    int64_t t_lo = kint64min;
    int64_t t_hi = kint64max;
    bool all_tasks_covered = true;
    for (const TaskRowWindow& w : row.windows) {
      const auto it = res.task_to_dur_demand.find(w.task_id);
      if (it == res.task_to_dur_demand.end()) {
        all_tasks_covered = false;
        break;
      }
      const int64_t dur = it->second.first;
      const int64_t dem = it->second.second;
      if (res.is_no_overlap ? (w.demand > row.cap) : (w.demand > dem)) {
        all_tasks_covered = false;
        break;
      }
      if (w.min_start > kint64max - (dur - 1)) {
        all_tasks_covered = false;
        break;
      }
      t_lo = std::max(t_lo, w.max_start);
      t_hi = std::min(t_hi, w.min_start + dur - 1);
      if (t_lo > t_hi) {
        all_tasks_covered = false;
        break;
      }
    }
    if (all_tasks_covered) return true;
  }
  return false;
}

// Returns `[lo, hi)` of indices in `task.values` where `lit` is true.
std::pair<int, int> LiteralTrueIndexRange(const TimeIndexedTask& task,
                                          const IndicatorEntry& entry) {
  const int num_values = task.values.size();
  switch (task.kind) {
    case TiEncodingKind::kPulse:
      return {entry.start_idx, entry.start_idx + 1};
    case TiEncodingKind::kStep: {
      const int hi = std::upper_bound(task.values.begin(), task.values.end(),
                                      entry.value) -
                     task.values.begin();
      return {0, hi};
    }
    case TiEncodingKind::kOnOff: {
      const int lo = std::lower_bound(task.values.begin(), task.values.end(),
                                      entry.value - task.onoff_p + 1) -
                     task.values.begin();
      const int hi = std::upper_bound(task.values.begin(), task.values.end(),
                                      entry.value) -
                     task.values.begin();
      return {lo, hi};
    }
  }
  return {0, num_values};
}

// Adds `+delta` on the indices `k ∈ [0, |T_i|)` where `lit` is true, using a
// difference array `diff` of size `|T_i| + 1`.
void AddLiteralDiff(const TimeIndexedTask& task, int lit, int64_t delta,
                    std::vector<int64_t>* diff) {
  const IndicatorEntry& entry =
      task.entries[task.pos_var_to_entry.at(PositiveRef(lit))];
  const auto [lo, hi] = LiteralTrueIndexRange(task, entry);
  if (lit == entry.lit) {
    if (lo < hi) {
      (*diff)[lo] += delta;
      (*diff)[hi] -= delta;
    }
  } else {
    (*diff)[0] += delta;
    (*diff)[task.values.size()] -= delta;
    if (lo < hi) {
      (*diff)[lo] -= delta;
      (*diff)[hi] += delta;
    }
  }
}

// Returns true iff every variable in `ct` belongs to `task`'s indicators or
// `task.start_var`, and `ct` holds for every `s ∈ task.values` under the
// indicator definitions.
bool IsSingleTaskConstraintImplied(const PresolveContext& context,
                                   const TimeIndexedTask& task, int ct_index) {
  const ConstraintProto& ct = context.Constraint(ct_index);
  const int num_values = task.values.size();
  const auto is_task_var = [&](int ref) {
    const int var = PositiveRef(ref);
    return var == task.start_var || task.pos_var_to_entry.contains(var);
  };

  for (const int enf : ct.enforcement_literal()) {
    if (!is_task_var(enf) || PositiveRef(enf) == task.start_var) return false;
  }

  // Compute `enforced[k]` iff all enforcement literals hold at `values[k]`.
  std::vector<int64_t> enf_diff(num_values + 1, 0);
  const int num_enfs = ct.enforcement_literal_size();
  for (const int enf : ct.enforcement_literal()) {
    AddLiteralDiff(task, enf, 1, &enf_diff);
  }
  auto is_enforced_at = [&](int k, int64_t& running_enf) {
    running_enf += enf_diff[k];
    return running_enf == num_enfs;
  };

  switch (ct.constraint_case()) {
    case ConstraintProto::kBoolOr:
    case ConstraintProto::kAtMostOne:
    case ConstraintProto::kExactlyOne: {
      const auto& lits =
          ct.constraint_case() == ConstraintProto::kBoolOr
              ? ct.bool_or().literals()
              : (ct.constraint_case() == ConstraintProto::kAtMostOne
                     ? ct.at_most_one().literals()
                     : ct.exactly_one().literals());
      std::vector<int64_t> count_diff(num_values + 1, 0);
      for (const int lit : lits) {
        if (!is_task_var(lit) || PositiveRef(lit) == task.start_var) {
          return false;
        }
        AddLiteralDiff(task, lit, 1, &count_diff);
      }
      int64_t running_enf = 0;
      int64_t running_cnt = 0;
      for (int k = 0; k < num_values; ++k) {
        running_cnt += count_diff[k];
        if (!is_enforced_at(k, running_enf)) continue;
        if (ct.constraint_case() == ConstraintProto::kBoolOr &&
            running_cnt < 1) {
          return false;
        }
        if (ct.constraint_case() == ConstraintProto::kAtMostOne &&
            running_cnt > 1) {
          return false;
        }
        if (ct.constraint_case() == ConstraintProto::kExactlyOne &&
            running_cnt != 1) {
          return false;
        }
      }
      return true;
    }
    case ConstraintProto::kBoolAnd: {
      const auto& lits = ct.bool_and().literals();
      std::vector<int64_t> count_diff(num_values + 1, 0);
      for (const int lit : lits) {
        if (!is_task_var(lit) || PositiveRef(lit) == task.start_var) {
          return false;
        }
        AddLiteralDiff(task, lit, 1, &count_diff);
      }
      int64_t running_enf = 0;
      int64_t running_cnt = 0;
      for (int k = 0; k < num_values; ++k) {
        running_cnt += count_diff[k];
        if (is_enforced_at(k, running_enf) && running_cnt != lits.size()) {
          return false;
        }
      }
      return true;
    }
    case ConstraintProto::kLinear: {
      const LinearConstraintProto& lin = ct.linear();
      std::vector<int64_t> act_diff(num_values + 1, 0);
      int64_t start_coeff = 0;
      for (int i = 0; i < lin.vars_size(); ++i) {
        const int var = lin.vars(i);
        if (!is_task_var(var)) return false;
        if (var == task.start_var) {
          start_coeff += lin.coeffs(i);
        } else {
          AddLiteralDiff(task, var, lin.coeffs(i), &act_diff);
        }
      }
      const Domain rhs = ReadDomainFromProto(lin);
      int64_t running_enf = 0;
      int64_t running_act = 0;
      for (int k = 0; k < num_values; ++k) {
        running_act += act_diff[k];
        if (!is_enforced_at(k, running_enf)) continue;
        absl::int128 total = running_act;
        if (start_coeff != 0) {
          total += static_cast<absl::int128>(start_coeff) * task.values[k];
        }
        if (total < kint64min || total > kint64max ||
            !rhs.Contains(static_cast<int64_t>(total))) {
          return false;
        }
      }
      return true;
    }
    default:
      return false;
  }
}

Domain IndicatorEntryStartDomain(const TimeIndexedTask& task,
                                 const IndicatorEntry& entry) {
  switch (task.kind) {
    case TiEncodingKind::kPulse:
      return Domain(entry.value);
    case TiEncodingKind::kStep:
      return Domain(kint64min, entry.value);
    case TiEncodingKind::kOnOff:
      return Domain(entry.value - task.onoff_p + 1, entry.value);
  }
  return Domain::AllValues();
}

// Removes indicator Booleans and their defining/covered-resource constraints
// for tasks whose indicator variables are only used in single-task implied
// constraints and covered resource rows.
FeasibilityStatus RemoveCoveredTimeIndexedEncodings(
    absl::Span<const TimeIndexedTask> tasks,
    absl::Span<const NormalizedResourceRow> rows,
    const absl::flat_hash_set<int>& incomplete_cts,
    absl::Span<const CoveredResource> covered_resources,
    PresolveContext* context, TimeLimit* time_limit) {
  if (covered_resources.empty() ||
      context->params().keep_all_feasible_solutions_in_presolve() ||
      context->params().keep_symmetry_in_presolve() ||
      context->params().search_branching() == SatParameters::FIXED_SEARCH) {
    return kOk;
  }

  // A resource constraint `c` is covered iff it is not in `incomplete_cts` and
  // every normalized row generated from `c` is covered.
  absl::flat_hash_map<int, bool> ct_covered;
  for (const NormalizedResourceRow& row : rows) {
    if (incomplete_cts.contains(row.ct_index)) continue;
    const bool cov = IsResourceRowCovered(row, covered_resources);
    auto [it, inserted] = ct_covered.try_emplace(row.ct_index, cov);
    if (!inserted) it->second = it->second && cov;
  }
  absl::flat_hash_set<int> covered_cts;
  for (const auto& [c, cov] : ct_covered) {
    if (cov) covered_cts.insert(c);
  }
  if (covered_cts.empty()) return kOk;

  const int num_tasks = tasks.size();
  std::vector<bool> task_removable(num_tasks, false);
  for (const CoveredResource& res : covered_resources) {
    for (const auto& [tid, _] : res.task_to_dur_demand) {
      task_removable[tid] = true;
    }
  }

  const std::vector<bool> search_vars = MarkSearchStrategyVariables(*context);
  std::vector<std::vector<int>> task_single_cts(num_tasks);
  std::vector<std::vector<int>> task_resource_cts(num_tasks);
  absl::flat_hash_map<int, std::vector<int>> resource_ct_to_tasks;

  for (int tid = 0; tid < num_tasks; ++tid) {
    if (!task_removable[tid]) continue;
    const TimeIndexedTask& task = tasks[tid];
    absl::flat_hash_set<int> seen_cts;
    for (const auto& [bvar, _] : task.pos_var_to_entry) {
      if (bvar < search_vars.size() && search_vars[bvar]) {
        task_removable[tid] = false;
        break;
      }
      for (const int c : context->VarToConstraints(bvar)) {
        if (c < 0) {
          task_removable[tid] = false;
          break;
        }
        seen_cts.insert(c);
      }
      if (!task_removable[tid]) break;
    }
    if (!task_removable[tid]) continue;

    for (const int c : seen_cts) {
      if (covered_cts.contains(c)) {
        task_resource_cts[tid].push_back(c);
        resource_ct_to_tasks[c].push_back(tid);
      } else if (IsSingleTaskConstraintImplied(*context, task, c)) {
        task_single_cts[tid].push_back(c);
      } else {
        task_removable[tid] = false;
        break;
      }
    }
    if (task_resource_cts[tid].empty()) task_removable[tid] = false;
  }

  // Fixpoint: a covered resource constraint is only removable if ALL tasks in
  // it are removable; if any resource constraint is kept, all tasks touching
  // it become non-removable.
  bool changed = true;
  while (changed) {
    changed = false;
    for (const int c : covered_cts) {
      const auto it = resource_ct_to_tasks.find(c);
      if (it == resource_ct_to_tasks.end()) continue;
      bool all_rem = true;
      for (const int tid : it->second) {
        if (!task_removable[tid]) {
          all_rem = false;
          break;
        }
      }
      if (!all_rem) {
        for (const int tid : it->second) {
          if (task_removable[tid]) {
            task_removable[tid] = false;
            changed = true;
          }
        }
      }
    }
  }

  absl::flat_hash_set<int> cts_to_delete;
  for (int tid = 0; tid < num_tasks; ++tid) {
    if (!task_removable[tid]) continue;
    const TimeIndexedTask& task = tasks[tid];
    if (task.kind == TiEncodingKind::kPulse) {
      if (context
              ->IntersectDomainWith(task.start_var,
                                    Domain::FromValues(task.values))
              .unsat()) {
        return kUnsat;
      }
    }
    // Postsolve: `S_i` stays in the presolved model, so `[lit] => S_i in dom`
    // uniquely determines `lit` (`PostsolveLinear` fixes `lit` to true when
    // `S_i in dom` and false otherwise).
    for (const IndicatorEntry& entry : task.entries) {
      const Domain entry_dom =
          IndicatorEntryStartDomain(task, entry)
              .IntersectionWith(context->DomainOf(task.start_var));
      ConstraintProto* map_ct =
          context->NewMappingConstraint(__FILE__, __LINE__);
      if (entry_dom.IsEmpty()) {
        map_ct->mutable_bool_or()->add_literals(NegatedRef(entry.lit));
      } else {
        map_ct->add_enforcement_literal(entry.lit);
        LinearConstraintProto* lin = map_ct->mutable_linear();
        lin->add_vars(task.start_var);
        lin->add_coeffs(1);
        FillDomainInProto(entry_dom, lin);
      }
    }
    for (const int c : task_single_cts[tid]) cts_to_delete.insert(c);
    for (const int c : task_resource_cts[tid]) cts_to_delete.insert(c);
  }

  if (cts_to_delete.empty()) return kOk;
  for (const int c : cts_to_delete) {
    context->ClearConstraint(c);
  }
  for (int tid = 0; tid < num_tasks; ++tid) {
    if (!task_removable[tid]) continue;
    for (const auto& [bvar, _] : tasks[tid].pos_var_to_entry) {
      DCHECK(context->VariableIsNotUsedAnymore(bvar));
      context->MarkVariableAsRemoved(bvar);
    }
    context->UpdateRuleStats(
        "cumulative: removed redundant time-indexed encoding");
  }
  return kOk;
}

// Steps 5-7 for one cluster of rows with capacity `cap`.
void ProcessCluster(const RowCluster& cluster, int64_t cap,
                    absl::Span<const TimeIndexedTask> tasks,
                    absl::Span<const NormalizedResourceRow> rows,
                    absl::Span<const std::vector<int>> task_to_rows,
                    PresolveContext* context, TimeLimit* time_limit,
                    std::vector<CoveredResource>* covered_resources) {
  // Step 5.
  const absl::flat_hash_map<int, int64_t> task_p =
      InferDurations(cluster, tasks, rows);

  // `I`: the tasks with an inferred `p_i` whose interval can be created.
  std::vector<int> active_tids;
  active_tids.reserve(cluster.task_demand.size());
  for (const auto& [tid, _] : cluster.task_demand) {
    const auto it = task_p.find(tid);
    if (it == task_p.end()) continue;
    const int start_var = tasks[tid].start_var;
    if (CanSafelyCreateInterval(context->MinOf(start_var),
                                context->MaxOf(start_var), 0, it->second)) {
      active_tids.push_back(tid);
    }
  }
  if (active_tids.size() < 3) return;
  std::sort(active_tids.begin(), active_tids.end());

  // Step 6.
  if (!VerifyContestedInstants(active_tids, task_p, cluster, cap, tasks, rows,
                               task_to_rows, time_limit)) {
    return;
  }

  // Step 7.
  std::vector<ResourceItem> items;
  items.reserve(active_tids.size());
  std::vector<int64_t> sorted_demands;
  sorted_demands.reserve(active_tids.size());
  for (const int tid : active_tids) {
    const int64_t d_i = cluster.task_demand.at(tid);
    items.push_back({tasks[tid].start_var, task_p.at(tid), d_i});
    sorted_demands.push_back(d_i);
  }
  std::sort(sorted_demands.begin(), sorted_demands.end());
  // Lemma 6, with `d_(1) ≤ d_(2)` the two smallest demands.
  const bool emit_no_overlap =
      cap == 1 || AddOverflows(sorted_demands[0], sorted_demands[1]) ||
      sorted_demands[0] + sorted_demands[1] > cap;
  const bool already_covered =
      emit_no_overlap
          ? IsCoveredByExistingNoOverlap(*context, items, time_limit)
          : IsCoveredByExistingCumulative(*context, cap, items, time_limit);
  if (!already_covered) {
    EmitResource(items, cap, emit_no_overlap, context);
  }
  CoveredResource covered{.is_no_overlap = emit_no_overlap, .cap = cap};
  for (const int tid : active_tids) {
    covered.task_to_dur_demand[tid] = {task_p.at(tid),
                                       cluster.task_demand.at(tid)};
  }
  covered_resources->push_back(std::move(covered));
}

}  // namespace

FeasibilityStatus DetectCumulativeConstraints(PresolveContext* context,
                                              SolverLogger* logger,
                                              TimeLimit* time_limit) {
  if (!context->params().infer_all_diffs()) return kOk;
  if (time_limit->LimitReached()) return kOk;
  if (context->CanonicalizeConstraintsLazily().unsat()) return kUnsat;
  ScopedTimeLogger scoped_logger(__FUNCTION__, logger, time_limit);

  // Step 1.
  const RawTaskCollection raw = CollectRawTaskStructures(*context, time_limit);
  if (time_limit->LimitReached()) return kOk;

  // Step 2.
  const std::vector<TimeIndexedTask> tasks =
      BuildTimeIndexedTasks(context, raw, time_limit);
  if (tasks.size() < 3 || time_limit->LimitReached()) return kOk;

  // Step 3.
  absl::flat_hash_map<int, int> var_to_task;
  for (int tid = 0; tid < tasks.size(); ++tid) {
    for (const auto& [bvar, _] : tasks[tid].pos_var_to_entry) {
      var_to_task[bvar] = tid;
    }
  }
  absl::flat_hash_set<int> incomplete_cts;
  const std::vector<NormalizedResourceRow> rows = CollectResourceRows(
      *context, tasks, var_to_task, &incomplete_cts, time_limit);
  if (rows.empty() || time_limit->LimitReached()) return kOk;

  // Steps 4-7, one capacity group at a time, by increasing capacity. Within a
  // group, seeds are tried by decreasing number of windows.
  absl::flat_hash_map<int64_t, std::vector<int>> cap_to_rows;
  for (int ri = 0; ri < rows.size(); ++ri) {
    cap_to_rows[rows[ri].cap].push_back(ri);
  }
  std::vector<int64_t> sorted_caps;
  sorted_caps.reserve(cap_to_rows.size());
  for (const auto& [cap, _] : cap_to_rows) sorted_caps.push_back(cap);
  std::sort(sorted_caps.begin(), sorted_caps.end());

  std::vector<std::vector<int>> task_to_rows(tasks.size());
  for (int ri = 0; ri < rows.size(); ++ri) {
    for (const TaskRowWindow& w : rows[ri].windows) {
      task_to_rows[w.task_id].push_back(ri);
    }
  }

  // Groups are disjoint, so one marker vector serves all of them.
  std::vector<bool> row_used(rows.size(), false);
  std::vector<CoveredResource> covered_resources;
  for (const int64_t cap : sorted_caps) {
    std::vector<int>& row_indices = cap_to_rows.at(cap);
    std::sort(row_indices.begin(), row_indices.end(), [&](int a, int b) {
      return rows[a].windows.size() > rows[b].windows.size();
    });
    for (const int seed : row_indices) {
      if (time_limit->LimitReached()) return kOk;
      if (row_used[seed]) continue;
      // Step 4.
      const RowCluster cluster =
          GrowCluster(seed, row_indices, rows, &row_used, time_limit);
      if (time_limit->LimitReached()) return kOk;
      if (cluster.task_demand.size() < 3) continue;
      // Steps 5-7.
      ProcessCluster(cluster, cap, tasks, rows, task_to_rows, context,
                     time_limit, &covered_resources);
    }
  }
  if (time_limit->LimitReached()) return kOk;
  return RemoveCoveredTimeIndexedEncodings(
      tasks, rows, incomplete_cts, covered_resources, context, time_limit);
}

}  // namespace sat
}  // namespace operations_research
