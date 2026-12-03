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

#ifndef ORTOOLS_SAT_FLOW_PATH_CUTS_H_
#define ORTOOLS_SAT_FLOW_PATH_CUTS_H_

#include <cstdint>
#include <utility>
#include <vector>

#include "absl/random/bit_gen_ref.h"
#include "absl/types/span.h"
#include "ortools/base/strong_vector.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/util.h"
#include "ortools/util/bitset.h"

namespace operations_research {
namespace sat {

// Row-aggregation heuristic that walks directed paths of tight LP constraints
// by projecting out non-binary ("flow" or state) variables whose LP values sit
// strictly inside their bounds.
//
// Unlike generic MIR_n aggregation, this helper:
//  1. Never pivots on binary variables, preventing paths from jumping onto
//     set-partitioning / GUB rows instead of following flow conservation arcs.
//  2. Keeps positive-coefficient flow variables fixed as the path head and only
//     eliminates negative-coefficient interior flow variables, giving each walk
//     a consistent orientation and stopping naturally when the path reaches a
//     flow variable at its bound (or a boundary equation).
//
// Returned row-multiplier vectors are fed directly into
// LinearProgrammingConstraint::AddCutFromConstraints(), keeping row aggregation
// decoupled from cut separation (flow cover, knapsack cover, and MIR rounding).
class FlowPathCutHelper {
 public:
  // Records variable LP values and bounds for the current LP solution. Must be
  // called before AddOneConstraint(). Returns false (without allocating
  // per-column buffers) when no non-binary variable sits strictly inside its
  // bounds.
  bool ProcessVariables(absl::Span<const double> lp_values,
                        absl::Span<const IntegerValue> lower_bounds,
                        absl::Span<const IntegerValue> upper_bounds);

  // Registers one row of the integer LP if it is tight enough and contains at
  // least one interior non-binary variable. Expects all entries in `coeffs` to
  // be non-zero.
  void AddOneConstraint(glop::RowIndex row,
                        absl::Span<const glop::ColIndex> cols,
                        absl::Span<const IntegerValue> coeffs, IntegerValue lb,
                        IntegerValue ub, bool lb_is_trivial,
                        bool ub_is_trivial);

  // Walks flow paths starting from tight rows and returns deduplicated
  // row-multiplier combinations suitable for AddCutFromConstraints().
  const CompactVectorVector<int, std::pair<glop::RowIndex, IntegerValue>>&
  InterestingCandidates(absl::BitGenRef random);

 private:
  struct InputRow {
    glop::RowIndex lp_row;
    bool is_equality = false;
    bool tight_ub = false;
    bool tight_lb = false;
    double ub_rel_slack = 0.0;
    double lb_rel_slack = 0.0;
    IntegerValue infinity_norm = IntegerValue(0);
  };

  struct HalfRow {
    glop::RowIndex lp_row;
    IntegerValue sign;
    bool is_equality = false;
    IntegerValue infinity_norm = IntegerValue(0);
    int num_neg_pivotable_flow = 0;
    double head_flow_slack = 0.0;
    double row_slack = 0.0;
  };

  struct Term {
    glop::ColIndex col;
    IntegerValue coeff = IntegerValue(0);
  };

  struct ColIncidence {
    int half_row_index = 0;
    IntegerValue coeff = IntegerValue(0);
    double extra_head_slack = 0.0;
  };

  static constexpr double kMinBoundDistance = 1e-2;
  static constexpr double kMinRelBoundDistance = 1e-6;
  static constexpr double kTightnessTolerance = 1e-2;
  static constexpr double kRelTightnessTolerance = 1e-5;
  static constexpr double kMaxExtraHeadSlack = 0.25;
  static constexpr int kMaxInputConstraintSize = 200;
  static constexpr int kMaxPathLength = 200;
  static constexpr int kMaxAggregatedNonZeros = 500;
  static constexpr int kMaxCandidates = 150;
  static constexpr int64_t kMaxWorkOps = 1'000'000;

  void BuildHalfRows();
  void AppendHalfRow(int input_row_index, IntegerValue sign, double row_slack);

  bool has_interior_flow_vars_ = false;
  std::vector<double> lp_values_;
  std::vector<double> rel_bound_distance_;
  std::vector<bool> is_flow_var_;
  std::vector<bool> is_interior_flow_var_;
  std::vector<bool> is_pivotable_flow_var_;

  int max_lp_row_index_ = -1;
  std::vector<InputRow> input_rows_;
  CompactVectorVector<int, glop::ColIndex> input_cols_;
  CompactVectorVector<int, IntegerValue> input_coeffs_;
  std::vector<HalfRow> half_rows_;
  CompactVectorVector<int, Term> half_row_terms_;
  CompactVectorVectorBuilder<glop::ColIndex, glop::RowIndex>
      col_to_lp_rows_builder_;
  CompactVectorVector<glop::ColIndex, glop::RowIndex> col_to_lp_rows_;
  CompactVectorVectorBuilder<glop::ColIndex, ColIncidence>
      pos_half_rows_builder_;
  CompactVectorVector<glop::ColIndex, ColIncidence> pos_half_rows_;
  CompactVectorVector<int, std::pair<glop::RowIndex, IntegerValue>> candidates_;

  // Reusable scratch buffers for path walks.
  util_intops::StrongVector<glop::ColIndex, IntegerValue> dense_cut_;
  SparseBitset<glop::ColIndex> non_zeros_;
  SparseBitset<glop::RowIndex> used_lp_rows_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_FLOW_PATH_CUTS_H_
