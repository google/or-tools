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

// A pybind11 wrapper for knapsack_solver.

#include "ortools/algorithms/knapsack_solver.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "ortools/algorithms/python/knapsack_solver_doc.h"
#include "pybind11/pybind11.h"
#include "pybind11/pytypes.h"
#include "pybind11/stl.h"

using ::operations_research::KnapsackSolver;

namespace py = pybind11;
using ::py::arg;

namespace {

constexpr int kMaxNumberOfBruteForceItems = 30;
constexpr int kMaxNumberOf64Items = 64;
// Dynamic programming and divide-and-conquer allocate O(capacity) vectors.
constexpr int64_t kMaxDpCapacity = 100'000'000;
// Keep total profits strictly below 2^53 so double-based efficiency, MIP, and
// CP-SAT objective conversions remain exact and cannot overflow int64.
constexpr int64_t kMaxProfitSum = (int64_t{1} << 53) - 1;

bool IsSingleDimensionSolver(KnapsackSolver::SolverType solver_type) {
  switch (solver_type) {
    case KnapsackSolver::KNAPSACK_BRUTE_FORCE_SOLVER:
    case KnapsackSolver::KNAPSACK_64ITEMS_SOLVER:
    case KnapsackSolver::KNAPSACK_DYNAMIC_PROGRAMMING_SOLVER:
    case KnapsackSolver::KNAPSACK_DIVIDE_AND_CONQUER_SOLVER:
      return true;
    default:
      return false;
  }
}

bool IsCapacityIndexedSolver(KnapsackSolver::SolverType solver_type) {
  return solver_type == KnapsackSolver::KNAPSACK_DYNAMIC_PROGRAMMING_SOLVER ||
         solver_type == KnapsackSolver::KNAPSACK_DIVIDE_AND_CONQUER_SOLVER;
}

class PyKnapsackSolver {
 public:
  PyKnapsackSolver(KnapsackSolver::SolverType solver_type,
                   const std::string& solver_name)
      : solver_(solver_type, solver_name), solver_type_(solver_type) {}

  void Init(const std::vector<int64_t>& profits,
            const std::vector<std::vector<int64_t>>& weights,
            const std::vector<int64_t>& capacities) {
    if (weights.size() != capacities.size()) {
      throw py::value_error("weights and capacities must have the same length");
    }
    if (weights.empty()) {
      throw py::value_error("weights and capacities must not be empty");
    }
    if (IsSingleDimensionSolver(solver_type_) && weights.size() != 1) {
      throw py::value_error(
          "This solver type only supports single-dimension problems "
          "(len(weights) == 1)");
    }
    if (solver_type_ == KnapsackSolver::KNAPSACK_BRUTE_FORCE_SOLVER &&
        profits.size() > kMaxNumberOfBruteForceItems) {
      throw py::value_error(
          "KNAPSACK_BRUTE_FORCE_SOLVER supports at most 30 items");
    }
    if (solver_type_ == KnapsackSolver::KNAPSACK_64ITEMS_SOLVER &&
        profits.size() > kMaxNumberOf64Items) {
      throw py::value_error(
          "KNAPSACK_64ITEMS_SOLVER supports at most 64 items");
    }
    constexpr int64_t kMaxInt64 = std::numeric_limits<int64_t>::max();
    int64_t profit_sum = 0;
    for (const int64_t p : profits) {
      if (p < 0) {
        throw py::value_error("Profits must be non-negative");
      }
      if (p > kMaxProfitSum - profit_sum) {
        throw py::value_error(
            "Sum of profits exceeds maximum supported value (2^53 - 1)");
      }
      profit_sum += p;
    }
    for (size_t d = 0; d < capacities.size(); ++d) {
      const int64_t c = capacities[d];
      if (c < 0) {
        throw py::value_error("Capacities must be non-negative");
      }
      if (IsCapacityIndexedSolver(solver_type_) && c > kMaxDpCapacity) {
        throw py::value_error(
            "Capacity exceeds maximum supported by dynamic programming / "
            "divide-and-conquer solvers");
      }
      const auto& dim_weights = weights[d];
      if (dim_weights.size() != profits.size()) {
        throw py::value_error(
            "Each weight vector must have the same length as profits");
      }
      int64_t total = c;
      for (const int64_t w : dim_weights) {
        if (w < 0) {
          throw py::value_error("Weights must be non-negative");
        }
        if (w > kMaxInt64 - total) {
          throw py::value_error("Capacity plus sum of weights overflows int64");
        }
        total += w;
      }
    }
    num_items_ = static_cast<int>(profits.size());
    initialized_ = true;
    solved_ = false;
    empty_problem_ = profits.empty();
    if (!empty_problem_) {
      solver_.set_use_reduction(pending_use_reduction_);
      solver_.Init(profits, weights, capacities);
    }
  }

  int64_t Solve() {
    if (!initialized_) {
      throw py::value_error("init() must be called before solve()");
    }
    if (empty_problem_) {
      solved_ = true;
      return 0;
    }
    const int64_t profit = solver_.Solve();
    solved_ = true;
    return profit;
  }

  bool BestSolutionContains(int item_id) const {
    if (item_id < 0 || item_id >= num_items_) {
      throw py::index_error("item_id out of range");
    }
    if (!solved_) {
      throw py::value_error(
          "solve() must be called before best_solution_contains()");
    }
    return solver_.BestSolutionContains(item_id);
  }

