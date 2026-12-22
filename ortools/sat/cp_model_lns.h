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

#ifndef ORTOOLS_SAT_CP_MODEL_LNS_H_
#define ORTOOLS_SAT_CP_MODEL_LNS_H_

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/types/span.h"
#include "google/protobuf/arena.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_solver_helpers.h"
#include "ortools/sat/integer_base.h"
#include "ortools/sat/sat_parameters.pb.h"
#include "ortools/sat/scheduling_model.h"
#include "ortools/sat/subsolver.h"
#include "ortools/sat/synchronization.h"
#include "ortools/sat/util.h"
#include "ortools/util/adaptative_parameter_value.h"
#include "ortools/util/bitset.h"

namespace operations_research {
namespace sat {

// Neighborhood returned by Neighborhood generators.
struct Neighborhood {
  static constexpr int64_t kDefaultArenaSizePerVariable = 128;

  explicit Neighborhood(int num_variables_hint = 10)
      : arena(std::make_unique<google::protobuf::Arena>(
            google::protobuf::ArenaOptions(
                {.start_block_size = static_cast<size_t>(
                     kDefaultArenaSizePerVariable * num_variables_hint)}))),
        delta(*google::protobuf::Arena::Create<CpModelProto>(arena.get())) {}

  // True if neighborhood generator was able to generate a neighborhood.
  bool is_generated = false;

  // False if an optimal solution to the neighborhood is also an optimal
  // solution to the original model.
  bool is_reduced = false;

  // True if this neighborhood was just obtained by fixing some variables.
  bool is_simple = false;

  // Specification of the delta between the initial model and the lns fragment.
  // The delta will contain all variables from the initial model, potentially
  // with updated domains.
  // It can contain new variables and new constraints, and solution hinting.
  std::unique_ptr<google::protobuf::Arena> arena;
  CpModelProto& delta;

  // Neighborhood Id. Used to identify the neighborhood by a generator.
  // Currently only used by WeightedRandomRelaxationNeighborhoodGenerator.
  // TODO(user): Make sure that the id is unique for each generated
  // neighborhood for each generator.
  int64_t id = 0;

  // Overwrites the name of the neighborhood generator in the logs.
  std::string source_info = "";

  // When true, the LNS subproblem emphasizes LP relaxation solving (e.g. RENS
  // subproblems with unfixed continuous variables).
  bool emphasis_lp = false;

  // Statistics, only filled when is_simple is true.
  int num_relaxed_variables = 0;
  int num_relaxed_variables_in_objective = 0;

  // Only filled when is_simple is true. If we solve the fragment to optimality,
  // then we can just fix the variable listed here to that optimal solution.
  //
  // This can happen if the neighborhood fully covers some parts that are
  // completely independent from the rest of the model. Like for instance an
  // unused but not yet fixed variable.
  //
  // WARNING: all such variables should be fixed at once in a lock-like manner,
  // because there can be multiple optimal solutions on these variables.
  std::vector<int> variables_that_can_be_fixed_to_local_optimum;
};

// Contains pre-computed information about a given CpModelProto that is meant
// to be used to generate LNS neighborhood. This class can be shared between
// more than one generator in order to reduce memory usage.
//
// Note that it implements the SubSolver interface to be able to Synchronize()
// the bounds of the base problem with the external world.
class NeighborhoodGeneratorHelper : public SubSolver {
 public:
  NeighborhoodGeneratorHelper(
      CpModelProto const* model_proto, SatParameters const* parameters,
      SharedResponseManager* shared_response,
      ModelSharedTimeLimit* global_time_limit,
      SharedBoundsManager* shared_bounds = nullptr,
      SharedClausesManager* shared_clauses = nullptr,
      const SchedulingRelaxation* scheduling_relaxation = nullptr);

  // SubSolver interface.
  bool TaskIsAvailable() override { return false; }
  std::function<void()> GenerateTask(int64_t /*task_id*/) override {
    return {};
  }
  void Synchronize() override;

  int NumVariables() const { return model_proto_.variables().size(); }

  // Returns the LNS fragment where the given variables are fixed to the value
  // they take in the given solution.
  //
  // Note that we will first transform 'variables_to_fix' so that it contains
  // only active variables.
  Neighborhood FixGivenVariables(const CpSolverResponse& base_solution,
                                 const Bitset64<int>& variables_to_fix) const;

