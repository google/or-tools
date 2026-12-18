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

#include "ortools/sat/presolve/var_domination.h"

#include <stddef.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/numeric/bits.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/algorithms/dynamic_partition.h"
#include "ortools/base/hash.h"
#include "ortools/base/log_severity.h"
#include "ortools/base/mathutil.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/strong_vector.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/presolve/presolve_context.h"
#include "ortools/sat/presolve/solution_crush.h"
#include "ortools/sat/sat_status.h"
#include "ortools/sat/util.h"
#include "ortools/util/affine_relation.h"
#include "ortools/util/bitset.h"
#include "ortools/util/deterministic_time.h"
#include "ortools/util/logging.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"
#include "ortools/util/strong_integers.h"
#include "ortools/util/time_limit.h"

namespace operations_research {
namespace sat {

void VarDomination::Reset(int num_variables) {
  DeterministicTimer<{.scale = 1.1e-08}> timer(time_limit_);
  phase_ = 0;
  num_vars_with_negation_ = 2 * num_variables;
  partition_ =
      std::make_unique<SimpleDynamicPartition>(num_vars_with_negation_);

  can_freely_decrease_.assign(num_vars_with_negation_, true);

  shared_buffer_.clear();
  has_initial_candidates_.assign(num_vars_with_negation_, false);
  initial_candidates_.assign(num_vars_with_negation_, IntegerVariableSpan());

  buffer_.clear();
  dominating_vars_.assign(num_vars_with_negation_, IntegerVariableSpan());

  ct_index_for_signature_ = 0;
  block_down_signatures_.assign(num_vars_with_negation_, 0);
  timer.Advance(num_vars_with_negation_);
}

void VarDomination::RefinePartition(std::vector<int>* vars) {
  if (vars->empty()) return;
  DeterministicTimer<{.scale = 4.1e-08, .offset = 8.1e-08}> timer(time_limit_,
                                                                  vars->size());
  partition_->Refine(*vars);
  for (int& var : *vars) {
    const IntegerVariable wrapped(var);
    can_freely_decrease_[wrapped] = false;
    can_freely_decrease_[NegationOf(wrapped)] = false;
    var = NegationOf(wrapped).value();
  }
  partition_->Refine(*vars);
}

void VarDomination::CanOnlyDominateEachOther(absl::Span<const int> refs) {
  if (phase_ != 0) return;
  tmp_vars_.clear();
  {
    DeterministicTimer<{.scale = 8.1e-09, .offset = 8.1e-09}> timer(
        time_limit_, refs.size());
    for (const int ref : refs) {
      tmp_vars_.push_back(RefToIntegerVariable(ref).value());
    }
  }
  RefinePartition(&tmp_vars_);
  tmp_vars_.clear();
}

void VarDomination::ActivityShouldNotChange(absl::Span<const int> refs,
                                            absl::Span<const int64_t> coeffs) {
  if (phase_ != 0) return;
  FillTempRanks(/*reverse_references=*/false, /*enforcements=*/{}, refs,
                coeffs);
  tmp_vars_.clear();
  {
    DeterministicTimer<{.scale = 8.3e-09, .offset = 2.3e-08}> timer(
        time_limit_, tmp_ranks_.size());
    for (int i = 0; i < tmp_ranks_.size(); ++i) {
      if (i > 0 && tmp_ranks_[i].rank != tmp_ranks_[i - 1].rank) {
        RefinePartition(&tmp_vars_);
        tmp_vars_.clear();
      }
      tmp_vars_.push_back(tmp_ranks_[i].var.value());
    }
  }
  RefinePartition(&tmp_vars_);
  tmp_vars_.clear();
}

// This corresponds to a lower-bounded constraint.
void VarDomination::ProcessTempRanks() {
  if (phase_ == 0) {
    // We actually "split" tmp_ranks_ according to the current partition and
    // process each resulting list independently for a faster algo.
    ++ct_index_for_signature_;
    {
      DeterministicTimer<{.scale = 3.1e-08}> timer(time_limit_,
                                                   tmp_ranks_.size());
      for (IntegerVariableWithRank& entry : tmp_ranks_) {
        can_freely_decrease_[entry.var] = false;
        block_down_signatures_[entry.var] |= uint64_t{1}
                                             << (ct_index_for_signature_ % 64);
        entry.part = partition_->PartOf(entry.var.value());
      }
    }
    {
      const size_t n = tmp_ranks_.size();
      DeterministicTimer<{.scale = 3.1e-09}> timer(time_limit_,
                                                   n * absl::bit_width(n));
      std::stable_sort(
          tmp_ranks_.begin(), tmp_ranks_.end(),
          [](const IntegerVariableWithRank& a,
             const IntegerVariableWithRank& b) { return a.part < b.part; });
    }
    int start = 0;
    {
      DeterministicTimer<{.scale = 1.3e-08, .offset = 3.4e-08}> timer(
          time_limit_, tmp_ranks_.size());
      for (int i = 1; i < tmp_ranks_.size(); ++i) {
        if (tmp_ranks_[i].part != tmp_ranks_[start].part) {
          Initialize({&tmp_ranks_[start], static_cast<size_t>(i - start)});
          start = i;
        }
      }
      if (start < tmp_ranks_.size()) {
        Initialize({&tmp_ranks_[start], tmp_ranks_.size() - start});
      }
    }
  } else if (phase_ == 1) {
    FilterUsingTempRanks();
  } else {
    // This is only used for debugging, and we shouldn't reach here in prod.
    CheckUsingTempRanks();
  }
}

void VarDomination::ActivityShouldNotDecrease(
    absl::Span<const int> enforcements, absl::Span<const int> refs,
    absl::Span<const int64_t> coeffs) {
  FillTempRanks(/*reverse_references=*/false, enforcements, refs, coeffs);
  ProcessTempRanks();
}

void VarDomination::ActivityShouldNotIncrease(
    absl::Span<const int> enforcements, absl::Span<const int> refs,
    absl::Span<const int64_t> coeffs) {
  FillTempRanks(/*reverse_references=*/true, enforcements, refs, coeffs);
  ProcessTempRanks();
}

void VarDomination::MakeRankEqualToStartOfPart(
    absl::Span<IntegerVariableWithRank> span) {
  const int size = span.size();
  int start = 0;
  int previous_value = 0;
  DeterministicTimer<{.scale = 2.8e-09, .offset = 7.1e-09}> timer(time_limit_);
  for (int i = 0; i < size; ++i) {
    const int64_t value = span[i].rank;
    if (value != previous_value) {
      previous_value = value;
      start = i;
    }
    span[i].rank = start;
  }
  timer.Advance(size);
}

void VarDomination::Initialize(absl::Span<IntegerVariableWithRank> span) {
  // The rank can be wrong and need to be recomputed because of how we split
  // tmp_ranks_ into spans.
  MakeRankEqualToStartOfPart(span);

  // We made sure all the variables belong to the same part.
  if (DEBUG_MODE) {
    if (span.empty()) return;
    const int part = partition_->PartOf(span[0].var.value());
    for (int i = 1; i < span.size(); ++i) {
      CHECK_EQ(part, partition_->PartOf(span[i].var.value()));
    }
  }

  const int64_t future_start = shared_buffer_.size();
  int first_start = -1;
  const int size = span.size();
  DeterministicTimer<{.scale = 2.4e-08}> timer(time_limit_);
  for (int i = 0; i < size; ++i) {
    const IntegerVariableWithRank entry = span[i];
    const int num_candidates = size - entry.rank;

    // Ignore if we already have a shorter list.
    if (has_initial_candidates_[entry.var]) {
      if (num_candidates >= initial_candidates_[entry.var].size) continue;
    }

    if (first_start == -1) first_start = entry.rank;
    has_initial_candidates_[entry.var] = true;
    initial_candidates_[entry.var] = {
        future_start - first_start + static_cast<int64_t>(entry.rank),
        num_candidates};
  }

  // Only store what is necessary.
  // Note that since we share, we will never store more than the problem size.
  if (first_start == -1) {
    timer.Advance(size);
    return;
  }
  for (int i = first_start; i < size; ++i) {
    shared_buffer_.push_back(span[i].var);
  }
  timer.Advance(size + (size - first_start));
}

// TODO(user): Use more heuristics to not miss as much dominance relation when
// we crop initial lists.
bool VarDomination::EndFirstPhase() {
  CHECK_EQ(phase_, 0);
  phase_ = 1;

  // Some initial lists are too long and will be cropped to this size.
  // We will handle them slightly differently.
  //
  // TODO(user): Tune the initial size, 50 might be a bit large, since our
  // complexity is bounded by this number times the number of entries in the
  // constraints. Still we should in most situations be a lot lower than that.
  const int kMaxInitialSize = 50;
  absl::btree_set<IntegerVariable> cropped_vars;
  util_intops::StrongVector<IntegerVariable, bool> is_cropped(
      num_vars_with_negation_, false);

  // Fill the initial domination candidates.
  int64_t non_cropped_size = 0;
  std::vector<IntegerVariable> partition_data;
  const std::vector<absl::Span<const IntegerVariable>> elements_by_part =
      partition_->GetParts(&partition_data);
  {
    DeterministicTimer<{.scale = 7.3e-09, .offset = 5.0e-09}> timer(
        time_limit_);
    int64_t inner_iters = 0;
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      if (can_freely_decrease_[var]) continue;

      const int part = partition_->PartOf(var.value());
      const int64_t start = buffer_.size();
      const uint64_t var_sig = block_down_signatures_[var];
      const uint64_t not_var_sig = block_down_signatures_[NegationOf(var)];
      absl::Span<const IntegerVariable> to_scan =
          has_initial_candidates_[var] ? InitialDominatingCandidates(var)
                                       : elements_by_part[part];

      // Two modes, either we scan the full list, or a small subset of it.
      // Note that low variable indices should appear first, so it is better not
      // to randomize.
      int new_size = 0;
      if (to_scan.size() <= 1'000) {
        for (const IntegerVariable x : to_scan) {
          ++inner_iters;
          if (var_sig & ~block_down_signatures_[x]) continue;  // !included.
          if (block_down_signatures_[NegationOf(x)] & ~not_var_sig) continue;
          if (PositiveVariable(x) == PositiveVariable(var)) continue;
          if (can_freely_decrease_[NegationOf(x)]) continue;
          ++new_size;
          buffer_.push_back(x);
          if (new_size >= kMaxInitialSize) {
            is_cropped[var] = true;
            cropped_vars.insert(var);
            break;
          }
        }
      } else {
        is_cropped[var] = true;
        cropped_vars.insert(var);
        for (int i = 0; i < 200; ++i) {
          ++inner_iters;
          const IntegerVariable x = to_scan[i];
          if (var_sig & ~block_down_signatures_[x]) continue;  // !included.
          if (block_down_signatures_[NegationOf(x)] & ~not_var_sig) continue;
          if (PositiveVariable(x) == PositiveVariable(var)) continue;
          if (can_freely_decrease_[NegationOf(x)]) continue;
          ++new_size;
          buffer_.push_back(x);
          if (new_size >= kMaxInitialSize) break;
        }
      }

      if (!is_cropped[var]) non_cropped_size += new_size;
      dominating_vars_[var] = {start, new_size};
    }
    timer.Advance(inner_iters);
  }

  // Heuristic: To try not to remove dominance relations corresponding to short
  // lists during transposition (see EndSecondPhase()), we fill the cropped list
  // with the transpose of the short list relations. This helps finding more
  // relations in the presence of cropped lists.
  //
  // Compute how much extra space we need for transposed values.
  // Note that it cannot be more than twice.
  int64_t total_extra_space = 0;
  util_intops::StrongVector<IntegerVariable, int> extra_space(
      num_vars_with_negation_, 0);
  {
    DeterministicTimer2<{
        .scale1 = 2.1e-09, .scale2 = 2.1e-09, .offset = 3.2e-07}>
        timer(time_limit_, num_vars_with_negation_, buffer_.size());
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      for (const IntegerVariable dom : DominatingVariables(var)) {
        if (!is_cropped[NegationOf(dom)]) continue;
        ++total_extra_space;
        extra_space[NegationOf(dom)]++;
      }
    }
  }

