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

#ifndef ORTOOLS_SAT_AUTOMATON_H_
#define ORTOOLS_SAT_AUTOMATON_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <tuple>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/model.h"
#include "ortools/sat/sat_base.h"
#include "ortools/sat/util.h"

namespace operations_research {
namespace sat {

// Immutable, strictly layered, bottom-up Bryant-reduced deterministic layered
// DAG compiled from an AutomatonConstraintProto (possibly cyclic). Safe to
// share across multiple constraints and solver worker threads.
struct CompiledAutomaton {
  struct Edge {
    int32_t tail = 0;     // Node index in layer k.
    int32_t head = 0;     // Node index in layer k + 1.
    int32_t val_idx = 0;  // Index into Layer::values.
  };

  struct Layer {
    int32_t num_nodes = 0;
    // Sorted distinct transition labels leaving this layer.
    std::vector<int64_t> values;
    // Edges sorted by (tail, val_idx) so each tail's outgoing edges are
    // contiguous in [out_starts[u], out_starts[u + 1]).
    std::vector<Edge> edges;
    std::vector<int32_t> out_starts;
    // Incoming edge indices (into `edges`) grouped by head in layer k + 1.
    CompactVectorVector<int, int32_t> in_edges;
    // Edge indices (into `edges`) grouped by val_idx.
    CompactVectorVector<int, int32_t> val_edges;
  };

  int num_layers = 0;
  bool is_empty = false;
  // Layers 0 .. num_layers - 1. When !is_empty, layer 0 has 1 node (root = 0)
  // and the sink layer num_layers has 1 node (sink = 0).
  std::vector<Layer> layers;
  // Flat node offset for each layer 0 .. num_layers (size = num_layers + 1).
  std::vector<int32_t> layer_node_offset;
  int32_t total_nodes = 0;
  // Flat value offset for each layer 0 .. num_layers - 1.
  std::vector<int32_t> layer_val_offset;
  int32_t total_values = 0;
  int64_t total_edges = 0;
};

// Unrolls `proto` for `proto.exprs_size()` steps, prunes unreachable and
// non-co-reachable states, and applies bottom-up Bryant reduction. The
// transitions of `proto` may be stored in shared arrays of `model`. This does
// not depend on the domains of the expressions, so every node is on a path
// from the root to the sink, and every value of a layer is the label of at
// least one edge of this layer.
std::shared_ptr<const CompiledAutomaton> CompileAutomaton(
    const CpModelProto& model, const AutomatonConstraintProto& proto);

// Computes the generalized arc consistent support of a non-empty compiled
// automaton with at least one layer: `allowed` and `supported` are indexed by
// flat value index (layer_val_offset[k] + val_idx), and `supported` is set to
// true exactly for the values that label an edge of a root to sink path only
// using allowed values. Returns false iff there is no such path. This runs in
// O(total_nodes + total_edges + total_values).
bool ComputeAutomatonSupport(const CompiledAutomaton& automaton,
                             const std::vector<bool>& allowed,
                             std::vector<bool>* supported);

// Thread-safe cache of CompiledAutomaton instances keyed by the automaton
// structure (number of steps, starting state, final states, and transition
// arrays). Shared across constraints and worker threads.
class SharedAutomatonCache {
 public:
  std::shared_ptr<const CompiledAutomaton> GetOrCompile(
      const CpModelProto& model, const AutomatonConstraintProto& proto);

 private:
  struct Entry {
    int num_layers = 0;
    int64_t starting_state = 0;
    std::vector<int64_t> final_states;
    std::vector<int64_t> tail;
    std::vector<int64_t> label;
    std::vector<int64_t> head;
    std::shared_ptr<const CompiledAutomaton> automaton;
  };

  static bool EntryMatches(const Entry& entry, int num_layers,
                           int64_t starting_state,
                           absl::Span<const int64_t> sorted_finals,
                           absl::Span<const int64_t> tails,
                           absl::Span<const int64_t> labels,
                           absl::Span<const int64_t> heads);

  mutable absl::Mutex mutex_;
  absl::flat_hash_map<size_t, std::vector<Entry>> cache_
      ABSL_GUARDED_BY(mutex_);
};

// Memo of the CompiledAutomaton of the automata whose transitions are all
// stored in shared arrays of one CpModelProto, keyed by (number of steps,
// starting state, sorted final states, tail, head and label array indices).
// This avoids hashing and comparing the possibly huge shared arrays in
// SharedAutomatonCache::GetOrCompile() once per constraint. The memo is reset
// when used with another model, and Clear() must be called when the shared
// arrays of the model are remapped.
class AutomatonMemo {
 public:
  std::shared_ptr<const CompiledAutomaton> GetOrCompile(
      const CpModelProto& model, const AutomatonConstraintProto& proto,
      SharedAutomatonCache* cache);

  void Clear() {
    model_ = nullptr;
    automata_.clear();
  }

 private:
  const CpModelProto* model_ = nullptr;
  absl::flat_hash_map<
      std::tuple<int, int64_t, std::vector<int64_t>, int, int, int>,
      std::shared_ptr<const CompiledAutomaton>>
      automata_;
};

// Loads an automaton constraint using a native GAC propagator with lazy clause
// generation (LCG) explanations. Supports optional enforcement literals, affine
// expressions, fixed expressions, and repeated variables. The transitions of
// `proto` may be stored in shared arrays of `model_proto`, which must be the
// only CpModelProto loaded in `model`.
void AddAutomatonConstraint(absl::Span<const Literal> enforcement_literals,
                            absl::Span<const AffineExpression> expressions,
                            const CpModelProto& model_proto,
                            const AutomatonConstraintProto& proto,
                            Model* model);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_AUTOMATON_H_