  // Returns the LNS fragment which will relax all inactive variables and all
  // variables in relaxed_variables.
  Neighborhood RelaxGivenVariables(
      const CpSolverResponse& initial_solution,
      absl::Span<const int> relaxed_variables) const;

  // Returns a neighborhood that corresponds to the full problem.
  Neighborhood FullNeighborhood() const;

  // Returns a neighborhood that will just be skipped.
  // It usually indicates that the generator failed to generate a neighborhood.
  Neighborhood NoNeighborhood() const;

  // Adds solution hinting to the neighborhood from the value of the initial
  // solution.
  void AddSolutionHinting(const CpSolverResponse& initial_solution,
                          CpModelProto* model_proto) const;

  // Indicates if the variable can be frozen. It happens if the variable is
  // non-constant, and if it is a decision variable, or if
  // focus_on_decision_variables is false.
  bool IsActive(int var) const ABSL_SHARED_LOCKS_REQUIRED(graph_mutex_);

  const SchedulingRelaxation* scheduling_relaxation() const {
    return scheduling_relaxation_;
  }

  // Returns the list of "active" variables.
  std::vector<int> ActiveVariables() const {
    std::vector<int> result;
    absl::ReaderMutexLock lock(graph_mutex_);
    result = active_variables_;
    return result;
  }

  int NumActiveVariables() const {
    absl::ReaderMutexLock lock(graph_mutex_);
    return active_variables_.size();
  }

  std::vector<int> ActiveObjectiveVariables() const {
    std::vector<int> result;
    absl::ReaderMutexLock lock(graph_mutex_);
    result = active_objective_variables_;
    return result;
  }

  bool DifficultyMeansFullNeighborhood(double difficulty) const {
    absl::ReaderMutexLock lock(graph_mutex_);
    const int target_size =
        static_cast<int>(std::ceil(difficulty * active_variables_.size()));
    return target_size == active_variables_.size();
  }

  // Returns the vector of active variables. The graph_mutex_ must be
  // locked before calling this method.
  const std::vector<int>& ActiveVariablesWhileHoldingLock() const
      ABSL_SHARED_LOCKS_REQUIRED(graph_mutex_) {
    return active_variables_;
  }

  // Returns the vector of active objective variables. The graph_mutex_ must be
  // locked before calling this method.
  std::vector<int> ActiveObjectiveVariablesWhileHoldingLock() const
      ABSL_SHARED_LOCKS_REQUIRED(graph_mutex_) {
    std::vector<int> result;
    result = active_objective_variables_;
    return result;
  }

  // Returns the vector of objective variables that are not already at their
  // best possible value. The graph_mutex_ must be locked before calling this
  // method.
  std::vector<int> ImprovableObjectiveVariablesWhileHoldingLock(
      const CpSolverResponse& initial_solution) const
      ABSL_SHARED_LOCKS_REQUIRED(graph_mutex_)
          ABSL_LOCKS_EXCLUDED(domain_mutex_);

  // Constraints <-> Variables graph.
  // Important:
  //   - The constraint index is NOT related to the one in the cp_model.
  //   - Only non-constant vars are listed in ConstraintToVar().
  const CompactVectorVector<int, int>& ConstraintToVar() const
      ABSL_SHARED_LOCKS_REQUIRED(graph_mutex_) {
    return constraint_to_var_;
  }
  const CompactVectorVector<int, int>& VarToConstraint() const
      ABSL_SHARED_LOCKS_REQUIRED(graph_mutex_) {
    return var_to_constraint_;
  }

  // Returns all the constraints indices of a given type.
  absl::Span<const int> TypeToConstraints(
      ConstraintProto::ConstraintCase type) const {
    return type_to_constraints_[type];
  }

  CompactVectorVector<int, int> Components() const {
    absl::ReaderMutexLock lock(graph_mutex_);
    return components_;
  }

  // Filters a vector of intervals against the initial_solution, and returns
  // only the active intervals.
  std::vector<int> KeepActiveIntervals(
      absl::Span<const int> unfiltered_intervals,
      const CpSolverResponse& initial_solution) const;

  // Returns the list of indices of active interval constraints according
  // to the initial_solution and the parameter lns_focus_on_performed_intervals.
  // If true, this method returns the list of performed intervals in the
  // solution. If false, it returns all intervals of the model.
  std::vector<int> GetActiveIntervals(
      const CpSolverResponse& initial_solution) const;