  // Copy into a new buffer.
  int64_t copy_index = 0;
  other_buffer_.resize(buffer_.size() + total_extra_space);
  {
    DeterministicTimer<{.scale = 3.1e-09, .offset = 2.7e-07}> timer(
        time_limit_);
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      IntegerVariableSpan& s = dominating_vars_[var];
      for (int i = 0; i < s.size; ++i) {
        other_buffer_[copy_index + i] = buffer_[s.start + i];
      }
      s.start = copy_index;
      copy_index += s.size + extra_space[var];
      extra_space[var] = s.size;  // Used below.
    }
    timer.Advance(num_vars_with_negation_);
  }
  DCHECK_EQ(copy_index, other_buffer_.size());
  std::swap(buffer_, other_buffer_);
  gtl::STLClearObject(&other_buffer_);

  // Fill the free spaces with transposed values.
  // But do not use new values !
  {
    DeterministicTimer2<{
        .scale1 = 1.2e-09, .scale2 = 5.4e-09, .offset = 5.5e-07}>
        timer(time_limit_, num_vars_with_negation_,
              buffer_.size() - total_extra_space);
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      const int64_t start = dominating_vars_[var].start;
      const int size = extra_space[var];
      for (int i = 0; i < size; ++i) {
        const IntegerVariable dom = buffer_[start + i];
        if (!is_cropped[NegationOf(dom)]) continue;
        IntegerVariableSpan& s = dominating_vars_[NegationOf(dom)];
        buffer_[s.start + s.size++] = NegationOf(var);
      }
    }
  }

  // Remove any duplicates.
  for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
    IntegerVariableSpan& s = dominating_vars_[var];
    if (s.size == 0) continue;
    IntegerVariable* pt = &buffer_[s.start];
    std::sort(pt, pt + s.size);
    const auto end = std::unique(pt, pt + s.size);
    s.size = end - pt;
  }

  // We no longer need the first phase memory.
  VLOG(1) << "Num initial lists that were cropped: "
          << FormatCounter(cropped_vars.size());
  VLOG(1) << "Shared buffer size: " << FormatCounter(shared_buffer_.size());
  VLOG(1) << "Non-cropped buffer size: " << FormatCounter(non_cropped_size);
  VLOG(1) << "Buffer size: " << FormatCounter(buffer_.size());
  gtl::STLClearObject(&initial_candidates_);
  gtl::STLClearObject(&shared_buffer_);

  // A second phase is only needed if there are some potential dominance
  // relations.
  return !buffer_.empty();
}

void VarDomination::EndSecondPhase() {
  CHECK_EQ(phase_, 1);
  phase_ = 2;

  // Perform intersection with transpose.
  shared_buffer_.clear();
  initial_candidates_.assign(num_vars_with_negation_, IntegerVariableSpan());

  {
    DeterministicTimer2<{.scale1 = 7.1e-09, .scale2 = 1.8e-08}> timer(
        time_limit_);
    // Pass 1: count.
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      for (const IntegerVariable dom : DominatingVariables(var)) {
        ++initial_candidates_[NegationOf(dom)].size;
      }
    }

    // Pass 2: compute starts.
    int start = 0;
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      initial_candidates_[var].start = start;
      start += initial_candidates_[var].size;
      initial_candidates_[var].size = 0;
    }
    shared_buffer_.resize(start);

    // Pass 3: transpose.
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      for (const IntegerVariable dom : DominatingVariables(var)) {
        IntegerVariableSpan& span = initial_candidates_[NegationOf(dom)];
        shared_buffer_[span.start + span.size++] = NegationOf(var);
      }
    }
    timer.Advance(num_vars_with_negation_, start);
  }

  // Pass 4: intersect.
  int num_removed = 0;
  tmp_var_to_rank_.resize(num_vars_with_negation_, -1);
  {
    DeterministicTimer2<{
        .scale1 = 4.6e-09, .scale2 = 1.9e-09, .offset = 3.6e-07}>
        timer(time_limit_, num_vars_with_negation_, 3 * shared_buffer_.size());
    for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
      const auto init_cands = InitialDominatingCandidates(var);
      for (const IntegerVariable dom : init_cands) {
        tmp_var_to_rank_[dom] = 1;
      }

      int new_size = 0;
      IntegerVariableSpan& span = dominating_vars_[var];
      for (const IntegerVariable dom : DominatingVariables(var)) {
        if (tmp_var_to_rank_[dom] != 1) {
          ++num_removed;
          continue;
        }
        buffer_[span.start + new_size++] = dom;
      }
      span.size = new_size;

      for (const IntegerVariable dom : init_cands) {
        tmp_var_to_rank_[dom] = -1;
      }
    }
  }

  VLOG(1) << "Transpose removed " << FormatCounter(num_removed);
  gtl::STLClearObject(&initial_candidates_);
  gtl::STLClearObject(&shared_buffer_);
}

void VarDomination::FillTempRanks(bool reverse_references,
                                  absl::Span<const int> enforcements,
                                  absl::Span<const int> refs,
                                  absl::Span<const int64_t> coeffs) {
  tmp_ranks_.clear();
  if (coeffs.empty()) {
    // Simple case: all coefficients are assumed to be the same.
    DeterministicTimer<{.scale = 1.2e-08}> timer(time_limit_, refs.size());
    for (const int ref : refs) {
      const IntegerVariable var =
          RefToIntegerVariable(reverse_references ? NegatedRef(ref) : ref);
      tmp_ranks_.push_back({var, 0, 0});
    }
  } else {
    // Complex case: different coefficients.
    {
      DeterministicTimer<{.scale = 1.8e-08}> timer(time_limit_, refs.size());
      for (int i = 0; i < refs.size(); ++i) {
        if (coeffs[i] == 0) continue;
        const IntegerVariable var = RefToIntegerVariable(
            reverse_references ? NegatedRef(refs[i]) : refs[i]);
        if (coeffs[i] > 0) {
          tmp_ranks_.push_back({var, 0, coeffs[i]});
        } else {
          tmp_ranks_.push_back({NegationOf(var), 0, -coeffs[i]});
        }
      }
    }
    {
      const size_t n = tmp_ranks_.size();
      DeterministicTimer<{.scale = 3.5e-09}> timer(time_limit_,
                                                   n * absl::bit_width(n));
      std::sort(tmp_ranks_.begin(), tmp_ranks_.end());
    }
    MakeRankEqualToStartOfPart({&tmp_ranks_[0], tmp_ranks_.size()});
  }

  // Add the enforcement last with a new rank. We add their negation since
  // we want the activity to not decrease, and we want to allow any
  // enforcement-- to dominate a variable in the constraint.
  const int enforcement_rank = tmp_ranks_.size();
  {
    DeterministicTimer<{.scale = 1.2e-08, .offset = 5.3e-09}> timer(
        time_limit_, enforcements.size());
    for (const int ref : enforcements) {
      tmp_ranks_.push_back(
          {RefToIntegerVariable(NegatedRef(ref)), 0, enforcement_rank});
    }
  }
}

// We take the intersection of the current dominating candidate with the
// restriction imposed by the current content of tmp_ranks_.
void VarDomination::FilterUsingTempRanks() {
  DeterministicTimer<{.scale = 4.8e-08}> timer(time_limit_, tmp_ranks_.size());
  // Expand ranks in temp vector.
  tmp_var_to_rank_.resize(num_vars_with_negation_, -1);
  for (const IntegerVariableWithRank entry : tmp_ranks_) {
    tmp_var_to_rank_[entry.var] = entry.rank;
  }

  // The activity of the variable in tmp_rank must not decrease.
  for (const IntegerVariableWithRank entry : tmp_ranks_) {
    // The only variables that can be paired with a var-- in the constraints are
    // the var++ in the constraints with the same rank or higher.
    //
    // Note that we only filter the var-- domination lists here, we do not
    // remove the var-- appearing in all the lists corresponding to wrong var++.
    // This is left to the transpose operation in EndSecondPhase().
    {
      IntegerVariableSpan& span = dominating_vars_[entry.var];
      if (span.size == 0) continue;
      int new_size = 0;
      for (const IntegerVariable candidate : DominatingVariables(entry.var)) {
        if (tmp_var_to_rank_[candidate] < entry.rank) continue;
        buffer_[span.start + new_size++] = candidate;
      }
      span.size = new_size;
    }
  }

  // Reset temporary vector to all -1.
  for (const IntegerVariableWithRank entry : tmp_ranks_) {
    tmp_var_to_rank_[entry.var] = -1;
  }
}

// Slow: This is for debugging only.
void VarDomination::CheckUsingTempRanks() {
  tmp_var_to_rank_.resize(num_vars_with_negation_, -1);
  for (const IntegerVariableWithRank entry : tmp_ranks_) {
    tmp_var_to_rank_[entry.var] = entry.rank;
  }

  // The activity of the variable in tmp_rank must not decrease.
  for (IntegerVariable var(0); var < num_vars_with_negation_; ++var) {
    const int var_rank = tmp_var_to_rank_[var];
    const int negated_var_rank = tmp_var_to_rank_[NegationOf(var)];
    for (const IntegerVariable dom : DominatingVariables(var)) {
      CHECK(!can_freely_decrease_[NegationOf(dom)]);

      // Doing X--, Y++ is compatible if the rank[X] <= rank[Y]. But we also
      // need to check if doing Not(Y)-- is compatible with Not(X)++.
      CHECK_LE(var_rank, tmp_var_to_rank_[dom]);
      CHECK_LE(tmp_var_to_rank_[NegationOf(dom)], negated_var_rank);
    }
  }

  for (const IntegerVariableWithRank entry : tmp_ranks_) {
    tmp_var_to_rank_[entry.var] = -1;
  }
}

bool VarDomination::CanFreelyDecrease(int ref) const {
  return CanFreelyDecrease(RefToIntegerVariable(ref));
}

bool VarDomination::CanFreelyDecrease(IntegerVariable var) const {
  return can_freely_decrease_[var];
}

absl::Span<const IntegerVariable> VarDomination::InitialDominatingCandidates(
    IntegerVariable var) const {
  const IntegerVariableSpan span = initial_candidates_[var];
  if (span.size == 0) return absl::Span<const IntegerVariable>();
  return absl::Span<const IntegerVariable>(&shared_buffer_[span.start],
                                           span.size);
}

absl::Span<const IntegerVariable> VarDomination::DominatingVariables(
    int ref) const {
  return DominatingVariables(RefToIntegerVariable(ref));
}

absl::Span<const IntegerVariable> VarDomination::DominatingVariables(
    IntegerVariable var) const {
  const IntegerVariableSpan span = dominating_vars_[var];
  if (span.size == 0) return absl::Span<const IntegerVariable>();
  return absl::Span<const IntegerVariable>(&buffer_[span.start], span.size);
}

std::string VarDomination::DominationDebugString(IntegerVariable var) const {
  const int ref = IntegerVariableToRef(var);
  std::string result =
      absl::StrCat(PositiveRef(ref), RefIsPositive(ref) ? "--" : "++", " : ");
  for (const IntegerVariable dom : DominatingVariables(var)) {
    const int dom_ref = IntegerVariableToRef(dom);
    absl::StrAppend(&result, PositiveRef(dom_ref),
                    RefIsPositive(dom_ref) ? "++" : "--", " ");
  }
  return result;
}