  bool IsSolutionOptimal() const {
    if (empty_problem_) {
      return solved_;
    }
    return solver_.IsSolutionOptimal();
  }

  void set_time_limit(double time_limit_seconds) {
    if (!(time_limit_seconds >= 0.0)) {
      throw py::value_error("time_limit_seconds must be non-negative");
    }
    solver_.set_time_limit(time_limit_seconds);
  }

  void set_use_reduction(bool use_reduction) {
    // Defer applying to `solver_` until the next Init() so toggling this flag
    // after Init() cannot corrupt BestSolutionContains().
    pending_use_reduction_ = use_reduction;
  }

 private:
  KnapsackSolver solver_;
  const KnapsackSolver::SolverType solver_type_;
  int num_items_ = 0;
  bool initialized_ = false;
  bool solved_ = false;
  bool empty_problem_ = false;
  bool pending_use_reduction_ = true;
};

}  // namespace

PYBIND11_MODULE(knapsack_solver, m) {
  py::class_<PyKnapsackSolver>(m, "KnapsackSolver",
                               DOC(operations_research, KnapsackSolver))
      .def(py::init<KnapsackSolver::SolverType, const std::string&>())
      .def("init", &PyKnapsackSolver::Init,
           DOC(operations_research, KnapsackSolver, Init), arg("profits"),
           arg("weights"), arg("capacities"))
      .def("solve", &PyKnapsackSolver::Solve,
           DOC(operations_research, KnapsackSolver, Solve))
      .def("best_solution_contains", &PyKnapsackSolver::BestSolutionContains,
           DOC(operations_research, KnapsackSolver, BestSolutionContains),
           arg("item_id"))
      .def("is_solution_optimal", &PyKnapsackSolver::IsSolutionOptimal,
           DOC(operations_research, KnapsackSolver, IsSolutionOptimal))
      .def("set_time_limit", &PyKnapsackSolver::set_time_limit,
           DOC(operations_research, KnapsackSolver, set_time_limit),
           arg("time_limit_seconds"))
      .def("set_use_reduction", &PyKnapsackSolver::set_use_reduction,
           DOC(operations_research, KnapsackSolver, set_use_reduction),
           arg("use_reduction"));

  py::enum_<KnapsackSolver::SolverType>(
      m, "SolverType", DOC(operations_research, KnapsackSolver, SolverType))
      .value("KNAPSACK_MULTIDIMENSION_BRANCH_AND_BOUND_SOLVER",
             KnapsackSolver::SolverType::
                 KNAPSACK_MULTIDIMENSION_BRANCH_AND_BOUND_SOLVER,
             DOC(operations_research, KnapsackSolver, SolverType,
                 KNAPSACK_MULTIDIMENSION_BRANCH_AND_BOUND_SOLVER))
      .value("KNAPSACK_BRUTE_FORCE_SOLVER",
             KnapsackSolver::SolverType::KNAPSACK_BRUTE_FORCE_SOLVER,
             DOC(operations_research, KnapsackSolver, SolverType,
                 KNAPSACK_BRUTE_FORCE_SOLVER))
      .value("KNAPSACK_64ITEMS_SOLVER",
             KnapsackSolver::SolverType::KNAPSACK_64ITEMS_SOLVER,
             DOC(operations_research, KnapsackSolver, SolverType,
                 KNAPSACK_MULTIDIMENSION_BRANCH_AND_BOUND_SOLVER))
      .value("KNAPSACK_DYNAMIC_PROGRAMMING_SOLVER",
             KnapsackSolver::SolverType::KNAPSACK_DYNAMIC_PROGRAMMING_SOLVER,
             DOC(operations_research, KnapsackSolver, SolverType,
                 KNAPSACK_DYNAMIC_PROGRAMMING_SOLVER))
      .value("KNAPSACK_MULTIDIMENSION_CBC_MIP_SOLVER",
             KnapsackSolver::SolverType::KNAPSACK_MULTIDIMENSION_CBC_MIP_SOLVER,
             DOC(operations_research, KnapsackSolver, SolverType,
                 KNAPSACK_MULTIDIMENSION_CBC_MIP_SOLVER))
      .value(
          "KNAPSACK_MULTIDIMENSION_SCIP_MIP_SOLVER",
          KnapsackSolver::SolverType::KNAPSACK_MULTIDIMENSION_SCIP_MIP_SOLVER,
          DOC(operations_research, KnapsackSolver, SolverType,
              KNAPSACK_MULTIDIMENSION_SCIP_MIP_SOLVER))
      .value("KNAPSACK_DIVIDE_AND_CONQUER_SOLVER",
             KnapsackSolver::SolverType::KNAPSACK_DIVIDE_AND_CONQUER_SOLVER,
             DOC(operations_research, KnapsackSolver, SolverType,
                 KNAPSACK_DIVIDE_AND_CONQUER_SOLVER))
      .value("KNAPSACK_MULTIDIMENSION_CP_SAT_SOLVER",
             KnapsackSolver::SolverType::KNAPSACK_MULTIDIMENSION_CP_SAT_SOLVER,
             DOC(operations_research, KnapsackSolver, SolverType,
                 KNAPSACK_MULTIDIMENSION_CP_SAT_SOLVER))
      .export_values();
}