  // Returns the list of active rectangles appearing in no_overlap_2d
  // constraints according to the initial_solution and the parameter
  // lns_focus_on_performed_intervals. If true, this method returns the list of
  // performed rectangles in the solution. If false, it returns all rectangles
  // of the model.
  struct ActiveRectangle {
    int x_interval;
    int y_interval;
    // The set of no_overlap_2d constraints that both x_interval and y_interval
    // are participating in.
    absl::flat_hash_set<int> no_overlap_2d_constraints;
  };
  std::vector<ActiveRectangle> GetActiveRectangles(
      const CpSolverResponse& initial_solution) const;

  // Returns the set of unique interval lists appearing in a no_overlap,
  // cumulative, or as a dimension of a no_overlap_2d constraint.
  std::vector<std::vector<int>> GetUniqueIntervalSets() const;

  // Returns one sub-vector per circuit or per individual vehicle circuit in a
  // routes constraint. Each path is non-empty and does not contain any
  // self-looping arcs. Each entry corresponds to the Boolean variable of the
  // arc literal along the path.
  //
  // For a kCircuit constraint that contains fixed-true non-self-loop arcs
  // (e.g., wrap-around depot boundary arcs in a giant-tour multi-vehicle
  // encoding), unrolling starts at a boundary node and splits the tour into
  // separate per-vehicle paths omitting the fixed boundary arcs whenever
  // splitting yields at least two non-empty paths. Otherwise, the circuit is
  // unrolled as a single path starting from the arc with the lowest tail index.
  std::vector<std::vector<int>> GetRoutingPathBooleanVariables(
      const CpSolverResponse& initial_solution) const;

  // Returns all precedences extracted from the scheduling constraint and the
  // initial solution. The precedences will be sorted by the natural order
  // of the pairs of integers.
  std::vector<std::pair<int, int>> GetSchedulingPrecedences(
      const absl::flat_hash_set<int>& ignored_intervals,
      const CpSolverResponse& initial_solution, absl::BitGenRef random) const;

  // Returns a copy of the problem proto with updated domains.
  CpModelProto UpdatedModelProtoCopy() const;

  // Thread-safe.
  //
  // VariablesTouchSymmetries() returns true iff any symmetry touches the given
  // variables.
  //
  // VariablesSplitSymmetries() returns true iff any symmetry is either fully
  // included or fully excluded from the given set of variables. This is here
  // because it is used to decide if we can close a full subproblem with LNS.
  // Maybe there is a better place.
  //
  // TODO(user): right now VariablesSplitSymmetries() does not work because we
  // will still need to disable the symmetry propagation for this component, or
  // use a different system than fixing variables. Using
  // VariablesTouchSymmetries() does not have this problem but is less powerful.
  bool VariablesTouchSymmetries(absl::Span<const int> variables) const;
  bool VariablesSplitSymmetries(absl::Span<const int> variables) const;

  // The initial problem.
  // Note that the domain of the variables are not updated here.
  const CpModelProto& ModelProto() const { return model_proto_; }
  const SatParameters& Parameters() const { return parameters_; }

  const SharedResponseManager& shared_response() const {
    return *shared_response_;
  }

  // TODO(user): Refactor the class to be thread-safe instead, it should be
  // safer and more easily maintainable. Some complication with accessing the
  // variable<->constraint graph efficiently though.

  // Note: This mutex needs to be public for thread annotations.
  mutable absl::Mutex graph_mutex_;

 private:
  void InitializeSymmetryData();

  // Precompute stuff that will never change. During the execution, only the
  // domains of the variables will change, so data that only depends on the
  // constraints need to be computed just once.
  void InitializeHelperData();

  // Recompute most of the class members. This needs to be called when the
  // domains of the variables are updated.
  void RecomputeHelperData();

  // Indicates if a variable is fixed in the model.
  bool IsConstant(int var) const ABSL_SHARED_LOCKS_REQUIRED(domain_mutex_);
  int64_t ConstantValue(int var) const
      ABSL_SHARED_LOCKS_REQUIRED(domain_mutex_);

  // Returns true if the domain on the objective is constraining and we might
  // get a lower objective value at optimum without it.
  bool ObjectiveDomainIsConstraining() const
      ABSL_SHARED_LOCKS_REQUIRED(domain_mutex_, graph_mutex_);

  // Checks if an interval is active w.r.t. the initial_solution.
  // An interval is inactive if and only if it is either unperformed in the
  // solution or constant in the model.
  bool IntervalIsActive(int index,
                        const CpSolverResponse& initial_solution) const
      ABSL_SHARED_LOCKS_REQUIRED(domain_mutex_);