// TODO(user): No need to set locking_ct_index_[var] if num_locks_[var] > 1
void DualBoundStrengthening::CannotDecrease(absl::Span<const int> refs,
                                            int ct_index) {
  DeterministicTimer<{.scale = 8.0e-09}> timer(time_limit_, refs.size());
  // Optim: We cache pointers to avoid refetching them in the loop.
  IntegerValue* bounds = can_freely_decrease_until_.data();
  int* locks = num_locks_.data();
  int* locking_index = locking_ct_index_.data();
  for (const int ref : refs) {
    const int var = RefToIntegerVariable(ref).value();
    bounds[var] = kMaxIntegerValue;
    locks[var]++;
    locking_index[var] = ct_index;
  }
}

void DualBoundStrengthening::CannotIncrease(absl::Span<const int> refs,
                                            int ct_index) {
  DeterministicTimer<{.scale = 1.5e-08, .offset = 4.8e-09}> timer(time_limit_,
                                                                  refs.size());
  // Optim: We cache pointers to avoid refetching them in the loop.
  IntegerValue* bounds = can_freely_decrease_until_.data();
  int* locks = num_locks_.data();
  int* locking_index = locking_ct_index_.data();
  for (const int ref : refs) {
    const int negated_var = NegationOf(RefToIntegerVariable(ref)).value();
    bounds[negated_var] = kMaxIntegerValue;
    locks[negated_var]++;
    locking_index[negated_var] = ct_index;
  }
}

void DualBoundStrengthening::CannotMove(absl::Span<const int> refs,
                                        int ct_index) {
  DeterministicTimer<{.scale = 1.8e-08, .offset = 1.0e-09}> timer(time_limit_,
                                                                  refs.size());
  // Optim: We cache pointers to avoid refetching them in the loop.
  IntegerValue* bounds = can_freely_decrease_until_.data();
  int* locks = num_locks_.data();
  int* locking_index = locking_ct_index_.data();
  for (const int ref : refs) {
    const IntegerVariable var = RefToIntegerVariable(ref);
    const IntegerVariable minus_var = NegationOf(var);
    bounds[var.value()] = kMaxIntegerValue;
    bounds[minus_var.value()] = kMaxIntegerValue;
    locks[var.value()]++;
    locks[minus_var.value()]++;
    locking_index[var.value()] = ct_index;
    locking_index[minus_var.value()] = ct_index;
  }
}

template <typename LinearProto>
void DualBoundStrengthening::ProcessLinearConstraint(
    bool is_objective, const PresolveContext& context,
    const LinearProto& linear, int64_t min_activity, int64_t max_activity,
    int ct_index) {
  const int64_t lb_limit = linear.domain(linear.domain_size() - 2);
  const int64_t ub_limit = linear.domain(1);
  const int num_terms = linear.vars_size();
  DeterministicTimer<{.scale = 1.8e-08, .offset = 8.7e-08}> timer(
      context.time_limit(), num_terms);
  for (int i = 0; i < num_terms; ++i) {
    const int proto_var = linear.vars(i);
    int64_t coeff = linear.coeffs(i);
    const int ref = coeff >= 0 ? proto_var : NegatedRef(proto_var);
    int64_t ref_min;
    int64_t ref_max;
    if (coeff >= 0) {
      ref_min = context.MinOf(proto_var);
      ref_max = context.MaxOf(proto_var);
    } else {
      coeff = -coeff;
      ref_min = -context.MaxOf(proto_var);
      ref_max = -context.MinOf(proto_var);
    }

    const int64_t min_term = coeff * ref_min;
    const int64_t max_term = coeff * ref_max;
    const int64_t term_diff = max_term - min_term;
    const IntegerVariable var = RefToIntegerVariable(ref);

    // lb side.
    if (min_activity < lb_limit) {
      num_locks_[var]++;
      locking_ct_index_[var] = ct_index;
      if (min_activity + term_diff < lb_limit) {
        can_freely_decrease_until_[var] = kMaxIntegerValue;
      } else {
        const IntegerValue slack(lb_limit - min_activity);
        const IntegerValue var_diff =
            CeilRatio(IntegerValue(slack), IntegerValue(coeff));
        can_freely_decrease_until_[var] = std::max(
            can_freely_decrease_until_[var], IntegerValue(ref_min) + var_diff);
      }
    }

    if (is_objective) {
      // We never want to increase the objective value. Note that if the
      // objective is lower bounded, we checked that on the lb side above.
      num_locks_[NegationOf(var)]++;
      can_freely_decrease_until_[NegationOf(var)] = kMaxIntegerValue;
      continue;
    }

    // ub side.
    if (max_activity > ub_limit) {
      num_locks_[NegationOf(var)]++;
      locking_ct_index_[NegationOf(var)] = ct_index;
      if (max_activity - term_diff > ub_limit) {
        can_freely_decrease_until_[NegationOf(var)] = kMaxIntegerValue;
      } else {
        const IntegerValue slack(max_activity - ub_limit);
        const IntegerValue var_diff =
            CeilRatio(IntegerValue(slack), IntegerValue(coeff));
        can_freely_decrease_until_[NegationOf(var)] =
            std::max(can_freely_decrease_until_[NegationOf(var)],
                     -IntegerValue(ref_max) + var_diff);
      }
    }
  }
}

namespace {

// This is used to detect if two linear constraints are equivalent if the
// literal ref is mapped to another value. We fill a vector that will only be
// equal to another such vector if the two constraints differ only there.
void TransformLinearWithSpecialBoolean(const ConstraintProto& ct, int ref,
                                       TimeLimit* time_limit,
                                       std::vector<int64_t>* output) {
  DCHECK_EQ(ct.constraint_case(), ConstraintProto::kLinear);
  output->clear();
  DeterministicTimer<{.scale = 2.3e-08, .offset = 3.8e-08}> timer(time_limit);

  // Deal with enforcement.
  // We only detect NegatedRef() here.
  if (!ct.enforcement_literal().empty()) {
    output->push_back(ct.enforcement_literal().size());
    for (const int literal : ct.enforcement_literal()) {
      if (literal == NegatedRef(ref)) {
        output->push_back(kint32max);  // Sentinel
      } else {
        output->push_back(literal);
      }
    }
  }

  // Deal with linear part.
  // We look for both literal and not(literal) here.
  int64_t offset = 0;
  output->push_back(ct.linear().vars().size());
  for (int i = 0; i < ct.linear().vars().size(); ++i) {
    const int v = ct.linear().vars(i);
    const int64_t c = ct.linear().coeffs(i);
    if (v == ref) {
      output->push_back(kint32max);  // Sentinel
      output->push_back(c);
    } else if (v == NegatedRef(ref)) {
      // c * v = -c * (1 - v) + c
      output->push_back(kint32max);  // Sentinel
      output->push_back(-c);
      offset += c;
    } else {
      output->push_back(v);
      output->push_back(c);
    }
  }

  // Domain.
  for (const int64_t value : ct.linear().domain()) {
    output->push_back(CapSub(value, offset));
  }
  timer.Advance(ct.enforcement_literal().size() + ct.linear().vars().size() +
                ct.linear().domain().size());
}

}  // namespace

