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

#ifndef ORTOOLS_SAT_PRESOLVE_CP_MODEL_TABLE_H_
#define ORTOOLS_SAT_PRESOLVE_CP_MODEL_TABLE_H_

#include <cstdint>
#include <limits>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/container/inlined_vector.h"
#include "absl/types/span.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/presolve/presolve_context.h"

namespace operations_research {
namespace sat {

// Normalizes the table constraint so every column expression has the form
// `1 * var + 0` with distinct unfixed variables, removing unreachable tuples,
// fixed columns, and columns which have the same variable as a previous column,
// and sorting the remaining tuples.
void NormalizeTable(PresolveContext* context, ConstraintProto* ct);

// Replaces the flattened tuples of `table` by `values`. Shared arrays are
// immutable during presolve, so if the tuples were stored in a shared array,
// the new ones are stored in a (deduplicated) shared array too. Otherwise they
// are stored inline.
void SetTableValues(absl::Span<const int64_t> values, PresolveContext* context,
                    TableConstraintProto* table);

// Returns true if `ct.table()` has fixed, scaled, offset, or duplicate-variable
// expressions (or an unnormalized empty-tuples representation) requiring a
// `NormalizeTable()` pass before expansion.
bool TableNeedsNormalization(const ConstraintProto& ct,
                             const PresolveContext& context);

// This method tries to compress a list of tuples by merging complementary
// tuples, that is a set of tuples that only differ on one variable, and that
// cover the domain of the variable. In that case, it will keep only one tuple,
// and replace the value for that variable by any_value, the equivalent of '*'
// in regexps.
//
// This method is exposed for testing purposes.
constexpr int64_t kTableAnyValue = kint64min;
void CompressTuples(absl::Span<const int64_t> domain_sizes,
                    std::vector<std::vector<int64_t>>* tuples,
                    bool compress_first_column = true);

// Similar to CompressTuples() but produces a final table where each cell is
// a set of values. This should result in a table that can still be encoded
// efficiently in SAT but with fewer tuples and thus fewer extra Booleans. Note
// that if a set of values is empty, it is interpreted as "any" so we can gain
// some space.
//
// The passed tuples vector is used as temporary memory and is destroyed.
// We interpret kTableAnyValue as an "any" tuple.
//
// TODO(user): To reduce memory, we could return some absl::Span in the last
// layer instead of vector.
//
// TODO(user): The final compression depends on the order of the variables.
// For instance the table (1,1)(1,2)(1,3),(1,4),(2,3) can either be compressed
// as (1,*)(2,3) or (1,{1,2,4})({1,3},3). More experiments are needed to devise
// a better heuristic. It might for example be good to call CompressTuples()
// first.
std::vector<std::vector<absl::InlinedVector<int64_t, 2>>> FullyCompressTuples(
    absl::Span<const int64_t> domain_sizes,
    std::vector<std::vector<int64_t>>* tuples,
    bool compress_first_column = true);

// Fills and propagates the set of reachable states/labels.
void PropagateAutomaton(const AutomatonConstraintProto& proto,
                        const PresolveContext& context,
                        std::vector<absl::flat_hash_set<int64_t>>* states,
                        std::vector<absl::flat_hash_set<int64_t>>* labels);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_PRESOLVE_CP_MODEL_TABLE_H_