  int GetRepresentative(int var) const ABSL_SHARED_LOCKS_REQUIRED(graph_mutex_);

  const SatParameters& parameters_;
  const CpModelProto& model_proto_;
  int shared_bounds_id_;
  SharedBoundsManager* shared_bounds_;
  SharedClausesManager* shared_clauses_;
  ModelSharedTimeLimit* global_time_limit_;
  SharedResponseManager* shared_response_;
  const SchedulingRelaxation* scheduling_relaxation_ = nullptr;

  // Arena holding the memory of the CpModelProto* of this class. This saves the
  // destruction cost that can take time on problem with millions of
  // variables/constraints.
  std::vector<char> local_arena_storage_;
  std::unique_ptr<google::protobuf::Arena> local_arena_;

  // This proto will only contain the field variables() with an updated version
  // of the domains compared to model_proto_.variables(). We do it like this to
  // reduce the memory footprint of the helper when the model is large.
  //
  // TODO(user): Use custom domain repository rather than a proto?
  CpModelProto model_proto_with_only_variables_ ABSL_GUARDED_BY(domain_mutex_);

  // Constraints by types. This never changes.
  CompactVectorVector<int, int> type_to_constraints_;

  // Info for VariablesSplitSymmetries(). This never changes.
  std::vector<int> var_symmetry_partition_class_;
  std::vector<int> size_of_symmetry_class_;

  // Whether a variable appears in the simplified_model_proto_ objective.
  std::vector<bool> is_in_objective_;
  // If a variable has a positive coefficient in the simplified_model_proto_
  // objective.
  std::vector<bool> has_positive_objective_coefficient_;

  // A copy of CpModelProto where we did some basic presolving to remove all
  // constraints that are always true. The Variable-Constraint graph is based on
  // this model. Note that only the constraints and objective fields are present
  // here.
  CpModelProto* simplified_model_proto_ ABSL_GUARDED_BY(graph_mutex_);

  // Variable-Constraint graph. The objective is also considered if it is
  // constraining.
  // We replace an interval by its variables in the scheduling constraints.
  CompactVectorVector<int, int> constraint_to_var_
      ABSL_GUARDED_BY(graph_mutex_);
  CompactVectorVector<int, int> var_to_constraint_
      ABSL_GUARDED_BY(graph_mutex_);

  // Connected components of the variable-constraint graph. If a variable is
  // constant or non-representative, it will not appear in any component and
  // var_to_component_index_[var] will be -1.
  CompactVectorVector<int, int> components_ ABSL_GUARDED_BY(graph_mutex_);
  std::vector<int> var_to_component_index_ ABSL_GUARDED_BY(graph_mutex_);

  // The set of active variables which is currently the list of non-constant,
  // representative variables. It is stored both as a list and as a set (using a
  // Boolean vector).
  std::vector<bool> active_variables_set_ ABSL_GUARDED_BY(graph_mutex_);
  std::vector<int> active_variables_ ABSL_GUARDED_BY(graph_mutex_);

  // The representative of each variable (for the equivalence relations in the
  // SharedClausesManager). The representative of a Boolean variable can be a
  // negative reference. Can be empty if shared_clauses_ is null.
  std::vector<int> var_to_representative_ ABSL_GUARDED_BY(graph_mutex_);

  // The list of non-constant representative variables appearing in the
  // simplified_model_proto_ objective.
  std::vector<int> active_objective_variables_ ABSL_GUARDED_BY(graph_mutex_);

  std::vector<int> tmp_row_;

  mutable absl::Mutex domain_mutex_ ABSL_ACQUIRED_AFTER(graph_mutex_);
};

// Base class for a CpModelProto neighborhood generator.
class NeighborhoodGenerator {
 public:
  NeighborhoodGenerator(absl::string_view name,
                        NeighborhoodGeneratorHelper const* helper)
      : name_(name),
        helper_(*helper),
        deterministic_limit_(
            helper->Parameters().lns_initial_deterministic_limit()),
        max_presolve_deterministic_limit_(
            helper->Parameters().has_lns_max_presolve_deterministic_limit()
                ? helper->Parameters().lns_max_presolve_deterministic_limit()
                : std::max(helper->Parameters()
                               .lns_max_presolve_deterministic_limit(),
                           helper->Parameters()
                               .lns_initial_presolve_deterministic_limit())),
        initial_presolve_deterministic_limit_(std::min(
            helper->Parameters().lns_initial_presolve_deterministic_limit(),
            max_presolve_deterministic_limit_)),
        presolve_deterministic_limit_(initial_presolve_deterministic_limit_),
        difficulty_(helper->Parameters().lns_initial_difficulty()) {}
  virtual ~NeighborhoodGenerator() = default;