FeasibilityStatus DualBoundStrengthening::Strengthen(PresolveContext* context) {
  SolutionCrush& crush = context->solution_crush();
  num_deleted_constraints_ = 0;
  const CpModelProto& cp_model = context->WorkingModel();
  const int num_vars = cp_model.variables_size();
  int64_t num_fixed_vars = 0;
  {
    DeterministicTimer<{.scale = 1.3e-08, .offset = 1.2e-07}> timer(
        context->time_limit());
    for (int var = 0; var < num_vars; ++var) {
      if (context->IsFixed(var)) continue;

      // Fix to lb?
      const int64_t lb = context->MinOf(var);
      const int64_t ub_limit = std::max(lb, CanFreelyDecreaseUntil(var));
      if (ub_limit == lb) {
        ++num_fixed_vars;
        CHECK_EQ(context->IntersectDomainWith(var, Domain(lb)), kOk);
        continue;
      }

      // Fix to ub?
      const int64_t ub = context->MaxOf(var);
      const int64_t lb_limit =
          std::min(ub, -CanFreelyDecreaseUntil(NegatedRef(var)));
      if (lb_limit == ub) {
        ++num_fixed_vars;
        CHECK_EQ(context->IntersectDomainWith(var, Domain(ub)), kOk);
        continue;
      }

      // Here we can fix to any value in [ub_limit, lb_limit] that is compatible
      // with the current domain. We prefer zero or the lowest possible
      // magnitude.
      if (lb_limit > ub_limit) {
        const Domain domain =
            context->DomainOf(var).IntersectionWith(Domain(ub_limit, lb_limit));
        if (!domain.IsEmpty()) {
          int64_t value = domain.Contains(0) ? 0 : domain.Min();
          if (value != 0) {
            for (const int64_t bound : domain.FlattenedIntervals()) {
              if (std::abs(bound) < std::abs(value)) value = bound;
            }
          }
          ++num_fixed_vars;
          context->UpdateRuleStats("dual: fix variable with multiple choices");
          CHECK_EQ(context->IntersectDomainWith(var, Domain(value)), kOk);
          continue;
        }
      }

      // Here we can reduce the domain, but we must be careful when the domain
      // has holes.
      if (lb_limit > lb || ub_limit < ub) {
        const int64_t new_ub =
            ub_limit < ub ? context->DomainOf(var)
                                .IntersectionWith(Domain(ub_limit, kint64max))
                                .Min()
                          : ub;
        const int64_t new_lb =
            lb_limit > lb ? context->DomainOf(var)
                                .IntersectionWith(Domain(kint64min, lb_limit))
                                .Max()
                          : lb;
        context->UpdateRuleStats("dual: reduced domain");
        CHECK_EQ(context->IntersectDomainWith(var, Domain(new_lb, new_ub)),
                 kOk);
      }
    }
    timer.Advance(num_vars);
  }
  if (num_fixed_vars > 0) {
    context->UpdateRuleStats("dual: fix variable", num_fixed_vars);
  }

  // For detecting near-duplicate constraints that can be made equivalent.
  // hash -> (ct_index, modified ref).
  absl::flat_hash_set<int> equiv_ct_index_set;
  absl::flat_hash_map<uint64_t, std::pair<int, int>> equiv_modified_constraints;
  std::vector<int64_t> temp_data;
  std::vector<int64_t> other_temp_data;

  // If there is only one blocking constraint, we can simplify the problem in
  // a few situations.
  //
  // TODO(user): Cover all the cases.
  int64_t num_bool_in_near_duplicate_ct = 0;
  {
    DeterministicTimer2<{
        .scale1 = 2.3e-08, .scale2 = 2.9e-08, .offset = 2.1e-07}>
        timer(context->time_limit());
    int64_t inner_work = 0;
    for (IntegerVariable var(0); var < num_locks_.size(); ++var) {
      const int ref = VarDomination::IntegerVariableToRef(var);
      const int positive_ref = PositiveRef(ref);
      if (!context->VariableIsUnfixedRepresentative(positive_ref)) continue;
      if (context->VariableIsNotUsedAnymore(positive_ref)) continue;

      if (num_locks_[var] != 1) continue;
      ++inner_work;
      if (locking_ct_index_[var] == -1) {
        context->UpdateRuleStats(
            "TODO dual: only one unspecified blocking constraint?");
        continue;
      }

      const int ct_index = locking_ct_index_[var];
      const ConstraintProto& ct = context->Constraint(ct_index);
      if (ct.constraint_case() == ConstraintProto::CONSTRAINT_NOT_SET) {
        // TODO(user): Fix variable right away rather than waiting for next
        // call.
        continue;
      }
      if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
        context->UpdateRuleStats("TODO dual: tighten at most one");
        continue;
      }

      if (ct.constraint_case() != ConstraintProto::kBoolAnd) {
        // If we have an enforcement literal then we can always add the
        // implication "not enforced" => var at its lower bound.
        // If we also have enforced => fixed var, then var is in an affine
        // relation with the enforced literal and we can remove one variable.
        //
        // TODO(user): We can also deal with more than one enforcement.
        if (ct.enforcement_literal().size() == 1 &&
            PositiveRef(ct.enforcement_literal(0)) != positive_ref) {
          const int enf =
              context->GetLiteralRepresentative(ct.enforcement_literal(0));
          if (PositiveRef(enf) != positive_ref) {
            const int64_t bound = RefIsPositive(ref)
                                      ? context->MinOf(positive_ref)
                                      : context->MaxOf(positive_ref);
            const Domain implied = context->DomainOf(positive_ref)
                                       .IntersectionWith(context->ImpliedDomain(
                                           enf, positive_ref));
            if (implied.IsEmpty()) {
              context->UpdateRuleStats("dual: fix variable");
              if (context->SetLiteralToFalse(enf).unsat()) return kUnsat;
              if (context->IntersectDomainWith(positive_ref, Domain(bound))
                      .unsat()) {
                return kUnsat;
              }
              CannotMove({enf, positive_ref});
              continue;
            }
            if (implied.IsFixed()) {
              // Corner case.
              if (implied.FixedValue() == bound) {
                context->UpdateRuleStats("dual: fix variable");
                if (context->IntersectDomainWith(positive_ref, implied)
                        .unsat()) {
                  return kUnsat;
                }
                CannotMove({enf, positive_ref});
                continue;
              }

              // NOTE(user): If we have enforced => var fixed, we could actually
              // just have removed var from the constraint if it was implied by
              // another constraint. If not, because of the new affine relation
              // we could remove it right away.
              CannotMove({enf, positive_ref});
              if (!PresolveContext::DomainBoundsCanBeAffineCanonicalized(
                      std::min(bound, implied.FixedValue()),
                      std::max(bound, implied.FixedValue()))) {
                continue;
              }
              context->UpdateRuleStats("dual: affine relation");
              // The new affine relation added below can break the hint if
              // hint(enf) is 0. In this case the only constraint blocking `ref`
              // from decreasing [`ct` = enf => (var = implied)] does not apply.
              // We can thus set the hint of `positive_ref` to `bound` to
              // preserve the hint feasibility.
              crush.SetVarToValueIf(positive_ref, bound, NegatedRef(enf));
              if (RefIsPositive(enf)) {
                // positive_ref = enf * implied + (1 - enf) * bound.
                if (context
                        ->StoreAffineRelation(positive_ref, enf,
                                              implied.FixedValue() - bound,
                                              bound)
                        .unsat()) {
                  return kUnsat;
                }
              } else {
                // enf_var = PositiveRef(enf).
                // positive_ref = (1 - enf_var) * implied + enf_var * bound.
                if (context
                        ->StoreAffineRelation(positive_ref, PositiveRef(enf),
                                              bound - implied.FixedValue(),
                                              implied.FixedValue())
                        .unsat()) {
                  return kUnsat;
                }
              }
              continue;
            }

            if (context->CanBeUsedAsLiteral(positive_ref)) {
              // If we have a literal, we always add the implication ~enf =>
              // ~ref. Because this implication only locks `ref` against
              // increasing rather than decreasing, `ct` remains the unique
              // constraint locking `ref` from decreasing on later presolve
              // passes, and SAT/clique presolve clears and rewrites bool_and
              // constraints across passes. We deduplicate with
              // AddNeverSeenBeforeImplication() so we do not re-add the same
              // implication, bump num_presolve_operations, or append duplicate
              // solution-crush steps on every pass.
              if (context->AddNeverSeenBeforeImplication(NegatedRef(enf),
                                                         NegatedRef(ref))) {
                CannotMove({enf, positive_ref});
                context->UpdateRuleStats("dual: add implication");
                // The new implication can break the hint if hint(enf) is 0 and
                // hint(ref) is 1. In this case the only locking constraint `ct`
                // does not apply and thus does not prevent decreasing the hint
                // of ref in order to preserve the hint feasibility.
                crush.SetLiteralToValueIf(ref, false, NegatedRef(enf));
              }
              continue;
            }

            // We can add an implication not_enforced => var to its bound ?
            context->UpdateRuleStats("TODO dual: add implied bound");
          }
        }

        // We can make enf equivalent to the constraint instead of just =>. This
        // seems useful since internally we always use fully reified encoding.
        if (ct.constraint_case() == ConstraintProto::kLinear &&
            ct.linear().vars().size() == 1 &&
            ct.enforcement_literal().size() == 1 &&
            ct.enforcement_literal(0) == NegatedRef(ref)) {
          const int var = ct.linear().vars(0);
          if (!context->VariableIsUnfixedRepresentative(var)) continue;
          const Domain var_domain = context->DomainOf(var);
          const Domain rhs = ReadDomainFromProto(ct.linear())
                                 .InverseMultiplicationBy(ct.linear().coeffs(0))
                                 .IntersectionWith(var_domain);
          if (rhs.IsEmpty()) {
            context->UpdateRuleStats("linear1: infeasible");
            if (context->SetLiteralToFalse(ct.enforcement_literal(0)).unsat()) {
              return kUnsat;
            }
            CannotMove({ref, var});
            context->ClearConstraint(ct_index);
            continue;
          }
          if (rhs == var_domain) {
            context->UpdateRuleStats("linear1: always true");
            CannotMove({ref, var});
            context->ClearConstraint(ct_index);
            continue;
          }

          const Domain complement =
              rhs.Complement().IntersectionWith(var_domain);
          if (rhs.IsFixed() || complement.IsFixed()) {
            const int64_t value =
                rhs.IsFixed() ? rhs.FixedValue() : complement.FixedValue();

            int encoding_lit;
            bool has_encoding = false;
            if (!context->VarCanTakeValue(var, value)) {
              encoding_lit = context->GetFalseLiteral();
              has_encoding = true;
            } else {
              has_encoding =
                  context->HasVarValueEncoding(var, value, &encoding_lit);
            }

            DCHECK(!context->VariableWasRemoved(PositiveRef(ref)));
            if (has_encoding &&
                !context->VariableWasRemoved(PositiveRef(encoding_lit))) {
              // If it is different, we have an equivalence now, and we can
              // remove the constraint.
              if (rhs.IsFixed()) {
                if (encoding_lit == NegatedRef(ref)) continue;
                context->UpdateRuleStats("dual: make encoding equiv");
                // Extending `ct` = "not(ref) => encoding_lit" to an equality
                // can break the hint only if hint(ref) = hint(encoding_lit)
                // = 1. But in this case `ct` is actually not blocking ref from
                // decreasing. We can thus set its hint to 0 to preserve the
                // hint feasibility.
                crush.SetLiteralToValueIf(ref, false, encoding_lit);
                if (context
                        ->StoreBooleanEqualityRelation(encoding_lit,
                                                       NegatedRef(ref))
                        .unsat()) {
                  return kUnsat;
                }
              } else {
                if (encoding_lit == ref) continue;
                context->UpdateRuleStats("dual: make encoding equiv");
                // Extending `ct` = "not(ref) => not(encoding_lit)" to an
                // equality can break the hint only if hint(encoding_lit) = 0
                // and hint(ref) = 1. But in this case `ct` is actually not
                // blocking ref from decreasing. We can thus set its hint to 0
                // to preserve the hint feasibility.
                crush.SetLiteralToValueIf(ref, false, NegatedRef(encoding_lit));
                if (context->StoreBooleanEqualityRelation(encoding_lit, ref)
                        .unsat()) {
                  return kUnsat;
                }
              }
              context->ClearConstraint(ct_index);
              CannotMove({ref, var});
              // `encoding_lit` was maybe a new variable added during this loop,
              // so make sure we cannot go out-of-bound.
              if (PositiveRef(encoding_lit) < num_vars) {
                CannotMove({encoding_lit});
              }
              continue;
            }

            context->UpdateRuleStats("dual: make encoding equiv");
            CannotMove({ref, var});
            // The `new_ct` constraint `ref` => (`var` in `complement`) below
            // can break the hint if hint(var) is not in `complement`. In this
            // case, set the hint of `ref` to false. This should be safe since
            // the only constraint blocking `ref` from decreasing is `ct` =
            // not(ref) => (`var` in `rhs`) -- which does not apply when `ref`
            // is true.
            crush.SetLiteralToValueIfLinearConstraintViolated(
                ref, false, {{var, 1}}, complement);
            context->AddConstraint([&](ConstraintProto* new_ct) {
              new_ct->add_enforcement_literal(ref);
              new_ct->mutable_linear()->add_vars(var);
              new_ct->mutable_linear()->add_coeffs(1);
              FillDomainInProto(complement, new_ct->mutable_linear());
            });

            if (rhs.IsFixed()) {
              if (context
                      ->StoreLiteralImpliesVarEqValue(NegatedRef(ref), var,
                                                      value)
                      .unsat() ||
                  context->StoreLiteralImpliesVarNeValue(ref, var, value)
                      .unsat()) {
                return kUnsat;
              }
            } else if (complement.IsFixed()) {
              if (context
                      ->StoreLiteralImpliesVarNeValue(NegatedRef(ref), var,
                                                      value)
                      .unsat() ||
                  context->StoreLiteralImpliesVarEqValue(ref, var, value)
                      .unsat()) {
                return kUnsat;
              }
            }
            continue;
          }
        }

        // If we have two Booleans, each with a single blocking constraint that
        // is the same if we "swap" the Booleans reference, then we can make the
        // Booleans equivalent. This is because they will be forced to their bad
        // value only if it is needed by the other part of their respective
        // blocking constraints. This is related to the
        // FindAlmostIdenticalLinearConstraints() except that here we can deal
        // with non-equality or enforced constraints.
        //
        // TODO(user): Generalize to non-Boolean. Also for Boolean, we might
        // miss some possible reduction if replacing X by 1 - X makes a
        // constraint near-duplicate of another.
        //
        // TODO(user): We can generalize to non-linear constraint.
        //
        // Optimization: Skip if this constraint was already used as a single
        // blocking constraint of another variable. If this is the case, it
        // cannot be equivalent to another constraint with "var" substituted,
        // since otherwise var would have two blocking constraints. We can
        // safely skip it. This makes sure this is in O(num_entries) and not
        // more.
        if (equiv_ct_index_set.insert(ct_index).second &&
            ct.constraint_case() == ConstraintProto::kLinear &&
            context->CanBeUsedAsLiteral(ref)) {
          inner_work += ct.linear().vars().size();
          TransformLinearWithSpecialBoolean(ct, ref, context->time_limit(),
                                            &temp_data);
          const uint64_t hash =
              fasthash64(temp_data.data(), temp_data.size() * sizeof(int64_t),
                         uint64_t{0xa5b85c5e198ed849});
          const auto [it, inserted] =
              equiv_modified_constraints.insert({hash, {ct_index, ref}});
          if (!inserted) {
            // Already present!
            const auto [other_c_with_same_hash, other_ref] = it->second;
            CHECK_NE(other_c_with_same_hash, ct_index);
            if (num_locks_[RefToIntegerVariable(other_ref)] == 1 &&
                !context->IsFixed(other_ref)) {
              const auto& other_ct =
                  context->Constraint(other_c_with_same_hash);
              inner_work += other_ct.linear().vars().size();
              TransformLinearWithSpecialBoolean(
                  other_ct, other_ref, context->time_limit(), &other_temp_data);
              if (temp_data == other_temp_data) {
                // Corner case: We just discovered l => ct and not(l) => ct.
                // So ct must just always be true. And since that was the only
                // blocking constraint for l, we can just set l to an arbitrary
                // value.
                if (ref == NegatedRef(other_ref)) {
                  context->UpdateRuleStats(
                      "dual: detected l => ct and not(l) => ct with unused l!");
                  if (context->IntersectDomainWith(PositiveRef(ref), Domain(0))
                          .unsat()) {
                    return kUnsat;
                  }
                  CannotMove({ref});
                  continue;
                }

                // We have a true equality. The two refs can be made equivalent.
                ++num_bool_in_near_duplicate_ct;
                CannotMove({ref, other_ref});
                // If the two hints are different, and since both refs have an
                // equivalent blocking constraint, then the constraint is
                // actually not blocking the ref at 1 from decreasing. Hence we
                // can set its hint to false to preserve the hint feasibility
                // despite the new Boolean equality constraint.
                crush.UpdateLiteralsToFalseIfDifferent(ref, other_ref);
                DCHECK(!context->VariableWasRemoved(PositiveRef(ref)));
                DCHECK(!context->VariableWasRemoved(PositiveRef(other_ref)));
                if (context->StoreBooleanEqualityRelation(ref, other_ref)
                        .unsat()) {
                  return kUnsat;
                }

                // We can delete one of the constraints since they are
                // duplicates now.
                ++num_deleted_constraints_;
                context->ClearConstraint(ct_index);
                continue;
              }
            }
          }
        }

        // If a variable is only blocked by coeff * X + offset, see if we can
        // make it equivalent to that !
        if (ct.constraint_case() == ConstraintProto::kLinear &&
            ct.linear().vars().size() == 2 &&
            ct.enforcement_literal().empty()) {
          // Canonicalize the constraint into:
          // positive_ref + cb * b \in [min, (don't care), max].
          int64_t min = ct.linear().domain(0);
          int64_t max = ct.linear().domain(ct.linear().domain().size() - 1);
          int a = ct.linear().vars(0);
          int b = ct.linear().vars(1);
          int64_t ca = ct.linear().coeffs(0);
          int64_t cb = ct.linear().coeffs(1);
          if (positive_ref == b) {
            std::swap(a, b);
            std::swap(ca, cb);
          }
          if (ca < 0) {
            ca = -ca;
            cb = -cb;
            std::swap(min, max);
            min = -min;
            max = -max;
          }

          if (ca != 1) {
            // TODO(user): can we handle more complex coeff ? It doesn't seems
            // easy in general as the maximum X satisfying aX + bY <= max will
            // not be at aX + bY == max, if max - bY is not divisible by a.
            context->UpdateRuleStats("TODO dual: only one blocking linear2?");
          } else {
            bool equiv = false;
            int64_t offset = 0;
            const Domain da = context->DomainOf(a);
            const Domain db = context->DomainOf(b);
            const Domain d_rhs = db.ContinuousMultiplicationBy(-cb);

            // a can freely decrease and we can always have a + cb * b == min.
            if (ref == a && d_rhs.AdditionWith(Domain(min)).IsIncludedIn(da)) {
              equiv = true;
              offset = min;
            }

            // a can freely increase and we can always have a + cb * b == max.
            if (ref == NegatedRef(a) &&
                d_rhs.AdditionWith(Domain(max)).IsIncludedIn(da)) {
              equiv = true;
              offset = max;
            }

            if (equiv) {
              context->UpdateRuleStats(
                  "dual: removed var only blocked by coeff * X + offset");
              crush.SetVarToLinearExpression(a, {{b, -cb}}, offset);
              if (context->StoreAffineRelation(a, b, -cb, offset).unsat()) {
                return kUnsat;
              }
              CannotMove({a, b});
              continue;
            }
          }
        }

        // Other potential cases?
        if (!ct.enforcement_literal().empty()) {
          if (ct.constraint_case() == ConstraintProto::kLinear &&
              ct.linear().vars().size() == 1 &&
              ct.enforcement_literal().size() == 1 &&
              ct.enforcement_literal(0) == NegatedRef(ref)) {
            context->UpdateRuleStats("TODO dual: make linear1 equiv");
          } else {
            context->UpdateRuleStats(
                "TODO dual: only one blocking enforced constraint?");
          }
        } else {
          context->UpdateRuleStats("TODO dual: only one blocking constraint?");
        }
        continue;
      }

      // If (a => b) is the only constraint blocking a literal a in the up
      // direction, then we can set a == b !
      //
      // Recover a => b where a has a unique up_lock (i.e this constraint).
      // Note that if many implications are encoded in the same bool_and, we
      // have to be careful that a is appearing in just one of them.
      //
      // TODO(user): Make sure implication graph is transitively reduced to not
      // miss such reduction. More generally, this might only use the graph
      // rather than the encoding into bool_and / at_most_one ? Basically if a
      // => all_direct_deduction, we can transform it into a <=>
      // all_direct_deduction if that is interesting. This could always be done
      // on a max-2sat problem in one of the two directions. Also think about
      // max-2sat specific presolve.
      if (ct.constraint_case() == ConstraintProto::kBoolAnd &&
          ct.enforcement_literal().size() == 1) {
        CHECK_EQ(ct.constraint_case(), ConstraintProto::kBoolAnd);
        int a = ct.enforcement_literal(0);
        int b = 1;
        if (PositiveRef(a) == positive_ref &&
            num_locks_[RefToIntegerVariable(NegatedRef(a))] == 1) {
          // Here, we can only add the equivalence if the literal is the only
          // on the lhs, otherwise there are actually more locks.
          if (ct.bool_and().literals().size() != 1) continue;
          b = ct.bool_and().literals(0);
        } else {
          bool found = false;
          b = NegatedRef(ct.enforcement_literal(0));
          int i = 0;
          for (; i < ct.bool_and().literals().size(); ++i) {
            const int lhs = ct.bool_and().literals(i);
            if (PositiveRef(lhs) == positive_ref &&
                num_locks_[RefToIntegerVariable(lhs)] == 1) {
              found = true;
              a = NegatedRef(lhs);
              break;
            }
          }
          inner_work += i + 1;
          CHECK(found);
        }
        CHECK_EQ(num_locks_[RefToIntegerVariable(NegatedRef(a))], 1);

        DCHECK(!context->VariableWasRemoved(PositiveRef(a)));
        DCHECK(!context->VariableWasRemoved(PositiveRef(b)));
        CannotMove({a, b});
        // If hint(a) is false we can always set it to hint(b) since this can
        // only increase its value. If hint(a) is true then hint(b) must be
        // true as well if the hint is feasible, due to the a => b constraint.
        // Setting hint(a) to hint(b) is thus always safe. The opposite is
        // true as well.
        crush.MakeLiteralsEqual(a, b);
        if (context->StoreBooleanEqualityRelation(a, b).unsat()) return kUnsat;
        context->UpdateRuleStats("dual: enforced equivalence");
      }
    }
    timer.Advance(num_locks_.size(), inner_work);
  }

  if (num_bool_in_near_duplicate_ct) {
    context->UpdateRuleStats(
        "dual: equivalent Boolean in near-duplicate constraints",
        num_bool_in_near_duplicate_ct);
  }

  VLOG(2) << "Num deleted constraints: " << num_deleted_constraints_;
  return kOk;
}

void ScanModelForDominanceDetection(PresolveContext& context,
                                    VarDomination* var_domination) {
  const CpModelProto& cp_model = context.WorkingModel();
  const int num_vars = cp_model.variables().size();
  var_domination->Reset(num_vars);

  {
    DeterministicTimer<{.scale = 2.8e-08, .offset = 1.4e-06}> timer(
        context.time_limit(), num_vars);
    for (int var = 0; var < num_vars; ++var) {
      // Ignore variables that have been substituted already or are unused.
      if (context.IsFixed(var) || context.VariableWasRemoved(var) ||
          context.VariableIsNotUsedAnymore(var)) {
        var_domination->CanOnlyDominateEachOther({var});
        continue;
      }

      // Deal with the affine relations that are not part of the proto.
      // Those only need to be processed in the first pass.
      const AffineRelation::Relation r = context.GetAffineRelation(var);
      if (r.representative != var) {
        if (r.coeff == 1) {
          var_domination->CanOnlyDominateEachOther(
              {NegatedRef(var), r.representative});
        } else if (r.coeff == -1) {
          var_domination->CanOnlyDominateEachOther({var, r.representative});
        } else {
          var_domination->CanOnlyDominateEachOther({var});
          var_domination->CanOnlyDominateEachOther({r.representative});
        }
      }
    }
  }

  // First scan: update the partition.
  const int num_constraints = cp_model.constraints_size();
  std::vector<int64_t> linear_lb_slack(num_constraints, 0);
  std::vector<int64_t> linear_ub_slack(num_constraints, 0);
  {
    DeterministicTimer2<{
        .scale1 = 4.1e-08, .scale2 = 4.0e-09, .offset = 1.2e-07}>
        timer(context.time_limit());
    int64_t work2 = 0;
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = cp_model.constraints(c);
      switch (ct.constraint_case()) {
        case ConstraintProto::kBoolOr:
          break;
        case ConstraintProto::kBoolAnd:
          break;
        case ConstraintProto::kAtMostOne:
          break;
        case ConstraintProto::kExactlyOne:
          work2 += ct.exactly_one().literals().size();
          var_domination->ActivityShouldNotChange(ct.exactly_one().literals(),
                                                  /*coeffs=*/{});
          break;
        case ConstraintProto::kLinear: {
          work2 += ct.linear().vars().size();
          if (ct.linear().domain().size() != 2) {
            var_domination->ActivityShouldNotChange(ct.linear().vars(),
                                                    ct.linear().coeffs());
            break;
          }
          const PresolveContext::LinearStats stats =
              context.ComputeLinearStats(ct.linear());
          const int64_t lb = ct.linear().domain(0);
          const int64_t ub = ct.linear().domain(1);
          const bool has_lb = lb > stats.min_activity;
          const bool has_ub = ub < stats.max_activity;
          if (!has_lb && !has_ub) break;
          const int64_t lb_slack = has_lb ? lb - stats.min_activity : 0;
          const int64_t ub_slack = has_ub ? stats.max_activity - ub : 0;
          if (has_lb && has_ub && ct.enforcement_literal().empty() &&
              stats.max_coeff_magnitude <= std::min(lb_slack, ub_slack)) {
            var_domination->ActivityShouldNotChange(ct.linear().vars(),
                                                    ct.linear().coeffs());
            break;
          }
          linear_lb_slack[c] = lb_slack;
          linear_ub_slack[c] = ub_slack;
          break;
        }
        default:
          // We cannot infer anything if we don't know the constraint.
          // TODO(user): Handle enforcement better here.
          work2 += context.ConstraintToVars(c).size();
          for (const int var : context.ConstraintToVars(c)) {
            var_domination->CanOnlyDominateEachOther({var});
          }
          break;
      }
    }
    timer.Advance(num_constraints, work2);
  }

  // The objective is handled like a <= constraint, or an == constraint if
  // there is a non-trivial domain.
  if (cp_model.has_objective()) {
    // Important: We need to write the objective first to make sure it is up to
    // date.
    context.WriteObjectiveToProto();
    const auto [min_activity, max_activity] =
        context.ComputeMinMaxActivity(cp_model.objective());
    const auto& domain = cp_model.objective().domain();
    if (domain.empty() || (domain.size() == 2 && domain[0] <= min_activity)) {
      // do nothing for now.
    } else {
      var_domination->ActivityShouldNotChange(cp_model.objective().vars(),
                                              cp_model.objective().coeffs());
    }
  }

  // Now do two more scans.
  // - the phase_ = 0 initializes candidate lists, then EndFirstPhase()
  // - the phase_ = 1 filters them, then EndSecondPhase();
  std::vector<int> tmp;
  // Clamping |coeff| to a bound's slack is always valid for dominance moves
  // (in particular on boxed constraints lb <= expr <= ub where
  // CpConstraintPresolver cannot strengthen |coeff| > slack in the proto).
  std::vector<int64_t> clamped_coeffs;
  const auto get_coeffs = [&clamped_coeffs](
                              const LinearConstraintProto& linear,
                              int64_t slack) -> absl::Span<const int64_t> {
    const auto& coeffs = linear.coeffs();
    clamped_coeffs.resize(coeffs.size());
    for (int i = 0; i < coeffs.size(); ++i) {
      clamped_coeffs[i] = std::clamp(coeffs[i], -slack, slack);
    }
    return clamped_coeffs;
  };
  {
    DeterministicTimer2<{
        .scale1 = 2.2e-08, .scale2 = 1.4e-08, .offset = 1.0e-07}>
        timer(context.time_limit());
    int64_t work2 = 0;
    for (int phase = 0; phase < 2; phase++) {
      for (int c = 0; c < num_constraints; ++c) {
        const ConstraintProto& ct = cp_model.constraints(c);
        switch (ct.constraint_case()) {
          case ConstraintProto::kBoolOr:
            work2 += ct.enforcement_literal().size() +
                     ct.bool_or().literals().size();
            var_domination->ActivityShouldNotDecrease(ct.enforcement_literal(),
                                                      ct.bool_or().literals(),
                                                      /*coeffs=*/{});
            break;
          case ConstraintProto::kBoolAnd:
            DCHECK(!ct.enforcement_literal().empty());
            work2 += ct.enforcement_literal().size() +
                     ct.bool_and().literals().size();
            if (ct.bool_and().literals().size() == 1) {
              // Treat `enf => l` as a single clause `not(enf) OR l` so all
              // literals share the same rank (allowing `enf++` with `l++`).
              tmp.clear();
              for (const int lit : ct.enforcement_literal()) {
                tmp.push_back(NegatedRef(lit));
              }
              tmp.push_back(ct.bool_and().literals(0));
              var_domination->ActivityShouldNotDecrease(
                  /*enforcements=*/{}, tmp, /*coeffs=*/{});
            } else if (ct.bool_and().literals().size() >= 2) {
              // For `enf => (l_1 AND ... AND l_k)` with k >= 2, any `l_i--` can
              // pair with `l_j++` (since `l_j = 0` forces at least one
              // enforcement false) or with `enf_r--`, whereas `enf_r++` cannot
              // pair with `l_i++`. This matches the rank assignment of
              // `ActivityShouldNotDecrease(enforcements, literals, {})`.
              var_domination->ActivityShouldNotDecrease(
                  ct.enforcement_literal(), ct.bool_and().literals(),
                  /*coeffs=*/{});
            }
            break;
          case ConstraintProto::kAtMostOne:
            work2 += ct.enforcement_literal().size() +
                     ct.at_most_one().literals().size();
            var_domination->ActivityShouldNotIncrease(
                ct.enforcement_literal(), ct.at_most_one().literals(),
                /*coeffs=*/{});
            break;
          case ConstraintProto::kLinear: {
            const int64_t lb_slack = linear_lb_slack[c];
            const int64_t ub_slack = linear_ub_slack[c];
            if (lb_slack > 0) {
              work2 +=
                  ct.enforcement_literal().size() + ct.linear().vars().size();
              var_domination->ActivityShouldNotDecrease(
                  ct.enforcement_literal(), ct.linear().vars(),
                  get_coeffs(ct.linear(), lb_slack));
            }
            if (ub_slack > 0) {
              work2 +=
                  ct.enforcement_literal().size() + ct.linear().vars().size();
              var_domination->ActivityShouldNotIncrease(
                  ct.enforcement_literal(), ct.linear().vars(),
                  get_coeffs(ct.linear(), ub_slack));
            }
            if (lb_slack == 0 && ub_slack == 0 &&
                ct.linear().domain().size() != 2 &&
                !ct.enforcement_literal().empty()) {
              work2 += ct.enforcement_literal().size();
              var_domination->ActivityShouldNotIncrease(
                  /*enforcements=*/{}, ct.enforcement_literal(),
                  /*coeffs=*/{});
            }
            break;
          }
          default:
            break;
        }
      }

      // The objective is handled like a <= constraints, or an == constraint if
      // there is a non-trivial domain.
      if (cp_model.has_objective()) {
        const auto [min_activity, max_activity] =
            context.ComputeMinMaxActivity(cp_model.objective());
        const auto& domain = cp_model.objective().domain();
        if (domain.empty() ||
            (domain.size() == 2 && domain[0] <= min_activity)) {
          var_domination->ActivityShouldNotIncrease(
              /*enforcements=*/{}, cp_model.objective().vars(),
              cp_model.objective().coeffs());
        }
      }

      if (phase == 0) {
        // Early abort if no possible relations can be found.
        //
        // TODO(user): We might be able to detect that nothing can be done
        // earlier during the constraint scanning.
        if (!var_domination->EndFirstPhase()) {
          timer.Advance(num_constraints, work2);
          return;
        }
      } else {
        CHECK_EQ(phase, 1);
        var_domination->EndSecondPhase();
      }
    }
    timer.Advance(2 * int64_t{num_constraints}, work2);
  }

  // Some statistics.
  int64_t num_unconstrained_refs = 0;
  int64_t num_dominated_refs = 0;
  int64_t num_dominance_relations = 0;
  {
    DeterministicTimer<{.scale = 8.7e-09, .offset = 5.1e-07}> timer(
        context.time_limit(), num_vars);
    for (int var = 0; var < num_vars; ++var) {
      if (context.IsFixed(var)) continue;

      for (const int ref : {var, NegatedRef(var)}) {
        if (var_domination->CanFreelyDecrease(ref)) {
          num_unconstrained_refs++;
        } else if (!var_domination->DominatingVariables(ref).empty()) {
          num_dominated_refs++;
          num_dominance_relations +=
              var_domination->DominatingVariables(ref).size();
        }
      }
    }
  }
  if (num_unconstrained_refs == 0 && num_dominated_refs == 0) return;
  VLOG(1) << "Dominance:"
          << " num_unconstrained_refs=" << num_unconstrained_refs
          << " num_dominated_refs=" << num_dominated_refs
          << " num_dominance_relations=" << num_dominance_relations;
}