  using ActiveRectangle = NeighborhoodGeneratorHelper::ActiveRectangle;

  // Adds solve data about one "solved" neighborhood.
  struct SolveData {
    // The status of the sub-solve.
    CpSolverStatus status = CpSolverStatus::UNKNOWN;

    // The difficulty when this neighborhood was generated.
    double difficulty = 0.0;

    // The deterministic time limit given to the solver for this neighborhood.
    double deterministic_limit = 0.0;

    // The time it took to solve this neighborhood.
    double deterministic_time = 0.0;

    // Deterministic time limit and time for the presolve of this neighborhood.
    double presolve_deterministic_limit = 0.0;
    double presolve_deterministic_time = 0.0;
    bool presolve_limit_reached = false;

    // Objective information. These only refer to the "internal" objective
    // without scaling or offset so we are exact and it is always in the
    // minimization direction.
    // - The initial best objective is the one of the best known solution at the
    //   time the neighborhood was generated.
    // - The base objective is the one of the base solution from which this
    //   neighborhood was generated.
    // - The new objective is the objective of the best solution found by
    //   solving the neighborhood.
    IntegerValue initial_best_objective = IntegerValue(0);
    IntegerValue base_objective = IntegerValue(0);
    IntegerValue new_objective = IntegerValue(0);

    // For debugging.
    int task_id = 0;

    // This is just used to construct a deterministic order for the updates.
    bool operator<(const SolveData& o) const;
  };

  // Generates a "local" subproblem for the given seed.
  //
  // The data,difficulty will be in [0, 1] and is related to the asked
  // neighborhood size (and thus local problem difficulty). A difficulty of 0.0
  // means empty neighborhood and a difficulty of 1.0 means the full problem.
  // The algorithm should try to generate a neighborhood according to this
  // difficulty which will be dynamically adjusted depending on whether or not
  // we can solve the subproblem in a given time limit.
  //
  // The given initial_solution should contain a feasible solution to the
  // initial CpModelProto given to this class. Any solution to the returned
  // CPModelProto should also be valid solution to the same initial model.
  //
  // This function should be thread-safe.
  virtual Neighborhood Generate(const CpSolverResponse& initial_solution,
                                SolveData& data, absl::BitGenRef random) = 0;

  // Returns true if the neighborhood generator can generate a neighborhood.
  virtual bool ReadyToGenerate() const;

  // Uses UCB1 algorithm to compute the score (Multi armed bandit problem).
  // Details are at
  // https://lilianweng.github.io/lil-log/2018/01/23/the-multi-armed-bandit-problem-and-its-solutions.html.
  // 'total_num_calls' should be the sum of calls across all generators part of
  // the multi-armed bandit problem.
  // If the generator is called less than 10 times then the method returns
  // infinity as score in order to get more data about the generator
  // performance.
  double GetUCBScore(int64_t total_num_calls) const;

  void AddSolveData(SolveData data) {
    absl::MutexLock mutex_lock(generator_mutex_);
    solve_data_.push_back(data);
  }

  // Process all the recently added solve data and update this generator's
  // score and difficulty. This returns a list of the deterministic times of
  // each SolveData.
  absl::Span<const double> Synchronize();

  // Returns a short description of the generator.
  std::string name() const { return name_; }

  // Number of times this generator was called.
  int64_t num_calls() const {
    absl::MutexLock mutex_lock(generator_mutex_);
    return num_calls_;
  }

  // Number of times the neighborhood was fully solved (OPTIMAL/INFEASIBLE).
  int64_t num_fully_solved_calls() const {
    absl::MutexLock mutex_lock(generator_mutex_);
    return num_fully_solved_calls_;
  }

  // Out of num_calls(), how many improved the given solution.
  int64_t num_improving_calls() const {
    absl::MutexLock mutex_lock(generator_mutex_);
    return num_improving_calls_;
  }

  // Returns the number of the last calls to this generator that didn't improve
  // the best solution. Note that this counts improvements to the best known
  // solution, not the base one used to generate one neighborhood.
  int64_t num_consecutive_non_improving_calls() const {
    absl::MutexLock mutex_lock(generator_mutex_);
    return num_consecutive_non_improving_calls_;
  }