void ScanModelForDualBoundStrengthening(
    const PresolveContext& context,
    DualBoundStrengthening* dual_bound_strengthening) {
  const CpModelProto& cp_model = context.WorkingModel();
  const int num_vars = cp_model.variables().size();
  dual_bound_strengthening->Reset(num_vars);

  {
    DeterministicTimer<{.scale = 2.4e-08, .offset = 3.2e-07}> timer(
        context.time_limit(), num_vars);
    for (int var = 0; var < num_vars; ++var) {
      // Ignore variables that have been substituted already or are unused.
      if (context.IsFixed(var) || context.VariableWasRemoved(var) ||
          context.VariableIsNotUsedAnymore(var)) {
        dual_bound_strengthening->CannotMove({var});
        continue;
      }

      // Deal with the affine relations that are not part of the proto.
      // Those only need to be processed in the first pass.
      const AffineRelation::Relation r = context.GetAffineRelation(var);
      if (r.representative != var) {
        dual_bound_strengthening->CannotMove({var, r.representative});
      }
    }
  }

  std::vector<int> tmp_refs;

  const int num_constraints = cp_model.constraints_size();
  {
    DeterministicTimer<{.scale = 3.1e-08, .offset = 2.8e-07}> timer(
        context.time_limit());
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = cp_model.constraints(c);
      dual_bound_strengthening->CannotIncrease(ct.enforcement_literal(), c);
      switch (ct.constraint_case()) {
        case ConstraintProto::kBoolOr:
          dual_bound_strengthening->CannotDecrease(ct.bool_or().literals(), c);
          break;
        case ConstraintProto::kBoolAnd:
          dual_bound_strengthening->CannotDecrease(ct.bool_and().literals(), c);
          break;
        case ConstraintProto::kAtMostOne:
          dual_bound_strengthening->CannotIncrease(ct.at_most_one().literals(),
                                                   c);
          break;
        case ConstraintProto::kExactlyOne:
          dual_bound_strengthening->CannotMove(ct.exactly_one().literals(), c);
          break;
        case ConstraintProto::kLinear: {
          // TODO(user): Maybe we should avoid recomputing that here.
          const auto [min_activity, max_activity] =
              context.ComputeMinMaxActivity(ct.linear());
          dual_bound_strengthening->ProcessLinearConstraint(
              false, context, ct.linear(), min_activity, max_activity, c);
          break;
        }
        case ConstraintProto::kCumulative: {
          for (const auto& demand : ct.cumulative().demands()) {
            for (int i = 0; i < demand.vars().size(); ++i) {
              if (demand.coeffs(i) > 0) {
                dual_bound_strengthening->CannotIncrease({demand.vars(i)}, c);
              } else {
                dual_bound_strengthening->CannotDecrease({demand.vars(i)}, c);
              }
            }
          }
          for (int i = 0; i < ct.cumulative().capacity().vars().size(); ++i) {
            if (ct.cumulative().capacity().coeffs(i) > 0) {
              dual_bound_strengthening->CannotDecrease(
                  {ct.cumulative().capacity().vars(i)}, c);
            } else {
              dual_bound_strengthening->CannotIncrease(
                  {ct.cumulative().capacity().vars(i)}, c);
            }
          }
          break;
        }
        default:
          // We cannot infer anything if we don't know the constraint.
          if (ct.enforcement_literal().empty()) {
            // Faster code path, but equivalent to the one below.
            dual_bound_strengthening->CannotMove(context.ConstraintToVars(c),
                                                 c);
          } else {
            tmp_refs.clear();
            GetReferencesUsedByConstraint(ct, &tmp_refs, &tmp_refs);
            for (const int ref : tmp_refs) {
              dual_bound_strengthening->CannotMove({PositiveRef(ref)}, c);
            }
          }
          break;
      }
    }
    timer.Advance(num_constraints);
  }

  // The objective is handled like a <= constraints, or an == constraint if
  // there is a non-trivial domain.
  if (cp_model.has_objective()) {
    if (!context.ObjectiveDomainIsConstraining()) {
      // Fast pass, we just never want to increase the objective.
      // It is okay to decrease it.
      DeterministicTimer<{.scale = 2.6e-08, .offset = 1.9e-06}> timer(
          context.time_limit(), context.ObjectiveMap().size());
      for (const auto [proto_var, coeff] : context.ObjectiveMap()) {
        const int ref = coeff > 0 ? proto_var : NegatedRef(proto_var);
        dual_bound_strengthening->CannotIncrease({ref});
      }
    } else {
      // WARNING: The proto objective might not be up to date, so we need to
      // write it first.
      context.WriteObjectiveToProto();
      const auto [min_activity, max_activity] =
          context.ComputeMinMaxActivity(cp_model.objective());
      dual_bound_strengthening->ProcessLinearConstraint(
          true, context, cp_model.objective(), min_activity, max_activity);
    }
  }
}

namespace {
Domain DomainOfRef(const PresolveContext& context, int ref) {
  return RefIsPositive(ref) ? context.DomainOf(ref)
                            : context.DomainOf(PositiveRef(ref)).Negation();
}

int64_t MinOfRef(const PresolveContext& context, int ref) {
  return RefIsPositive(ref) ? context.MinOf(ref)
                            : -context.MaxOf(PositiveRef(ref));
}

int64_t MaxOfRef(const PresolveContext& context, int ref) {
  return RefIsPositive(ref) ? context.MaxOf(ref)
                            : -context.MinOf(PositiveRef(ref));
}

FeasibilityStatus IntersectDomainOfRefWith(PresolveContext* context, int ref,
                                           const Domain& domain) {
  return RefIsPositive(ref) ? context->IntersectDomainWith(ref, domain)
                            : context->IntersectDomainWith(PositiveRef(ref),
                                                           domain.Negation());
}

// Decrements the solution hint of `ref` by the minimum amount necessary to be
// in `domain`, and increments the solution hint of one or more
// `dominating_variables` by the same total amount (or less if it is not
// possible to exactly match this amount).
//
// `domain` must be an interval with the same lower bound as `ref`'s current
// domain D in `context`, and whose upper bound must be in D.
void MaybeUpdateRefHintFromDominance(
    PresolveContext& context, int ref, const Domain& domain,
    absl::Span<const IntegerVariable> dominating_variables) {
  DCHECK_EQ(domain.NumIntervals(), 1);
  DCHECK_EQ(domain.Min(), DomainOfRef(context, ref).Min());
  DCHECK(DomainOfRef(context, ref).Contains(domain.Max()));
  std::vector<std::pair<int, Domain>> dominating_refs;
  dominating_refs.reserve(dominating_variables.size());
  for (const IntegerVariable var : dominating_variables) {
    const int dominating_ref = VarDomination::IntegerVariableToRef(var);
    dominating_refs.push_back(
        {dominating_ref, DomainOfRef(context, dominating_ref)});
  }
  context.solution_crush().UpdateRefsWithDominance(
      ref, domain.Min(), domain.Max(), dominating_refs);
}

FeasibilityStatus ProcessAtMostOne(
    absl::Span<const int> literals, absl::string_view message,
    const VarDomination& var_domination,
    util_intops::StrongVector<IntegerVariable, bool>* in_constraints,
    PresolveContext* context) {
  for (const int ref : literals) {
    (*in_constraints)[VarDomination::RefToIntegerVariable(ref)] = true;
  }
  for (const int ref : literals) {
    if (context->IsFixed(ref)) continue;

    const auto dominating_ivars = var_domination.DominatingVariables(ref);
    for (const IntegerVariable ivar : dominating_ivars) {
      const int iref = VarDomination::IntegerVariableToRef(ivar);
      if (!(*in_constraints)[ivar]) continue;
      if (context->IsFixed(iref)) {
        continue;
      }

      // We can set the dominated variable to false. If the hint value of `ref`
      // is 1 then the hint value of `iref` should be 0 due to the "at most one"
      // constraint. Hence the hint feasibility can always be preserved (if the
      // hint value of `ref` is 0 the hint does not need to be updated).
      context->UpdateRuleStats(message);
      context->solution_crush().UpdateLiteralsWithDominance(ref, iref);
      if (context->SetLiteralToFalse(ref).unsat()) return kUnsat;
      break;
    }
  }
  for (const int ref : literals) {
    (*in_constraints)[VarDomination::RefToIntegerVariable(ref)] = false;
  }
  return kOk;
}

}  // namespace