  // The current difficulty of this generator
  double difficulty() const {
    absl::MutexLock mutex_lock(generator_mutex_);
    return difficulty_.value();
  }

  // The current time limit that the sub-solve should use on this generator.
  double deterministic_limit() const {
    absl::MutexLock mutex_lock(generator_mutex_);
    return deterministic_limit_;
  }

  // The current presolve time limit that the sub-solve should use on this
  // generator.
  double presolve_deterministic_limit() const {
    absl::MutexLock mutex_lock(generator_mutex_);
    return presolve_deterministic_limit_;
  }

 protected:
  const std::string name_;
  const NeighborhoodGeneratorHelper& helper_;
  mutable absl::Mutex generator_mutex_;
  double deterministic_limit_ = 0.1;
  const double max_presolve_deterministic_limit_;
  const double initial_presolve_deterministic_limit_;
  double presolve_deterministic_limit_ = 0.5;

 private:
  std::vector<SolveData> solve_data_;
  std::vector<double> tmp_dtimes_;

  // Current parameters to be used when generating/solving a neighborhood with
  // this generator. Only updated on Synchronize().
  AdaptiveParameterValue difficulty_;

  // Current statistics of the last solved neighborhood.
  // Only updated on Synchronize().
  int64_t num_calls_ = 0;
  int64_t num_fully_solved_calls_ = 0;
  int64_t num_improving_calls_ = 0;
  int64_t num_consecutive_non_improving_calls_ = 0;
  int64_t next_time_limit_bump_ = 50;
  double current_average_ = 0.0;
};

// Pick a random subset of variables.
//
// TODO(user): In the presence of connected components, this should just work
// on one of them.
class RelaxRandomVariablesGenerator : public NeighborhoodGenerator {
 public:
  explicit RelaxRandomVariablesGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}
  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Pick a random subset of constraints and relax all the variables of these
// constraints. Note that to satisfy the difficulty, we might not relax all the
// variables of the "last" constraint.
//
// TODO(user): In the presence of connected components, this should just work
// on one of them.
class RelaxRandomConstraintsGenerator : public NeighborhoodGenerator {
 public:
  explicit RelaxRandomConstraintsGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}
  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Pick a random subset of variables that are constructed by a BFS in the
// variable <-> constraint graph. That is, pick a random variable, then all the
// variables connected by some constraint to the first one, and so on. The
// variables of the last "level" are selected randomly.
//
// Note that in the presence of connected components, this works correctly
// already.
class VariableGraphNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit VariableGraphNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}
  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// This randomly extends a working set of variables by one variable directly
// connected to that set.
class ArcGraphNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit ArcGraphNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}
  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// This generates a neighborhood only when the problem is split into
// several connected components and one of them is small enough for it to be
// considered trivial.
class SmallComponentNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit SmallComponentNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;

  bool ReadyToGenerate() const final;

 private:
  static constexpr int kNumVarsConsideredTrivial = 40;
};

// Pick a random subset of constraints and relax all of their variables. We are
// a bit smarter than this because after the first constraint is selected, we
// only select constraints that share at least one variable with the already
// selected constraints. The variables from the "last" constraint are selected
// randomly.
class ConstraintGraphNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit ConstraintGraphNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}
  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// The idea here is to try to generate a random neighborhood incrementally in
// such a way that we have at various points a "minimum connection" in terms of
// constraints or variables to the outside world.
//
// This is inspired by what would be a good neighborhood if one were to use
// a tree decomposition of the constraint-variable graph with small treewidth.
//
// TODO(user): Doing the full heuristic treewidth decomposition is probably
// better because when we grow the current neighborhood, just using local
// connection to the current candidate is probably not enough to orient the
// search towards a good final neighborhood.
class DecompositionGraphNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit DecompositionGraphNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}
  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Solves a local branching LP and greedily picks a set of variables with the
// largest differences between the initial and local branching LP solutions,
// breaking ties uniformly at random.
//
// This is based on Huang et al., "Local Branching Relaxation Heuristics for
// Integer Linear Programs", 2023.
class LocalBranchingLpBasedNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  LocalBranchingLpBasedNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name,
      ModelSharedTimeLimit* const global_time_limit, SharedClasses* shared)
      : NeighborhoodGenerator(name, helper),
        global_time_limit_(global_time_limit),
        shared_(shared) {
    // Given that we spend time generating a good neighborhood, it sounds
    // reasonable to spend a bit more time solving it too.
    deterministic_limit_ = 2.5;
  }

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;

 private:
  ModelSharedTimeLimit* const global_time_limit_;
  SharedClasses* const shared_;
};

// Helper method for the scheduling neighborhood generators. Returns a
// neighborhood defined from the given set of intervals to relax. For each
// scheduling constraint, it adds strict relation order between the non-relaxed
// intervals.
Neighborhood GenerateSchedulingNeighborhoodFromRelaxedIntervals(
    absl::Span<const int> intervals_to_relax,
    absl::Span<const int> variables_to_fix,
    const CpSolverResponse& initial_solution, absl::BitGenRef random,
    const NeighborhoodGeneratorHelper& helper);

// Helper method for the scheduling neighborhood generators. Returns a
// full neighborhood enriched with the set of precedences passed to the generate
// method.
Neighborhood GenerateSchedulingNeighborhoodFromIntervalPrecedences(
    absl::Span<const std::pair<int, int>> precedences,
    const CpSolverResponse& initial_solution,
    const NeighborhoodGeneratorHelper& helper);

// Only makes sense for scheduling problems. This selects a random set of
// intervals of the problem according to the difficulty. Then, for each
// scheduling constraint, it adds strict relation order between the non-relaxed
// intervals.
class RandomIntervalSchedulingNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  explicit RandomIntervalSchedulingNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Only makes sense for scheduling problems. This selects a random set of
// precedences between intervals of the problem according to the difficulty.
// These precedences are extracted from the scheduling constraints and their
// configuration in the current solution. Then it adds the kept precedences to
// the model.
class RandomPrecedenceSchedulingNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  explicit RandomPrecedenceSchedulingNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Similar to SchedulingNeighborhoodGenerator except the set of intervals that
// are relaxed are from a specific random time interval.
class SchedulingTimeWindowNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit SchedulingTimeWindowNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Similar to SchedulingTimeWindowNeighborhoodGenerator except that it relaxes
// one independent time window per resource (1 for each dimension in the
// no_overlap_2d case).
class SchedulingResourceWindowsNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  explicit SchedulingResourceWindowsNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper,
      const std::vector<std::vector<int>>& intervals_in_constraints,
      absl::string_view name)
      : NeighborhoodGenerator(name, helper),
        intervals_in_constraints_(intervals_in_constraints) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;

 private:
  const std::vector<std::vector<int>> intervals_in_constraints_;
};