FeasibilityStatus ExploitDominanceRelations(const VarDomination& var_domination,
                                            PresolveContext* context) {
  const CpModelProto& cp_model = context->WorkingModel();
  const int num_vars = cp_model.variables_size();

  // Abort early if there is nothing to do.
  bool work_to_do = false;
  for (int var = 0; var < num_vars; ++var) {
    if (context->IsFixed(var)) continue;
    if (!var_domination.DominatingVariables(var).empty() ||
        !var_domination.DominatingVariables(NegatedRef(var)).empty()) {
      work_to_do = true;
      break;
    }
  }
  if (!work_to_do) return kOk;

  const int64_t saved_num_operations = context->num_presolve_operations();

  // Strengthening via domination. When a variable is dominated by a bunch of
  // others, either we can do (var--, dom++) or if we can't (i.e. all dominated
  // variables at their upper bound) then maybe all constraints are satisfied if
  // var is high enough and we can also decrease it.
  util_intops::StrongVector<IntegerVariable, int> can_freely_decrease_count(
      num_vars * 2, 0);
  util_intops::StrongVector<IntegerVariable, int64_t> can_freely_decrease_until(
      num_vars * 2, kint64min);

  // Temporary data that we fill/clear for each linear constraint.
  util_intops::StrongVector<IntegerVariable, int64_t> var_lb_to_ub_diff(
      num_vars * 2, 0);

  // Temporary data used for boolean constraints.
  util_intops::StrongVector<IntegerVariable, bool> in_constraints(num_vars * 2,
                                                                  false);

  SolutionCrush& crush = context->solution_crush();
  absl::flat_hash_set<std::pair<int, int>> implications;
  const int num_constraints = cp_model.constraints_size();
  CompactVectorVectorBuilder<IntegerVariable, IntegerVariable>
      implications_vec_builder;
  {
    DeterministicTimer2<{.scale1 = 1.5e-08, .scale2 = 3.8e-07}> timer(
        context->time_limit());
    int64_t work2 = 0;
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = cp_model.constraints(c);

      if (ct.constraint_case() != ConstraintProto::kBoolAnd) continue;

      if (ct.enforcement_literal().size() != 1) continue;
      const int a = ct.enforcement_literal(0);
      if (context->IsFixed(a)) continue;
      work2 += ct.bool_and().literals().size();
      for (const int b : ct.bool_and().literals()) {
        if (context->IsFixed(b)) continue;
        implications.insert({a, b});
        implications.insert({NegatedRef(b), NegatedRef(a)});
        implications_vec_builder.Add(VarDomination::RefToIntegerVariable(a),
                                     VarDomination::RefToIntegerVariable(b));
        implications_vec_builder.Add(
            VarDomination::RefToIntegerVariable(NegatedRef(b)),
            VarDomination::RefToIntegerVariable(NegatedRef(a)));
      }
    }
    timer.Advance(num_constraints, work2);
  }

  // Handle first all the implications.
  CompactVectorVector<IntegerVariable, IntegerVariable> implications_vec(
      implications_vec_builder, 2 * num_vars);
  SparseBitset<IntegerVariable> impacted_vars;
  {
    DeterministicTimer<{.scale = 1.9e-08, .offset = 5.3e-06}> timer(
        context->time_limit());
    int64_t work2 = 0;
    for (IntegerVariable a_var{0}; a_var < implications_vec.size(); ++a_var) {
      if (implications_vec[a_var].empty()) continue;

      const int a = VarDomination::IntegerVariableToRef(a_var);
      if (context->IsFixed(a)) continue;

      impacted_vars.ClearAndResize(IntegerVariable(2 * num_vars));
      work2 += implications_vec[a_var].size();
      for (const IntegerVariable b_var : implications_vec[a_var]) {
        const int b = VarDomination::IntegerVariableToRef(b_var);
        if (context->IsFixed(b)) continue;
        impacted_vars.Set(b_var);
      }

      // If (a--, b--) is valid, we can always set a to false. If the hint
      // value of `a` is 1 then the hint value of `b` should be 1 due to the
      // a => b constraint. Hence the hint feasibility can always be preserved
      // (if the hint value of `a` is 0 the hint does not need to be updated).
      for (const IntegerVariable ivar : var_domination.DominatingVariables(a)) {
        if (impacted_vars[NegationOf(ivar)]) {
          context->UpdateRuleStats("domination: in implication");
          const int ref = VarDomination::IntegerVariableToRef(ivar);
          crush.UpdateLiteralsWithDominance(a, ref);
          if (context->SetLiteralToFalse(a).unsat()) return kUnsat;
          break;
        }
      }
    }
    timer.Advance(work2);
  }

  {
    DeterministicTimer2<{
        .scale1 = 1.9e-08, .scale2 = 2.1e-08, .offset = 1.8e-06}>
        timer(context->time_limit());
    int64_t work2 = 0;
    for (int c = 0; c < num_constraints; ++c) {
      const ConstraintProto& ct = cp_model.constraints(c);
      if (!ct.enforcement_literal().empty()) continue;

      // TODO(user): More generally, combine with probing? if a dominated
      // variable implies one of its dominant to zero, then it can be set to
      // zero. It seems adding the implication below should have the same
      // effect? but currently it requires a lot of presolve rounds.
      const auto add_implications =
          [&implications](absl::Span<const int> lits) {
            if (lits.size() > 3) return;
            for (int i = 0; i < lits.size(); ++i) {
              for (int j = 0; j < lits.size(); ++j) {
                if (i == j) continue;
                implications.insert({lits[i], NegatedRef(lits[j])});
              }
            }
          };
      if (ct.constraint_case() == ConstraintProto::kAtMostOne) {
        add_implications(ct.at_most_one().literals());
        if (ProcessAtMostOne(ct.at_most_one().literals(),
                             "domination: in at most one", var_domination,
                             &in_constraints, context)
                .unsat()) {
          return kUnsat;
        }
      } else if (ct.constraint_case() == ConstraintProto::kExactlyOne) {
        add_implications(ct.exactly_one().literals());
        if (ProcessAtMostOne(ct.exactly_one().literals(),
                             "domination: in exactly one", var_domination,
                             &in_constraints, context)
                .unsat()) {
          return kUnsat;
        }
      }

      if (ct.constraint_case() != ConstraintProto::kLinear) continue;

      int num_dominated = 0;
      work2 += context->ConstraintToVars(c).size();
      for (const int var : context->ConstraintToVars(c)) {
        if (!var_domination.DominatingVariables(var).empty()) ++num_dominated;
        if (!var_domination.DominatingVariables(NegatedRef(var)).empty()) {
          ++num_dominated;
        }
      }
      if (num_dominated == 0) continue;

      // Precompute.
      int64_t min_activity = 0;
      int64_t max_activity = 0;
      const int num_terms = ct.linear().vars_size();
      work2 += num_terms;
      for (int i = 0; i < num_terms; ++i) {
        const int var = ct.linear().vars(i);
        const int64_t coeff = ct.linear().coeffs(i);
        const int ref = coeff >= 0 ? var : NegatedRef(var);
        const int64_t min_term = coeff >= 0 ? coeff * context->MinOf(var)
                                            : coeff * context->MaxOf(var);
        const int64_t max_term = coeff >= 0 ? coeff * context->MaxOf(var)
                                            : coeff * context->MinOf(var);
        min_activity += min_term;
        max_activity += max_term;
        const IntegerVariable ivar = VarDomination::RefToIntegerVariable(ref);
        var_lb_to_ub_diff[ivar] = max_term - min_term;
        var_lb_to_ub_diff[NegationOf(ivar)] = min_term - max_term;
      }
      const int64_t rhs_lb = ct.linear().domain(0);
      const int64_t rhs_ub = ct.linear().domain(ct.linear().domain_size() - 1);
      if (max_activity < rhs_lb || min_activity > rhs_ub) {
        return context->NotifyUnsat("linear equation unsat.");
      }

      // Returns the change magnitude in min-activity (resp. max-activity) if
      // all the given variables are fixed to their upper bound.
      const auto get_delta = [context, &var_lb_to_ub_diff](
                                 bool use_min_side,
                                 absl::Span<const IntegerVariable> vars) {
        DeterministicTimer<{.scale = 1.4e-08, .offset = 1.1e-08}> delta_timer(
            context->time_limit(), vars.size());
        int64_t delta = 0;
        for (const IntegerVariable var : vars) {
          // Tricky: For now we skip complex domains as we are not sure they
          // can be moved correctly.
          if (DomainOfRef(*context, VarDomination::IntegerVariableToRef(var))
                  .NumIntervals() != 1) {
            continue;
          }
          if (use_min_side) {
            delta += std::max(int64_t{0}, var_lb_to_ub_diff[var]);
          } else {
            delta += std::max(int64_t{0}, -var_lb_to_ub_diff[var]);
          }
        }
        return delta;
      };

      // Look for dominated var.
      for (int i = 0; i < num_terms; ++i) {
        const int var = ct.linear().vars(i);
        const int64_t coeff = ct.linear().coeffs(i);
        const int64_t coeff_magnitude = std::abs(coeff);
        if (context->IsFixed(var)) continue;

        // For strengthening using domination, just consider >= constraints.
        const bool domain_is_simple = ct.linear().domain_size() == 2;
        const bool only_lb = max_activity <= rhs_ub && domain_is_simple;
        const bool only_ub = min_activity >= rhs_lb && domain_is_simple;
        if (only_lb || only_ub) {
          // Always transform to coeff_magnitude * current_ref + ... >=
          const int current_ref =
              (coeff > 0) == only_lb ? var : NegatedRef(var);
          const int64_t shifted_rhs =
              only_lb ? rhs_lb - min_activity : max_activity - rhs_ub;
          const IntegerVariable current_ivar =
              VarDomination::RefToIntegerVariable(current_ref);
          can_freely_decrease_count[NegationOf(current_ivar)]++;

          const int64_t delta = get_delta(
              only_lb, var_domination.DominatingVariables(current_ivar));
          if (delta > 0) {
            // When all dominated vars are at their upper bound, we miss 'slack'
            // to make the constraint trivially satisfiable.
            const int64_t slack = shifted_rhs - delta;
            const int64_t current_lb = MinOfRef(*context, current_ref);

            // Any increase such that coeff * delta >= slack makes the
            // constraint trivial.
            //
            // NOTE(user): It looks like even if any of the upper bounds of the
            // dominating vars decrease, this should still be valid. Here we
            // only decrease such a bound due to a dominance relation, so the
            // slack when all dominating variables are at their bounds should
            // not really decrease.
            const int64_t min_delta =
                slack <= 0 ? 0 : MathUtil::CeilOfRatio(slack, coeff_magnitude);
            can_freely_decrease_until[current_ivar] =
                std::max(can_freely_decrease_until[current_ivar],
                         current_lb + min_delta);
            can_freely_decrease_count[current_ivar]++;
          }
        }

        for (const int current_ref : {var, NegatedRef(var)}) {
          const absl::Span<const IntegerVariable> dominated_by =
              var_domination.DominatingVariables(current_ref);
          if (dominated_by.empty()) continue;

          const bool ub_side = (coeff > 0) == (current_ref == var);
          if (ub_side) {
            if (max_activity <= rhs_ub) continue;
          } else {
            if (min_activity >= rhs_lb) continue;
          }
          const int64_t slack =
              ub_side ? rhs_ub - min_activity : max_activity - rhs_lb;

          // Compute the delta in min-activity if all dominating var moves to
          // their other bounds.
          const int64_t delta = get_delta(ub_side, dominated_by);
          const int64_t lb = MinOfRef(*context, current_ref);
          if (delta + coeff_magnitude > slack) {
            context->UpdateRuleStats("domination: fixed to lb.");
            const Domain reduced_domain = Domain(lb);
            MaybeUpdateRefHintFromDominance(*context, current_ref,
                                            reduced_domain, dominated_by);
            if (IntersectDomainOfRefWith(context, current_ref, reduced_domain)
                    .unsat()) {
              return kUnsat;
            }

            // We need to update the precomputed quantities.
            const IntegerVariable current_var =
                VarDomination::RefToIntegerVariable(current_ref);
            if (ub_side) {
              CHECK_GE(var_lb_to_ub_diff[current_var], 0);
              max_activity -= var_lb_to_ub_diff[current_var];
            } else {
              CHECK_LE(var_lb_to_ub_diff[current_var], 0);
              min_activity -= var_lb_to_ub_diff[current_var];
            }
            var_lb_to_ub_diff[current_var] = 0;
            var_lb_to_ub_diff[NegationOf(current_var)] = 0;

            continue;
          }

          const IntegerValue diff = FloorRatio(IntegerValue(slack - delta),
                                               IntegerValue(coeff_magnitude));
          int64_t new_ub = lb;
          if (AddIntoOverflow(diff.value(), &new_ub)) continue;
          if (new_ub < MaxOfRef(*context, current_ref)) {
            // Tricky: If there are holes, we can't just reduce the domain to
            // new_ub if it is not a valid value, so we need to compute the
            // Min() of the intersection.
            new_ub = DomainOfRef(*context, current_ref).ValueAtOrAfter(new_ub);
          }
          if (new_ub < MaxOfRef(*context, current_ref)) {
            context->UpdateRuleStats("domination: reduced ub.");
            const Domain reduced_domain = Domain(lb, new_ub);
            MaybeUpdateRefHintFromDominance(*context, current_ref,
                                            reduced_domain, dominated_by);
            if (IntersectDomainOfRefWith(context, current_ref, reduced_domain)
                    .unsat()) {
              return kUnsat;
            }

            // We need to update the precomputed quantities.
            const IntegerVariable current_var =
                VarDomination::RefToIntegerVariable(current_ref);
            if (ub_side) {
              CHECK_GE(var_lb_to_ub_diff[current_var], 0);
              max_activity -= var_lb_to_ub_diff[current_var];
            } else {
              CHECK_LE(var_lb_to_ub_diff[current_var], 0);
              min_activity -= var_lb_to_ub_diff[current_var];
            }
            const int64_t new_diff = std::abs(coeff_magnitude * (new_ub - lb));
            if (ub_side) {
              var_lb_to_ub_diff[current_var] = new_diff;
              var_lb_to_ub_diff[NegationOf(current_var)] = -new_diff;
              max_activity += new_diff;
            } else {
              var_lb_to_ub_diff[current_var] = -new_diff;
              var_lb_to_ub_diff[NegationOf(current_var)] = +new_diff;
              min_activity -= new_diff;
            }
          }
        }
      }

      // Restore.
      for (const int ref : ct.linear().vars()) {
        const IntegerVariable ivar = VarDomination::RefToIntegerVariable(ref);
        var_lb_to_ub_diff[ivar] = 0;
        var_lb_to_ub_diff[NegationOf(ivar)] = 0;
      }
    }
    timer.Advance(num_constraints, work2);
  }

  // For any dominance relation still left (i.e. between non-fixed vars), if
  // the variables are Boolean and X is dominated by Y, we can add
  // (X = 1) => (Y = 1). But, as soon as we do that, we break some symmetry
  // and cannot add any incompatible relations.
  //
  // EX: It is possible that X dominates Y and Y dominates X if they are both
  // appearing in exactly the same constraint with the same coefficient.
  //
  // TODO(user): if both variables are in a bool_or, this will allow us to
  // remove the dominated variable. Maybe we should exploit that to decide
  // which implication we add. Or just remove such variable and not add the
  // implications?
  //
  // TODO(user): generalize to non-Booleans?
  int num_added = 0;
  util_intops::StrongVector<IntegerVariable, bool> increase_is_forbidden(
      2 * num_vars, false);
  {
    DeterministicTimer<{.scale = 2.9e-07, .offset = 5.0e-07}> timer(
        context->time_limit());
    int64_t work3 = 0;
    for (int positive_ref = 0; positive_ref < num_vars; ++positive_ref) {
      if (context->IsFixed(positive_ref)) continue;
      if (context->VariableIsNotUsedAnymore(positive_ref)) continue;
      if (context->VariableWasRemoved(positive_ref)) continue;

      // Increase the count for variable in the objective to account for the
      // kObjectiveConstraint in their VarToConstraints() list.
      if (!context->ObjectiveDomainIsConstraining()) {
        const int64_t obj_coeff = context->ObjectiveCoeff(positive_ref);
        if (obj_coeff > 0) {
          can_freely_decrease_count[VarDomination::RefToIntegerVariable(
              positive_ref)]++;
        } else if (obj_coeff < 0) {
          can_freely_decrease_count[NegationOf(
              VarDomination::RefToIntegerVariable(positive_ref))]++;
        }
      }

      for (const int ref : {positive_ref, NegatedRef(positive_ref)}) {
        const IntegerVariable var = VarDomination::RefToIntegerVariable(ref);
        if (increase_is_forbidden[NegationOf(var)]) continue;
        if (can_freely_decrease_count[var] ==
            context->VarToConstraints(positive_ref).size()) {
          // We need to account for domains with holes, hence the
          // ValueAtOrAfter().
          const Domain domain = DomainOfRef(*context, ref);
          const int64_t lb =
              domain.ValueAtOrAfter(can_freely_decrease_until[var]);
          if (lb < domain.Max()) {
            // We have a candidate, however, we need to make sure the dominating
            // variable upper bound didn't change.
            //
            // TODO(user): It looks like testing this is not really necessary.
            // The reductions done by this class seem to be order-independent.
            bool ok = true;
            const absl::Span<const IntegerVariable> dominating_vars =
                var_domination.DominatingVariables(var);
            for (const IntegerVariable dom : dominating_vars) {
              // Note that we assumed that a fixed point was reached before this
              // is called, so modified_domains should have been empty as we
              // entered this function. If not, the code is still correct, but
              // we might miss some reduction, they will still likely be done
              // later though.
              if (increase_is_forbidden[dom] ||
                  context->DomainWasModified(
                      PositiveRef(VarDomination::IntegerVariableToRef(dom)))) {
                ok = false;
                break;
              }
            }
            if (increase_is_forbidden[NegationOf(var)]) {
              ok = false;
            }
            if (ok) {
              // TODO(user): Is this needed?
              increase_is_forbidden[var] = true;
              context->UpdateRuleStats(
                  "domination: dual strengthening using dominance");
              const Domain reduced_domain = Domain(domain.Min(), lb);
              MaybeUpdateRefHintFromDominance(*context, ref, reduced_domain,
                                              dominating_vars);
              if (IntersectDomainOfRefWith(context, ref, reduced_domain)
                      .unsat()) {
                return kUnsat;
              }

              // The rest of the loop only cares about Booleans.
              // And if this was boolean, we would have fixed it.
              // If it became Boolean, we wait for the next call.
              // TODO(user): maybe the last point can be improved.
              continue;
            }
          }
        }

        if (!context->VariableIsUnfixedRepresentative(positive_ref)) continue;
        if (!context->CanBeUsedAsLiteral(positive_ref)) continue;
        const absl::Span<const IntegerVariable> dominating_vars =
            var_domination.DominatingVariables(ref);
        work3 += dominating_vars.size();
        for (const IntegerVariable dom : dominating_vars) {
          if (increase_is_forbidden[dom]) continue;
          const int dom_ref = VarDomination::IntegerVariableToRef(dom);
          if (!context->VariableIsUnfixedRepresentative(dom_ref)) continue;
          if (context->VariableIsNotUsedAnymore(dom_ref)) continue;
          if (!context->CanBeUsedAsLiteral(dom_ref)) continue;
          if (implications.contains({ref, dom_ref})) continue;

          ++num_added;
          context->AddImplication(ref, dom_ref);
          // The newly added implication can break the hint only if the hint
          // value of `ref` is 1 and the hint value of `dom_ref` is 0. In this
          // case the call below fixes it by negating both values. Otherwise it
          // does nothing and thus preserves its feasibility.
          crush.UpdateLiteralsWithDominance(ref, dom_ref);
          implications.insert({ref, dom_ref});
          implications.insert({NegatedRef(dom_ref), NegatedRef(ref)});

          // dom-- or var++ are now forbidden.
          increase_is_forbidden[var] = true;
          increase_is_forbidden[NegationOf(dom)] = true;
        }
      }
    }
    timer.Advance(work3);
  }

  if (num_added > 0) {
    VLOG(1) << "Added " << num_added << " domination implications.";
    context->UpdateRuleStats("domination: added implications", num_added);
  }

  // TODO(user): We should probably be able to do something with this.
  if (saved_num_operations == context->num_presolve_operations()) {
    context->UpdateRuleStats("TODO domination: unexploited dominations");
  }

  return kOk;
}

}  // namespace sat
}  // namespace operations_research