// Similar to SchedulingResourceWindowsNeighborhoodGenerator except for
// unexpanded reservoir constraints: sorts all events across enforced reservoir
// constraints by their incumbent time, relaxes a contiguous time window meeting
// the difficulty, and fixes the time/demand/presence variables of events
// outside the window (except variables shared with relaxed events).
class ReservoirTimeWindowNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit ReservoirTimeWindowNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Only makes sense for problems with no_overlap_2d constraints. This selects a
// random set of rectangles (i.e. a pair of intervals) of the problem according
// to the difficulty. Then fixes all variables in the selected intervals.
class RandomRectanglesPackingNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  explicit RandomRectanglesPackingNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Only makes sense for problems with no_overlap_2d constraints. This selects
// one random rectangle and relaxes the closest rectangles to it.
class RectanglesPackingRelaxOneNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  explicit RectanglesPackingRelaxOneNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Only makes sense for problems with no_overlap_2d constraints. This selects
// two random rectangles and relaxes them alongside the closest rectangles to
// each one of them. The idea is that this will find a better solution when
// there is a cost function that would be improved by swapping the two
// rectangles.
class RectanglesPackingRelaxTwoNeighborhoodsGenerator
    : public NeighborhoodGenerator {
 public:
  explicit RectanglesPackingRelaxTwoNeighborhoodsGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Only makes sense for problems with no_overlap_2d constraints. This selects a
// random set of rectangles (i.e. a pair of intervals) of the problem according
// to the difficulty. Then adds all implied precedences from the current
// positions of the rectangles in this selected subset.
class RandomPrecedencesPackingNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  explicit RandomPrecedencesPackingNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Only makes sense for problems with no_overlap_2d constraints. This selects a
// slice on one dimension, and fixes the variables of all rectangles not
// strictly included in this slice.
class SlicePackingNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit SlicePackingNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// This routing-based LNS generator will relax random arcs in all the paths of
// the circuit or routes constraints.
class RoutingRandomNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  RoutingRandomNeighborhoodGenerator(NeighborhoodGeneratorHelper const* helper,
                                     absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// This routing-based LNS generator will relax small sequences of arcs randomly
// chosen in all the paths of the circuit or routes constraints.
class RoutingPathNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  RoutingPathNeighborhoodGenerator(NeighborhoodGeneratorHelper const* helper,
                                   absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// This routing-based LNS generator aims at relaxing one full path, and makes
// some room on the other paths to absorb the nodes of the relaxed path.
//
// In order to do so, it will relax the first and the last arc of each path in
// the circuit or routes constraints. Then it will relax all arc literals in one
// random path. Then it will relax random arcs in the remaining paths until it
// reaches the given difficulty.
class RoutingFullPathNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  RoutingFullPathNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Shaw relatedness ruin-and-recreate LNS generator for routing problems.
//
// Selects a random enforced kRoutes or kCircuit constraint and a random visited
// customer `seed_node`, then ranks all visited customers by a normalized
// relatedness score:
//   0.6 * cost_term + 0.3 * dim_term + U(0, 0.2),
// where `cost_term` is the minimum direct objective arc cost incident to
// `seed_node` (normalized by the maximum finite arc cost, or 1.5 if no direct
// arc exists) and `dim_term` is the average normalized difference in evaluated
// kRoutes dimension cumul expressions (0 when no dimensions are populated).
//
// Relaxes the incoming, outgoing, and self-loop arc variables of the top-K
// related customers (plus a `difficulty`-fraction of unvisited optional
// customers' self-arcs) and fixes only the remaining active arcs from the
// reference solution, leaving all inactive reconnection arcs free.
class RoutingShawRelatednessNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  RoutingShawRelatednessNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name);

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;

 private:
  // Objective coefficients for positive variable indices appearing as literals
  // in kRoutes or kCircuit constraints (computed once at construction).
  absl::flat_hash_map<int, int64_t> var_to_obj_coeff_;
};

// Cross-route string ruin-and-recreate LNS generator for routing problems.
//
// Uses `GetRoutingPathBooleanVariables` to obtain active vehicle paths (and
// splits a single long circuit of length >= 8 into two virtual halves so
// cross-string exchange still applies to single-tour TSP/TSPTW models). Draws
// a target string count in [2, 4] to size each string, then iterates over
// paths in random order, relaxing one contiguous string of arcs per path until
// the relaxation budget (`difficulty * |all_path_variables|`) is reached.
class RoutingCrossRouteStringNeighborhoodGenerator
    : public NeighborhoodGenerator {
 public:
  RoutingCrossRouteStringNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper, absl::string_view name)
      : NeighborhoodGenerator(name, helper) {}

  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;
};

// Generates a neighborhood by fixing the variables to solutions reported in
// various repositories. This is inspired from RINS published in "Exploring
// relaxation induced neighborhoods to improve MIP solutions" 2004 by E. Danna
// et al.
//
// If incomplete_solutions is provided, this generates a neighborhood by fixing
// the variable values to a solution in the SharedIncompleteSolutionManager and
// ignores the other repositories.
//
// Otherwise, if response_manager is not provided, this generates a neighborhood
// using only the linear/general relaxation values. The domains of the variables
// are reduced to the integer values around their lp solution/relaxation
// solution values. This was published in "RENS – The Relaxation Enforced
// Neighborhood" 2009 by Timo Berthold.
class RelaxationInducedNeighborhoodGenerator : public NeighborhoodGenerator {
 public:
  explicit RelaxationInducedNeighborhoodGenerator(
      NeighborhoodGeneratorHelper const* helper,
      const SharedResponseManager* response_manager,
      const SharedLPSolutionRepository* lp_solutions,
      SharedIncompleteSolutionManager* incomplete_solutions,
      absl::string_view name)
      : NeighborhoodGenerator(name, helper),
        response_manager_(response_manager),
        lp_solutions_(lp_solutions),
        incomplete_solutions_(incomplete_solutions) {
    CHECK(lp_solutions_ != nullptr);
    CHECK(incomplete_solutions != nullptr);
  }

  // Both initial solution and difficulty values are ignored.
  Neighborhood Generate(const CpSolverResponse& initial_solution,
                        SolveData& data, absl::BitGenRef random) final;

  // Returns true if the required solutions are available.
  bool ReadyToGenerate() const override;

 private:
  const SharedResponseManager* response_manager_;
  const SharedLPSolutionRepository* lp_solutions_;
  SharedIncompleteSolutionManager* incomplete_solutions_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CP_MODEL_LNS_H_
