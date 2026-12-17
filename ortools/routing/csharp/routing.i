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

// TODO(user): Refactor this file to adhere to the SWIG style guide.

%typemap(csimports) SWIGTYPE %{
using System;
using System.Runtime.InteropServices;
using System.Collections;
using System.Collections.Generic;
%}

%include "ortools/base/base.i"
%template(IntBoolPair) std::pair<int, bool>;
%include "enumsimple.swg"
%import "ortools/util/csharp/absl_string_view.i"
%import "ortools/util/csharp/optional.i"
%import "ortools/util/csharp/vector.i"

%{
#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "absl/time/time.h"

namespace {

class RoutingArgumentNullError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

class RoutingInvalidOperationError : public std::logic_error {
 public:
  using std::logic_error::logic_error;
};

}  // namespace
%}

STL_OPTIONAL(std::int64_t);
%template(IntVector) std::vector<int>;
%template(IntVectorVector) std::vector<std::vector<int> >;
VECTOR_AS_CSHARP_ARRAY(int, int, int, IntVector);
JAGGED_MATRIX_AS_CSHARP_ARRAY(int, int, int, IntVectorVector);

%template(Int64Vector) std::vector<int64_t>;
%template(Int64VectorVector) std::vector<std::vector<int64_t> >;
VECTOR_AS_CSHARP_ARRAY(int64_t, int64_t, long, Int64Vector);
JAGGED_MATRIX_AS_CSHARP_ARRAY(int64_t, int64_t, long, Int64VectorVector);
%typemap(csdirectorin) const std::vector<int64_t>& "new Int64Vector($iminput, false).ToArray()"

// Return std::vector<std::string> as string[].
%template(StringVector) std::vector<std::string>;
%typemap(cstype) std::vector<std::string> "string[]"
%typemap(imtype, out="global::System.IntPtr") std::vector<std::string> "global::System.IntPtr"
%typemap(ctype, out="void*") std::vector<std::string> "void*"
%typemap(out) std::vector<std::string> %{
  $result = new std::vector<std::string>($1);
%}
%typemap(csout, excode=SWIGEXCODE) std::vector<std::string> {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr != global::System.IntPtr.Zero) {
    using (StringVector tmpVector = new StringVector(cPtr, true)) {
      string[] outArray = new string[tmpVector.Count];
      tmpVector.CopyTo(outArray);
      return outArray;
    }
  }
  return null;
}

// Output typemaps for std::vector<std::vector<TYPE>> as CSHARPTYPE[][].
%define JAGGED_MATRIX_OUT_AS_CSHARP_ARRAY(TYPE, CSHARPTYPE, ARRAYTYPE)
%typemap(out) std::vector<std::vector<TYPE> > %{
  $result = new std::vector<std::vector<TYPE> >($1);
%}
%typemap(csout, excode=SWIGEXCODE) std::vector<std::vector<TYPE> > {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr != global::System.IntPtr.Zero) {
    using (ARRAYTYPE tmpMatrix = new ARRAYTYPE(cPtr, true)) {
      CSHARPTYPE[][] outArray = new CSHARPTYPE[tmpMatrix.Count][];
      for (int i = 0; i < tmpMatrix.Count; ++i) {
        var row = tmpMatrix[i];
        outArray[i] = new CSHARPTYPE[row.Count];
        row.CopyTo(outArray[i]);
      }
      return outArray;
    }
  }
  return null;
}
%enddef  // JAGGED_MATRIX_OUT_AS_CSHARP_ARRAY

JAGGED_MATRIX_OUT_AS_CSHARP_ARRAY(int, int, IntVectorVector);
JAGGED_MATRIX_OUT_AS_CSHARP_ARRAY(int64_t, long, Int64VectorVector);

// Output typemaps for vectors of non-owned object pointers as CSHARPTYPE[].
%define VECTOR_POINTER_OUT(CTYPE, CSHARPTYPE)
%typemap(cstype) const std::vector<CTYPE*>& "CSHARPTYPE[]"
%typemap(imtype, out="global::System.IntPtr") const std::vector<CTYPE*>& "global::System.IntPtr"
%typemap(ctype, out="void*") const std::vector<CTYPE*>& "void*"
%typemap(out) const std::vector<CTYPE*>& %{
  if ($1 == nullptr) {
    $result = nullptr;
  } else {
    auto* ptrs = new std::vector<int64_t>();
    ptrs->reserve($1->size());
    for (const auto* elem : *$1) {
      ptrs->push_back(static_cast<int64_t>(reinterpret_cast<intptr_t>(elem)));
    }
    $result = ptrs;
  }
%}
%typemap(csout, excode=SWIGEXCODE) const std::vector<CTYPE*>& {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr != global::System.IntPtr.Zero) {
    using (Int64Vector tmpVector = new Int64Vector(cPtr, true)) {
      CSHARPTYPE[] outArray = new CSHARPTYPE[tmpVector.Count];
      for (int i = 0; i < tmpVector.Count; ++i) {
        global::System.IntPtr elemPtr = new global::System.IntPtr(tmpVector[i]);
        outArray[i] = (elemPtr == global::System.IntPtr.Zero)
            ? null : new CSHARPTYPE(elemPtr, false);
      }
      return outArray;
    }
  }
  return null;
}

%typemap(cstype) std::vector<CTYPE*> "CSHARPTYPE[]"
%typemap(imtype, out="global::System.IntPtr") std::vector<CTYPE*> "global::System.IntPtr"
%typemap(ctype, out="void*") std::vector<CTYPE*> "void*"
%typemap(out) std::vector<CTYPE*> %{
  const std::vector<CTYPE*>& vec = $1;
  auto* ptrs = new std::vector<int64_t>();
  ptrs->reserve(vec.size());
  for (const auto* elem : vec) {
    ptrs->push_back(static_cast<int64_t>(reinterpret_cast<intptr_t>(elem)));
  }
  $result = ptrs;
%}
%typemap(csout, excode=SWIGEXCODE) std::vector<CTYPE*> {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr != global::System.IntPtr.Zero) {
    using (Int64Vector tmpVector = new Int64Vector(cPtr, true)) {
      CSHARPTYPE[] outArray = new CSHARPTYPE[tmpVector.Count];
      for (int i = 0; i < tmpVector.Count; ++i) {
        global::System.IntPtr elemPtr = new global::System.IntPtr(tmpVector[i]);
        outArray[i] = (elemPtr == global::System.IntPtr.Zero)
            ? null : new CSHARPTYPE(elemPtr, false);
      }
      return outArray;
    }
  }
  return null;
}
%enddef  // VECTOR_POINTER_OUT

%define VECTOR_CONST_POINTER_OUT(CTYPE, CSHARPTYPE)
%typemap(cstype) std::vector<const CTYPE*> "CSHARPTYPE[]"
%typemap(imtype, out="global::System.IntPtr") std::vector<const CTYPE*> "global::System.IntPtr"
%typemap(ctype, out="void*") std::vector<const CTYPE*> "void*"
%typemap(out) std::vector<const CTYPE*> %{
  const std::vector<const CTYPE*>& vec = $1;
  auto* ptrs = new std::vector<int64_t>();
  ptrs->reserve(vec.size());
  for (const auto* elem : vec) {
    ptrs->push_back(static_cast<int64_t>(reinterpret_cast<intptr_t>(elem)));
  }
  $result = ptrs;
%}
%typemap(csout, excode=SWIGEXCODE) std::vector<const CTYPE*> {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr != global::System.IntPtr.Zero) {
    using (Int64Vector tmpVector = new Int64Vector(cPtr, true)) {
      CSHARPTYPE[] outArray = new CSHARPTYPE[tmpVector.Count];
      for (int i = 0; i < tmpVector.Count; ++i) {
        global::System.IntPtr elemPtr = new global::System.IntPtr(tmpVector[i]);
        outArray[i] = (elemPtr == global::System.IntPtr.Zero)
            ? null : new CSHARPTYPE(elemPtr, false);
      }
      return outArray;
    }
  }
  return null;
}
%enddef  // VECTOR_CONST_POINTER_OUT

VECTOR_POINTER_OUT(operations_research::routing::Dimension, Dimension);
VECTOR_CONST_POINTER_OUT(operations_research::routing::Dimension, Dimension);
VECTOR_POINTER_OUT(operations_research::routing::Model::ResourceGroup, Model.ResourceGroup);

// Input typemap for const std::vector<const operations_research::Assignment*>& as Assignment[].
%typemap(cstype) const std::vector<const operations_research::Assignment*>& "Assignment[]"
%typemap(imtype) const std::vector<const operations_research::Assignment*>& "int length$argnum, global::System.IntPtr[]"
%typemap(ctype) const std::vector<const operations_research::Assignment*>& "int length$argnum, void**"
%typemap(csin,
         pre="    if ($csinput == null) throw new global::System.ArgumentNullException(\"$csinput\");\n    global::System.IntPtr[] temp$csinput = new global::System.IntPtr[$csinput.Length];\n    for (int i_$csinput = 0; i_$csinput < $csinput.Length; ++i_$csinput) {\n      temp$csinput[i_$csinput] = Assignment.getCPtr($csinput[i_$csinput]).Handle;\n    }",
         post="    global::System.GC.KeepAlive($csinput);")
  const std::vector<const operations_research::Assignment*>& "$csinput.Length, temp$csinput"
%typemap(in) const std::vector<const operations_research::Assignment*>& (
    std::vector<const operations_research::Assignment*> result) %{
  result.reserve(length$argnum);
  for (int i = 0; i < length$argnum; ++i) {
    result.push_back(
        static_cast<const operations_research::Assignment*>($input[i]));
  }
  $1 = &result;
%}

// Map absl::Duration <-> System.TimeSpan (100-nanosecond ticks).
%typemap(cstype) absl::Duration "global::System.TimeSpan"
%typemap(imtype) absl::Duration "long"
%typemap(ctype) absl::Duration "int64_t"
%typemap(csin) absl::Duration "$csinput.Ticks"
%typemap(csout, excode=SWIGEXCODE) absl::Duration {
  long ticks = $imcall;$excode
  return global::System.TimeSpan.FromTicks(ticks);
}
%typemap(in) absl::Duration %{
  if ($input == std::numeric_limits<int64_t>::max()) {
    $1 = absl::InfiniteDuration();
  } else if ($input == std::numeric_limits<int64_t>::min()) {
    $1 = -absl::InfiniteDuration();
  } else {
    // 1 .NET TimeSpan tick = 100 nanoseconds.
    constexpr int64_t kTicksPerSecond = 10000000LL;
    const int64_t seconds = $input / kTicksPerSecond;
    const int64_t rem_ticks = $input % kTicksPerSecond;
    $1 = absl::Seconds(seconds) + absl::Nanoseconds(rem_ticks * 100LL);
  }
%}
%typemap(out) absl::Duration %{
  constexpr int64_t kTicksPerSecond = 10000000LL;
  constexpr int64_t kMaxTicks = std::numeric_limits<int64_t>::max();
  constexpr int64_t kMinTicks = std::numeric_limits<int64_t>::min();
  const absl::Duration $result_dur = $1;
  if ($result_dur >=
      absl::Seconds(kMaxTicks / kTicksPerSecond) +
          absl::Nanoseconds((kMaxTicks % kTicksPerSecond) * 100LL)) {
    $result = kMaxTicks;
  } else if ($result_dur <=
             absl::Seconds(kMinTicks / kTicksPerSecond) +
                 absl::Nanoseconds((kMinTicks % kTicksPerSecond) * 100LL)) {
    $result = kMinTicks;
  } else {
    absl::Duration $result_rem;
    const int64_t seconds =
        absl::IDivDuration($result_dur, absl::Seconds(1), &$result_rem);
    const int64_t rem_ticks = absl::ToInt64Nanoseconds($result_rem) / 100LL;
    $result = seconds * kTicksPerSecond + rem_ticks;
  }
%}

%feature("director") operations_research::routing::RouteConstraintCallback;

%inline %{
namespace operations_research::routing {
/**
 * Result returned by RouteConstraintCallback::Evaluate().
 *
 * Set is_satisfied to false when the route violates the constraint.
 * In that case the solver should filter out the solution and cost is ignored.
 * Set is_satisfied to true and populate cost with the route penalty or cost
 * to apply.
 *
 * Example:
 * \code
 * var result = new RouteConstraintResult {
 *   is_satisfied = true,
 *   cost = 42,
 * };
 * \endcode
 */
struct RouteConstraintResult {
  bool is_satisfied = false;
  int64_t cost = 0;
};

/**
 * Implement this class in C# to inspect a route and return an optional cost.
 *
 * Override Evaluate(long[] route) and return a RouteConstraintResult.
 * Return is_satisfied = false when the route violates the constraint, in
 * which case the solver will filter out the solution. Return
 * is_satisfied = true and set cost to the penalty to apply.
 * The callback runs after the route is built, so it can use the full sequence
 * of visited nodes to compute a penalty.
 *
 * Example:
 * \code
 * private sealed class PenalizeLongRoutes : RouteConstraintCallback {
 *   public override RouteConstraintResult Evaluate(long[] route) {
 *     return new RouteConstraintResult {
 *       is_satisfied = route.Length > 10,
 *       cost = route.Length > 10 ? 100 : 0,
 *     };
 *   }
 * }
 *
 * model.AddRouteConstraint(new PenalizeLongRoutes());
 * \endcode
 */
class RouteConstraintCallback {
 public:
  RouteConstraintCallback() = default;
  virtual ~RouteConstraintCallback() = default;
  /**
   * Evaluates a complete route and returns an optional penalty.
   */
  virtual RouteConstraintResult Evaluate(
      const std::vector<int64_t>& route) const {
    return RouteConstraintResult();
  }
};
}  // namespace operations_research::routing
%}

%import "ortools/constraint_solver/csharp/constraint_solver.i"
%import "ortools/util/csharp/sorted_interval_list.i"  // Domain

%exception {
  try {
    $action
  } catch (const RoutingArgumentNullError& e) {
    SWIG_CSharpSetPendingExceptionArgument(
        SWIG_CSharpArgumentNullException, e.what(), "");
    $cleanup
    return $null;
  } catch (const RoutingInvalidOperationError& e) {
    SWIG_CSharpSetPendingException(
        SWIG_CSharpInvalidOperationException, e.what());
    $cleanup
    return $null;
  } catch (const std::out_of_range& e) {
    SWIG_CSharpSetPendingExceptionArgument(
        SWIG_CSharpArgumentOutOfRangeException, e.what(), "");
    $cleanup
    return $null;
  } catch (const std::invalid_argument& e) {
    SWIG_CSharpSetPendingExceptionArgument(
        SWIG_CSharpArgumentException, e.what(), "");
    $cleanup
    return $null;
  } catch (const std::exception& e) {
    SWIG_CSharpSetPendingException(
        SWIG_CSharpApplicationException, e.what());
    $cleanup
    return $null;
  }
}

%include "ortools/routing/csharp/index_manager.i"

// We need to forward-declare the proto here, so that PROTO_INPUT involving it
// works correctly. The order matters very much: this declaration needs to be
// before the %{ #include ".../routing.h" %}.
namespace operations_research {
class SubSolverStatistics;
}  // namespace operations_research
namespace operations_research::routing {
// enum.proto
struct FirstSolutionStrategy;
struct LocalSearchMetaheuristic;
struct RoutingSearchStatus;
// ils.proto
class IteratedLocalSearchParameters;
// parameters.proto
class RoutingModelParameters;
class RoutingSearchParameters;
}  // namespace operations_research::routing

%module(directors="1") RoutingGlobals;

// Include the files we want to wrap a first time.
%{
#include "ortools/constraint_solver/interval.h"
#include "ortools/constraint_solver/search_stats.pb.h"
#include "ortools/routing/enums.pb.h"
#include "ortools/routing/ils.pb.h"
#include "ortools/routing/types.h"
#include "ortools/routing/index_manager.h"
#include "ortools/routing/parameters.pb.h"
#include "ortools/routing/parameters.h"
#include "ortools/routing/routing.h"
#include "ortools/util/optional_boolean.pb.h"

namespace {

void CheckModelClosed(const operations_research::routing::Model& model,
                      const char* method_name) {
  if (model.CostVar() == nullptr) {
    throw RoutingInvalidOperationError(
        std::string("model must be closed before calling ") + method_name);
  }
}

void CheckModelNotClosed(const operations_research::routing::Model& model,
                         const char* method_name) {
  if (model.CostVar() != nullptr) {
    throw RoutingInvalidOperationError(
        std::string("model must not be closed before calling ") + method_name);
  }
}

void CheckVehicleIndex(const operations_research::routing::Model& model,
                       int64_t vehicle) {
  if (vehicle < 0 || vehicle >= model.vehicles()) {
    throw std::out_of_range("vehicle index out of range");
  }
}

void CheckNodeIndex(const operations_research::routing::Model& model,
                    int64_t index, const char* name = "index") {
  if (index < 0 || index >= model.Size() + model.vehicles()) {
    throw std::out_of_range(std::string(name) + " out of range");
  }
}

void CheckDisjunctionIndex(
    const operations_research::routing::Model& model,
    operations_research::routing::DisjunctionIndex index) {
  if (index.value() < 0 || index.value() >= model.GetNumberOfDisjunctions()) {
    throw std::out_of_range("disjunction index out of range");
  }
}

void CheckDimensionCumulIndex(
    const operations_research::routing::Dimension& dimension, int64_t index) {
  if (index < 0 || index >= static_cast<int64_t>(dimension.cumuls().size())) {
    throw std::out_of_range("index out of range");
  }
}

void CheckVisitType(const operations_research::routing::Model& model,
                    int type) {
  if (type < 0 || type >= model.GetNumberOfVisitTypes()) {
    throw std::out_of_range("visit type out of range");
  }
}

void CheckModelIntVar(const operations_research::routing::Model& model,
                      const operations_research::IntVar* var) {
  if (var == nullptr) {
    throw RoutingArgumentNullError("var must not be null");
  }
  if (var->solver() != model.solver()) {
    throw std::invalid_argument("var does not belong to this model's solver");
  }
}

void CheckAssignmentForCompaction(
    const operations_research::routing::Model& model,
    const operations_research::Assignment& assignment) {
  if (assignment.solver() != model.solver()) {
    throw std::invalid_argument(
        "assignment does not belong to this model's solver");
  }
  const int num_vehicles = model.vehicles();
  const int model_size = model.Size();
  const int num_indices = model_size + num_vehicles;
  for (int vehicle = 0; vehicle < num_vehicles; ++vehicle) {
    int64_t index = model.Start(vehicle);
    int num_visited_indices = 0;
    while (!model.IsEnd(index)) {
      if (index < 0 || index >= model_size) {
        throw std::invalid_argument(
            "assignment contains out-of-range node index");
      }
      if (num_visited_indices > 0) {
        if (model.IsStart(index)) {
          throw std::invalid_argument(
              "assignment route visits a vehicle start node");
        }
        if (!assignment.Contains(model.VehicleVar(index))) {
          throw std::invalid_argument(
              "assignment does not contain all route vehicle variables");
        }
      }
      const operations_research::IntVar* const next_var = model.NextVar(index);
      if (!assignment.Contains(next_var) || !assignment.Bound(next_var)) {
        throw std::invalid_argument(
            "assignment does not bind all route next variables");
      }
      index = assignment.Value(next_var);
      if (index < 0 || index >= num_indices) {
        throw std::invalid_argument(
            "assignment contains out-of-range next node index");
      }
      if (++num_visited_indices > model_size) {
        throw std::invalid_argument("assignment contains a cycle");
      }
    }
  }
  for (const operations_research::routing::Dimension* const dimension :
       model.GetDimensions()) {
    for (int vehicle = 0; vehicle < num_vehicles; ++vehicle) {
      const operations_research::IntVar* const end_cumul_var =
          dimension->CumulVar(model.End(vehicle));
      if (!assignment.Contains(end_cumul_var) ||
          !assignment.Bound(end_cumul_var)) {
        throw std::invalid_argument(
            "assignment does not bind all dimension end cumul variables");
      }
      const operations_research::IntVar* const start_transit_var =
          dimension->TransitVar(model.Start(vehicle));
      if (assignment.Contains(start_transit_var) &&
          !assignment.Bound(start_transit_var)) {
        throw std::invalid_argument(
            "assignment contains an unbound dimension start transit variable");
      }
    }
  }
}

void CheckAssignmentRoutesBound(
    const operations_research::routing::Model& model,
    const operations_research::Assignment& assignment) {
  if (assignment.solver() != model.solver()) {
    throw std::invalid_argument(
        "assignment does not belong to this model's solver");
  }
  const int num_vehicles = model.vehicles();
  const int model_size = model.Size();
  const int num_indices = model_size + num_vehicles;
  for (int vehicle = 0; vehicle < num_vehicles; ++vehicle) {
    int64_t index = model.Start(vehicle);
    int num_visited_indices = 0;
    while (!model.IsEnd(index)) {
      if (index < 0 || index >= model_size) {
        throw std::invalid_argument(
            "assignment contains out-of-range node index");
      }
      const operations_research::IntVar* const next_var = model.NextVar(index);
      if (!assignment.Contains(next_var) || !assignment.Bound(next_var)) {
        throw std::invalid_argument(
            "assignment does not bind all route next variables");
      }
      index = assignment.Value(next_var);
      if (index < 0 || index >= num_indices) {
        throw std::invalid_argument(
            "assignment contains out-of-range next node index");
      }
      if (++num_visited_indices > model_size) {
        throw std::invalid_argument("assignment contains a cycle");
      }
    }
  }
}

}  // namespace
%}

// Add needed import to RoutingGlobalsPINVOKE.cs
%pragma(csharp) imclassimports=%{
// Types from ConstraintSolver
using Google.OrTools.ConstraintSolver;
%}

// Protobuf support
PROTO_INPUT(operations_research::routing::IteratedLocalSearchParameters,
            Google.OrTools.Routing.IteratedLocalSearchParameters,
            ils)
PROTO_INPUT(operations_research::routing::RoutingModelParameters,
            Google.OrTools.Routing.RoutingModelParameters,
            parameters)
PROTO_INPUT(operations_research::routing::RoutingSearchParameters,
            Google.OrTools.Routing.RoutingSearchParameters,
            search_parameters)
PROTO_INPUT(operations_research::routing::RoutingSearchParameters,
            Google.OrTools.Routing.RoutingSearchParameters,
            parameters)
PROTO2_RETURN(operations_research::routing::IteratedLocalSearchParameters,
              Google.OrTools.Routing.IteratedLocalSearchParameters)
PROTO2_RETURN(operations_research::routing::RoutingModelParameters,
              Google.OrTools.Routing.RoutingModelParameters)
PROTO2_RETURN(operations_research::routing::RoutingSearchParameters,
              Google.OrTools.Routing.RoutingSearchParameters)
PROTO2_RETURN(operations_research::SubSolverStatistics,
              Google.OrTools.ConstraintSolver.SubSolverStatistics)
PROTO_ENUM_RETURN(operations_research::routing::FirstSolutionStrategy::Value,
                  Google.OrTools.Routing.FirstSolutionStrategy.Types.Value)
PROTO_ENUM_RETURN(operations_research::routing::RoutingSearchStatus::Value,
                  Google.OrTools.Routing.RoutingSearchStatus.Types.Value)

// Add needed import to RoutingGlobals.cs
%pragma(csharp) moduleimports=%{
// Types from ConstraintSolver
using Google.OrTools.ConstraintSolver;
%}

// Wrap parameters.h according to the SWIG style guide.
%ignoreall
%unignore operations_research::routing;
namespace operations_research::routing {
// parameters.h
// IMPORTANT: These functions are global, so in .Net, they are in the
// RoutingGlobals.cs file.
%unignore DefaultRoutingSearchParameters;
%unignore DefaultRoutingModelParameters;
%unignore DefaultSecondaryRoutingSearchParameters;
%unignore RecommendedIteratedLocalSearchParameters;
%unignore FindErrorInRoutingSearchParameters;
%unignore FindErrorsInRoutingSearchParameters;
%unignore FindErrorsInIteratedLocalSearchParameters;
}  // namespace operations_research::routing

%include "ortools/routing/parameters.h"
%unignoreall

// Routing
// Wrap routing.h according to the SWIG style guide.
%typemap(check) const operations_research::routing::Model* routing_model {
  if ($1 == nullptr) {
    SWIG_CSharpSetPendingExceptionArgument(
        SWIG_CSharpArgumentNullException, "routing_model must not be null",
        "routing_model");
    return $null;
  }
}
%typemap(check) int num_bounds {
  if ($1 < 0) {
    SWIG_CSharpSetPendingExceptionArgument(
        SWIG_CSharpArgumentException, "num_bounds must be non-negative",
        "num_bounds");
    return $null;
  }
}

%ignoreall
%unignore operations_research::routing;
namespace operations_research::routing {

// PathsMetadata
%unignore PathsMetadata;
%unignore PathsMetadata::PathsMetadata;
%unignore PathsMetadata::NumPaths;
%unignore PathsMetadata::Paths;
%unignore PathsMetadata::Starts;
%unignore PathsMetadata::Ends;

// SearchStats
%unignore SearchStats;
%unignore SearchStats::SearchStats;
%rename (NumCpSatCallsInLpScheduling) SearchStats::num_cp_sat_calls_in_lp_scheduling;
%rename (NumCpSatCacheHitsInLpScheduling) SearchStats::num_cp_sat_cache_hits_in_lp_scheduling;
%rename (NumGlopCallsInLpScheduling) SearchStats::num_glop_calls_in_lp_scheduling;
%rename (NumMinCostFlowCalls) SearchStats::num_min_cost_flow_calls;
%rename (NumCpSatCallsInRouting) SearchStats::num_cp_sat_calls_in_routing;
%rename (NumGeneralizedCpSatCallsInRouting) SearchStats::num_generalized_cp_sat_calls_in_routing;

// GlobalVehicleBreaksConstraint
%unignore GlobalVehicleBreaksConstraint;
%typemap(csimports) GlobalVehicleBreaksConstraint %{
using Google.OrTools.ConstraintSolver;
%}

// Nested classes of Model
%unignore Model::VehicleTypeContainer;
%unignore Model::VehicleTypeContainer::NumTypes;

%unignore Model::ResourceGroup;
%unignore Model::ResourceGroup::GetVehiclesRequiringAResource;
%unignore Model::ResourceGroup::Size;
%unignore Model::ResourceGroup::Index;
%typemap(csout, excode=SWIGEXCODE) operations_research::routing::Model::ResourceGroup* {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr == global::System.IntPtr.Zero) return null;
  Model.ResourceGroup ret = new Model.ResourceGroup(cPtr, false);
  ret.InitModel(this);
  return ret;
}
%typemap(csout, excode=SWIGEXCODE) std::vector<operations_research::routing::Model::ResourceGroup*> {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr != global::System.IntPtr.Zero) {
    using (Int64Vector tmpVector = new Int64Vector(cPtr, true)) {
      Model.ResourceGroup[] outArray = new Model.ResourceGroup[tmpVector.Count];
      for (int i = 0; i < tmpVector.Count; ++i) {
        global::System.IntPtr elemPtr = new global::System.IntPtr(tmpVector[i]);
        if (elemPtr != global::System.IntPtr.Zero) {
          Model.ResourceGroup rg = new Model.ResourceGroup(elemPtr, false);
          rg.InitModel(this);
          outArray[i] = rg;
        }
      }
      return outArray;
    }
  }
  return null;
}
%typemap(cscode) operations_research::routing::Model::ResourceGroup %{
  private Model routingModelRef;

  internal void InitModel(Model model) {
    this.routingModelRef = model;
  }

  public int AddResource(Model.ResourceGroup.Attributes attributes, Dimension dimension) {
    if (attributes == null) {
      throw new global::System.ArgumentNullException(nameof(attributes));
    }
    if (dimension == null) {
      throw new global::System.ArgumentNullException(nameof(dimension));
    }
    return AddResourceNative(routingModelRef, attributes, dimension);
  }

  public void NotifyVehicleRequiresAResource(int vehicle) {
    NotifyVehicleRequiresAResourceNative(routingModelRef, vehicle);
  }

  public bool VehicleRequiresAResource(int vehicle) {
    return VehicleRequiresAResourceNative(routingModelRef, vehicle);
  }

  public void SetAllowedResourcesForVehicle(int vehicle, int[] allowed_resource_indices) {
    if (allowed_resource_indices == null) {
      throw new global::System.ArgumentNullException(nameof(allowed_resource_indices));
    }
    SetAllowedResourcesForVehicleNative(routingModelRef, vehicle, allowed_resource_indices);
  }

  public void ClearAllowedResourcesForVehicle(int vehicle) {
    ClearAllowedResourcesForVehicleNative(routingModelRef, vehicle);
  }

  public bool IsResourceAllowedForVehicle(int resource, int vehicle) {
    return IsResourceAllowedForVehicleNative(routingModelRef, resource, vehicle);
  }
%}

%unignore Model::ResourceGroup::Attributes;
%unignore Model::ResourceGroup::Attributes::Attributes;
%rename (StartDomain) Model::ResourceGroup::Attributes::start_domain;
%rename (EndDomain) Model::ResourceGroup::Attributes::end_domain;
%rename (SpanUpperBound) Model::ResourceGroup::Attributes::span_upper_bound;
%rename (FixedCost) Model::ResourceGroup::Attributes::fixed_cost;

%unignore Model::PickupDeliveryPosition;
%rename (PdPairIndex) Model::PickupDeliveryPosition::pd_pair_index;
%rename (AlternativeIndex) Model::PickupDeliveryPosition::alternative_index;

%unignore Model::NodeNeighborsParameters;
%rename (NumNeighbors) Model::NodeNeighborsParameters::num_neighbors;
%rename (AddVehicleStartsToNeighbors) Model::NodeNeighborsParameters::add_vehicle_starts_to_neighbors;
%rename (AddVehicleEndsToNeighbors) Model::NodeNeighborsParameters::add_vehicle_ends_to_neighbors;
%rename (OnlySortNeighborsForPartialNeighborhoods) Model::NodeNeighborsParameters::only_sort_neighbors_for_partial_neighborhoods;

%unignore Model::NodeNeighborsByCostClass;
%unignore Model::NodeNeighborsByCostClass::NodeNeighborsByCostClass;
%typemap(csconstruct, excode=SWIGEXCODE) operations_research::routing::Model::NodeNeighborsByCostClass %{: this($imcall, true) {$excode
    this.routingModelRef = routing_model;
    this.computed = false;
    this.cached = false;
  }
%}
%typemap(csout, excode=SWIGEXCODE) const operations_research::routing::Model::NodeNeighborsByCostClass* {
  global::System.IntPtr cPtr = $imcall;$excode
  if (cPtr == global::System.IntPtr.Zero) return null;
  Model.NodeNeighborsByCostClass ret = new Model.NodeNeighborsByCostClass(cPtr, false);
  ret.InitCached(this);
  return ret;
}
%csmethodmodifiers Model::NodeNeighborsByCostClass::ComputeNeighbors "private";
%csmethodmodifiers Model::NodeNeighborsByCostClass::GetIncomingNeighborsOfNodeForCostClass "private";
%csmethodmodifiers Model::NodeNeighborsByCostClass::GetOutgoingNeighborsOfNodeForCostClass "private";
%csmethodmodifiers Model::NodeNeighborsByCostClass::IsNeighborhoodArcForCostClass "private";
%rename (ComputeNeighborsNative) Model::NodeNeighborsByCostClass::ComputeNeighbors;
%rename (GetIncomingNeighborsOfNodeForCostClassNative) Model::NodeNeighborsByCostClass::GetIncomingNeighborsOfNodeForCostClass;
%rename (GetOutgoingNeighborsOfNodeForCostClassNative) Model::NodeNeighborsByCostClass::GetOutgoingNeighborsOfNodeForCostClass;
%rename (IsNeighborhoodArcForCostClassNative) Model::NodeNeighborsByCostClass::IsNeighborhoodArcForCostClass;
%unignore Model::NodeNeighborsByCostClass::IsFullNeighborhood;
%typemap(cscode) operations_research::routing::Model::NodeNeighborsByCostClass %{
  private Model routingModelRef;
  private bool computed;
  private bool cached;

  internal void InitCached(Model model) {
    this.routingModelRef = model;
    this.computed = true;
    this.cached = true;
  }

  public void ComputeNeighbors(Model.NodeNeighborsParameters parameters) {
    if (cached) {
      throw new global::System.InvalidOperationException(
          "cannot recompute cached node neighbors");
    }
    if (parameters == null) {
      throw new global::System.ArgumentNullException(nameof(parameters));
    }
    if (routingModelRef is null || routingModelRef.CostVar() is null) {
      throw new global::System.InvalidOperationException(
          "model must be closed before calling ComputeNeighbors");
    }
    if (parameters.NumNeighbors < 0) {
      throw new global::System.ArgumentException(
          "num_neighbors must be non-negative", nameof(parameters));
    }
    ComputeNeighborsNative(parameters);
    computed = true;
  }

  public int[] GetIncomingNeighborsOfNodeForCostClass(int cost_class, int node_index) {
    if (!computed) {
      throw new global::System.InvalidOperationException(
          "ComputeNeighbors must be called first");
    }
    if (routingModelRef == null) {
      throw new global::System.InvalidOperationException(
          "node neighbors is not bound to a model");
    }
    if (cost_class < 0 || cost_class >= routingModelRef.GetCostClassesCount()) {
      throw new global::System.ArgumentOutOfRangeException(
          nameof(cost_class), "cost_class index out of range");
    }
    long numIndices = (long)routingModelRef.Size() + routingModelRef.vehicles();
    if (node_index < 0 || node_index >= numIndices) {
      throw new global::System.ArgumentOutOfRangeException(
          nameof(node_index), "node_index out of range");
    }
    return GetIncomingNeighborsOfNodeForCostClassNative(cost_class, node_index);
  }

  public int[] GetOutgoingNeighborsOfNodeForCostClass(int cost_class, int node_index) {
    if (!computed) {
      throw new global::System.InvalidOperationException(
          "ComputeNeighbors must be called first");
    }
    if (routingModelRef == null) {
      throw new global::System.InvalidOperationException(
          "node neighbors is not bound to a model");
    }
    if (cost_class < 0 || cost_class >= routingModelRef.GetCostClassesCount()) {
      throw new global::System.ArgumentOutOfRangeException(
          nameof(cost_class), "cost_class index out of range");
    }
    long numIndices = (long)routingModelRef.Size() + routingModelRef.vehicles();
    if (node_index < 0 || node_index >= numIndices) {
      throw new global::System.ArgumentOutOfRangeException(
          nameof(node_index), "node_index out of range");
    }
    return GetOutgoingNeighborsOfNodeForCostClassNative(cost_class, node_index);
  }

  public bool IsNeighborhoodArcForCostClass(int cost_class, long from, long to) {
    if (!computed) {
      throw new global::System.InvalidOperationException(
          "ComputeNeighbors must be called first");
    }
    if (routingModelRef == null) {
      throw new global::System.InvalidOperationException(
          "node neighbors is not bound to a model");
    }
    if (cost_class < 0 || cost_class >= routingModelRef.GetCostClassesCount()) {
      throw new global::System.ArgumentOutOfRangeException(
          nameof(cost_class), "cost_class index out of range");
    }
    long numIndices = (long)routingModelRef.Size() + routingModelRef.vehicles();
    if (from < 0 || from >= numIndices) {
      throw new global::System.ArgumentOutOfRangeException(
          nameof(from), "from index out of range");
    }
    if (to < 0 || to >= numIndices) {
      throw new global::System.ArgumentOutOfRangeException(
          nameof(to), "to index out of range");
    }
    if (!routingModelRef.HasVehicleWithCostClassIndex(cost_class)) {
      return false;
    }
    return IsNeighborhoodArcForCostClassNative(cost_class, from, to);
  }
%}

// Routing Dimension
%unignore Dimension;
%typemap(csimports) Dimension %{
using System;
using System.Collections.Generic;
using Google.OrTools.ConstraintSolver;
using Domain = Google.OrTools.Util.Domain;
%}
%typemap(cscode) Dimension %{
  // Keep reference to delegate to avoid GC to collect them early.
  private List<IntIntToLong> limitCallbacks;
  private IntIntToLong StoreIntIntToLong(IntIntToLong limit) {
    if (limit == null) throw new global::System.ArgumentNullException(nameof(limit));
    if (limitCallbacks == null)
      limitCallbacks = new List<IntIntToLong>();
    limitCallbacks.Add(limit);
    return limit;
  }

  private List<LongLongToLong> groupDelayCallbacks;
  private LongLongToLong StoreLongLongToLong(LongLongToLong groupDelay) {
    if (groupDelay == null) throw new global::System.ArgumentNullException(nameof(groupDelay));
    if (groupDelayCallbacks == null)
      groupDelayCallbacks = new List<LongLongToLong>();
    groupDelayCallbacks.Add(groupDelay);
    return groupDelay;
  }

  public IntVarVector Cumuls() {
    return cumuls();
  }

  public IntVarVector Slacks() {
    return slacks();
  }

  public IntVarVector Transits() {
    return transits();
  }
%}
%unignore Dimension::Dimension;
%unignore Dimension::~Dimension;
%rename (BaseDimension) Dimension::base_dimension;
%unignore Dimension::CumulVar;
%rename (FixedTransits) Dimension::fixed_transits;
%unignore Dimension::GetBreakIntervalsOrderingOfVehicle;
%unignore Dimension::GetCumulVarMax;
%unignore Dimension::GetCumulVarMin;
%unignore Dimension::GetGlobalOptimizerOffset;
%rename (GetGlobalSpanCostCoefficient) Dimension::global_span_cost_coefficient;
%unignore Dimension::GetQuadraticCostSoftSpanUpperBoundForVehicle;
%unignore Dimension::GetSoftSpanUpperBoundForVehicle;
%unignore Dimension::GetTransitValue;
%unignore Dimension::GetTransitValueFromClass;
%unignore Dimension::HasBreakConstraints;
%unignore Dimension::HasCumulVarSoftLowerBounds;
%unignore Dimension::HasCumulVarSoftUpperBounds;
%unignore Dimension::HasPickupToDeliveryLimits;
%unignore Dimension::HasQuadraticCostSoftSpanUpperBounds;
%unignore Dimension::HasSoftSpanUpperBounds;
%rename (Index) Dimension::index;
%unignore Dimension::InitializeBreaks;
%unignore Dimension::model;
%rename (Name) Dimension::name;
%unignore Dimension::SetBreakIntervalsOfVehicle;
%unignore Dimension::SetBreakIntervalsOrderingOfVehicle;
%unignore Dimension::SetBreakDistanceDurationOfVehicle;
%unignore Dimension::SetCumulVarRange;
%unignore Dimension::SetGlobalSpanCostCoefficient;
%unignore Dimension::SetPickupToDeliveryLimitFunctionForPair;
%unignore Dimension::SetQuadraticCostSoftSpanUpperBoundForVehicle;
%unignore Dimension::SetSlackCostCoefficientForVehicle;
%unignore Dimension::SetSlackCostCoefficientForAllVehicles;
%unignore Dimension::SetSpanCostCoefficientForVehicle;
%unignore Dimension::SetSpanCostCoefficientForAllVehicles;
%unignore Dimension::SetSpanUpperBoundForVehicle;
%unignore Dimension::SetSoftSpanUpperBoundForVehicle;
%csmethodmodifiers Dimension::cumuls "private";
%unignore Dimension::cumuls;
%csmethodmodifiers Dimension::slacks "private";
%unignore Dimension::slacks;
%unignore Dimension::SlackVar;
%csmethodmodifiers Dimension::transits "private";
%unignore Dimension::transits;
%unignore Dimension::TransitVar;
%rename (VariableTransits) Dimension::variable_transits;
// Dimension nested enum
%unignore Dimension::BreakIntervalsOrdering;
%unignore Dimension::kUnordered;
%unignore Dimension::kOrdered;

// Routing Model
%unignore Model;
%typemap(csimports) Model %{
using System;
using System.Collections.Generic;
using Google.OrTools.ConstraintSolver;
using Domain = Google.OrTools.Util.Domain;
%}
%typemap(cscode) Model %{
  // Keep reference to delegate to avoid GC to collect them early.
  private List<LongToLong> unaryTransitCallbacks;
  private LongToLong StoreLongToLong(LongToLong c) {
    if (c == null) throw new global::System.ArgumentNullException(nameof(c));
    if (unaryTransitCallbacks == null)
      unaryTransitCallbacks = new List<LongToLong>();
    unaryTransitCallbacks.Add(c);
    return c;
  }

  private List<LongLongToLong> transitCallbacks;
  private LongLongToLong StoreLongLongToLong(LongLongToLong c) {
    if (c == null) throw new global::System.ArgumentNullException(nameof(c));
    if (transitCallbacks == null)
      transitCallbacks = new List<LongLongToLong>();
    transitCallbacks.Add(c);
    return c;
  }

  private List<VoidToVoid> solutionCallbacks;
  private VoidToVoid StoreVoidToVoid(VoidToVoid c) {
    if (c == null) throw new global::System.ArgumentNullException(nameof(c));
    if (solutionCallbacks == null)
      solutionCallbacks = new List<VoidToVoid>();
    solutionCallbacks.Add(c);
    return c;
  }

  private LongToBoolean lastPickupDeliveryPredicate;
  private LongToBoolean StoreLongToBoolean(LongToBoolean c) {
    if (c == null) throw new global::System.ArgumentNullException(nameof(c));
    lastPickupDeliveryPredicate = c;
    return c;
  }

  private List<RouteConstraintCallback> routeConstraintCallbacks;
  private RouteConstraintCallback StoreRouteConstraintCallback(
      RouteConstraintCallback c) {
    if (c == null) throw new global::System.ArgumentNullException(nameof(c));
    if (routeConstraintCallbacks == null)
      routeConstraintCallbacks = new List<RouteConstraintCallback>();
    routeConstraintCallbacks.Add(c);
    return c;
  }

  private List<LocalSearchFilter> localSearchFilters;
  private LocalSearchFilter StoreLocalSearchFilter(LocalSearchFilter filter) {
    if (filter == null) throw new global::System.ArgumentNullException(nameof(filter));
    if (localSearchFilters == null)
      localSearchFilters = new List<LocalSearchFilter>();
    localSearchFilters.Add(filter);
    return filter;
  }

  private List<LocalSearchOperator> localSearchOperators;
  private LocalSearchOperator StoreLocalSearchOperator(LocalSearchOperator ls_operator) {
    if (ls_operator == null) throw new global::System.ArgumentNullException(nameof(ls_operator));
    if (localSearchOperators == null)
      localSearchOperators = new List<LocalSearchOperator>();
    localSearchOperators.Add(ls_operator);
    return ls_operator;
  }

  private List<SearchMonitor> searchMonitors;
  private SearchMonitor StoreSearchMonitor(SearchMonitor monitor) {
    if (monitor == null) throw new global::System.ArgumentNullException(nameof(monitor));
    if (searchMonitors == null)
      searchMonitors = new List<SearchMonitor>();
    searchMonitors.Add(monitor);
    return monitor;
  }

  private Assignment firstSolutionHint;
  public void SetFirstSolutionHint(Assignment hint) {
    SetFirstSolutionHintNative(hint);
    firstSolutionHint = hint;
  }

  private sealed class RouteConstraintOptionalCostCallback
      : RouteConstraintCallback {
    private readonly Func<long[], long?> routeEvaluator;

    public RouteConstraintOptionalCostCallback(
        Func<long[], long?> routeEvaluator) {
      this.routeEvaluator = routeEvaluator;
    }

    public override RouteConstraintResult Evaluate(long[] route) {
      try {
        long? cost = routeEvaluator(route);
        if (!cost.HasValue) {
          return new RouteConstraintResult {
              is_satisfied = false,
              cost = 0,
          };
        }
        return new RouteConstraintResult {
            is_satisfied = true,
            cost = cost.Value,
        };
      } catch (Exception) {
        return new RouteConstraintResult {
            is_satisfied = false,
            cost = 0,
        };
      }
    }
  }

  // Convenience overload: null means the route violates the constraint.
  public void AddRouteConstraint(
      Func<long[], long?> routeEvaluator,
      bool costs_are_homogeneous_across_vehicles = false) {
    if (routeEvaluator == null) {
      throw new global::System.ArgumentNullException(nameof(routeEvaluator));
    }
    AddRouteConstraint(
        new RouteConstraintOptionalCostCallback(routeEvaluator),
        costs_are_homogeneous_across_vehicles);
  }

  // Convenience overload matching C++/Java out-parameter style.
  public void AssignmentToRoutes(Assignment assignment, out long[][] routes) {
    routes = AssignmentToRoutes(assignment);
  }

  public static int kNoDisjunction {
    get { return GetKNoDisjunctionInternal(); }
  }

  public static int kNoDimension {
    get { return GetKNoDimensionInternal(); }
  }
%}
%typemap(csin) operations_research::routing::RouteConstraintCallback* %{ RouteConstraintCallback.getCPtr(StoreRouteConstraintCallback($csinput)) %}
%typemap(csin) operations_research::LocalSearchFilter* %{ LocalSearchFilter.getCPtr(StoreLocalSearchFilter($csinput)) %}
%typemap(csin) operations_research::LocalSearchOperator* %{ LocalSearchOperator.getCPtr(StoreLocalSearchOperator($csinput)) %}
%typemap(csin) operations_research::SearchMonitor* %{ SearchMonitor.getCPtr(StoreSearchMonitor($csinput)) %}

%feature("director") operations_research::routing::RouteConstraintCallback;
%unignore operations_research::routing::RouteConstraintResult;
%unignore operations_research::routing::RouteConstraintResult::RouteConstraintResult;
%unignore operations_research::routing::RouteConstraintResult::is_satisfied;
%unignore operations_research::routing::RouteConstraintResult::cost;
%unignore operations_research::routing::RouteConstraintCallback;
%unignore operations_research::routing::RouteConstraintCallback::RouteConstraintCallback;
%unignore operations_research::routing::RouteConstraintCallback::~RouteConstraintCallback;
%unignore operations_research::routing::RouteConstraintCallback::Evaluate(const std::vector<int64_t>&);

// Constants on Model.
// kNoDisjunction and kNoDimension are strong-int static constants exposed via
// properties backed by %extend helpers below.
%unignore Model::kNoPenalty;

%unignore Model::Model;
%unignore Model::~Model;
%unignore Model::AddAtSolutionCallback;
%unignore Model::AddConstantDimension;
%unignore Model::AddConstantDimensionWithSlack;
%unignore Model::AddDimension;
%unignore Model::AddDimensionWithCumulDependentVehicleTransitAndCapacity;
%unignore Model::AddDimensionWithVehicleCapacity;
%unignore Model::AddDimensionWithVehicleTransitAndCapacity;
%unignore Model::AddDimensionWithVehicleTransits;
%unignore Model::AddEnterSearchCallback;
%unignore Model::AddMatrixDimension;
%unignore Model::AddPickupAndDelivery;
%unignore Model::AddRestoreDimensionValuesResetCallback;
%unignore Model::AddVectorDimension;
%unignore Model::ApplyLocksToAllVehicles;
%unignore Model::CancelSearch;
%unignore Model::CloseModel;
%unignore Model::CloseModelWithParameters;
%unignore Model::ComputeLowerBound;
%unignore Model::CostVar;
%unignore Model::CostsAreHomogeneousAcrossVehicles;
%unignore Model::DebugOutputAssignment;
%rename (EnableDeepSerialization) Model::enable_deep_serialization;
%unignore Model::End;
%unignore Model::GetAllDimensionNames;
%unignore Model::GetAmortizedLinearCostFactorOfVehicles;
%unignore Model::GetAmortizedQuadraticCostFactorOfVehicles;
%unignore Model::GetArcCostForVehicle;
%unignore Model::GetAutomaticFirstSolutionStrategy;
%unignore Model::GetCostClassesCount;
%unignore Model::GetDepot;
%unignore Model::GetDimensionOrDie;
%unignore Model::GetDimensions;
%unignore Model::GetDimensionsWithSoftOrSpanCosts;
%unignore Model::GetFirstSolutionHint;
%unignore Model::GetFixedCostOfVehicle;
%unignore Model::GetMaximumNumberOfActiveVehicles;
%unignore Model::GetMutableDimension;
%unignore Model::GetNonZeroCostClassesCount;
%unignore Model::GetNumOfSingletonNodes;
%unignore Model::GetNumberOfDecisionsInFirstSolution;
%unignore Model::GetNumberOfDisjunctions;
%unignore Model::GetNumberOfRejectsInFirstSolution;
%unignore Model::GetNumberOfSoftSameVehicleConstraints;
%unignore Model::GetNumberOfVisitTypes;
%unignore Model::GetPathsMetadata;
%unignore Model::GetPrimaryConstrainedDimension;
%unignore Model::GetSubSolverStatistics;
%unignore Model::GetUnaryDimensions;
%unignore Model::GetVehicleClassesCount;
%unignore Model::HasDimension;
%unignore Model::HasHardDisjunctions;
%unignore Model::HasHardTypeIncompatibilities;
%unignore Model::HasSameVehicleTypeRequirements;
%unignore Model::HasTemporalTypeIncompatibilities;
%unignore Model::HasTemporalTypeRequirements;
%unignore Model::HasTypeRegulations;
%unignore Model::IsDelivery;
%unignore Model::IsEnd;
%unignore Model::IsMatchingModel;
%unignore Model::IsPickup;
%unignore Model::IsStart;
%unignore Model::IsVehicleAllowedForIndex;
%unignore Model::IsVehicleUsed;
%unignore Model::MutablePreAssignment;
%unignore Model::Next;
%unignore Model::NextVar;
%unignore Model::Nexts;
%rename (ObjectiveLowerBound) Model::objective_lower_bound;
%unignore Model::PreAssignment;
%unignore Model::ReadAssignment;
%unignore Model::ReadAssignmentFromRoutes;
%unignore Model::RegisterTransitCallback;
%unignore Model::RegisterTransitMatrix;
%unignore Model::RegisterUnaryTransitCallback;
%unignore Model::RegisterUnaryTransitVector;
%unignore Model::RestoreAssignment;
%rename (GetSearchStats) Model::search_stats;
%unignore Model::SetAmortizedCostFactorsOfAllVehicles;
%unignore Model::SetAmortizedCostFactorsOfVehicle;
%unignore Model::SetArcCostEvaluatorOfAllVehicles;
%unignore Model::SetArcCostEvaluatorOfVehicle;
%unignore Model::SetFirstSolutionEvaluator;
%unignore Model::SetFixedCostOfAllVehicles;
%unignore Model::SetFixedCostOfVehicle;
%unignore Model::SetPrimaryConstrainedDimension;
%unignore Model::SetVisitType;
%unignore Model::Size;
%unignore Model::Solve;
%unignore Model::Start;
%unignore Model::TimeBuffer;
%unignore Model::UpdateTimeLimit;
%unignore Model::VehicleIndex;
%unignore Model::VehicleRouteConsideredVar;
%unignore Model::VehicleVar;
%unignore Model::VehicleVars;
%unignore Model::WriteAssignment;
%unignore Model::nodes;
%unignore Model::solver;
%unignore Model::vehicles;
%rename("GetStatus") Model::status;
// Model nested enums
%unignore Model::TransitEvaluatorSign;
%unignore Model::kTransitEvaluatorSignUnknown;
%unignore Model::kTransitEvaluatorSignPositiveOrZero;
%unignore Model::kTransitEvaluatorSignNegativeOrZero;
%unignore Model::PenaltyCostBehavior;
%unignore Model::PENALIZE_ONCE;
%unignore Model::PENALIZE_PER_INACTIVE;
%unignore Model::PickupAndDeliveryPolicy;
%unignore Model::PICKUP_AND_DELIVERY_FIFO;
%unignore Model::PICKUP_AND_DELIVERY_LIFO;
%unignore Model::PICKUP_AND_DELIVERY_NO_ORDER;
%unignore Model::VisitTypePolicy;
%unignore Model::TYPE_ADDED_TO_VEHICLE;
%unignore Model::ADDED_TYPE_REMOVED_FROM_VEHICLE;
%unignore Model::TYPE_ON_VEHICLE_UP_TO_VISIT;
%unignore Model::TYPE_SIMULTANEOUSLY_ADDED_AND_REMOVED;

// ModelVisitor
%unignore ModelVisitor;
%unignore ModelVisitor::kLightElement;
%unignore ModelVisitor::kLightElement2;
%unignore ModelVisitor::kRemoveValues;
%typemap(csimports) ModelVisitor %{
using Google.OrTools.ConstraintSolver;
%}

// BoundCosts
%unignore BoundCost;
%unignore BoundCost::BoundCost;
%unignore BoundCost::bound;
%unignore BoundCost::cost;

%unignore SimpleBoundCosts;
%unignore SimpleBoundCosts::SimpleBoundCosts;
%rename("GetSize") SimpleBoundCosts::Size;

// TypeRegulationsChecker
%unignore TypeRegulationsChecker;
%unignore TypeRegulationsChecker::~TypeRegulationsChecker;
%ignore TypeRegulationsChecker::CheckVehicle;

%unignore TypeIncompatibilityChecker;
%unignore TypeIncompatibilityChecker::TypeIncompatibilityChecker;
%unignore TypeIncompatibilityChecker::~TypeIncompatibilityChecker;

%unignore TypeRequirementChecker;
%unignore TypeRequirementChecker::TypeRequirementChecker;
%unignore TypeRequirementChecker::~TypeRequirementChecker;

// TypeRegulationsConstraint
%unignore TypeRegulationsConstraint;
%unignore TypeRegulationsConstraint::TypeRegulationsConstraint;
%unignore TypeRegulationsConstraint::Post;
%rename (InitialPropagateWrapper) TypeRegulationsConstraint::InitialPropagate;
%typemap(csimports) TypeRegulationsConstraint %{
using Google.OrTools.ConstraintSolver;
%}

}  // namespace operations_research::routing

%include "ortools/routing/routing.h"
%unignoreall

%extend operations_research::routing::PathsMetadata {
  bool IsStart(int64_t node) const {
    if (node < 0 || node >= static_cast<int64_t>($self->Paths().size())) {
      throw std::out_of_range("node index out of range");
    }
    return $self->IsStart(node);
  }
  bool IsEnd(int64_t node) const {
    if (node < 0 || node >= static_cast<int64_t>($self->Paths().size())) {
      throw std::out_of_range("node index out of range");
    }
    return $self->IsEnd(node);
  }
  int GetPath(int64_t start_or_end_node) const {
    if (start_or_end_node < 0 ||
        start_or_end_node >= static_cast<int64_t>($self->Paths().size())) {
      throw std::out_of_range("node index out of range");
    }
    return $self->GetPath(start_or_end_node);
  }
  int64_t Start(int path) const {
    if (path < 0 || path >= $self->NumPaths()) {
      throw std::out_of_range("path index out of range");
    }
    return $self->Start(path);
  }
  int64_t End(int path) const {
    if (path < 0 || path >= $self->NumPaths()) {
      throw std::out_of_range("path index out of range");
    }
    return $self->End(path);
  }
}

%extend operations_research::routing::SimpleBoundCosts {
  operations_research::routing::BoundCost GetBoundCost(int element) {
    if (element < 0 || element >= $self->Size()) {
      throw std::out_of_range("element index out of range");
    }
    return static_cast<const operations_research::routing::SimpleBoundCosts*>(
               $self)
        ->bound_cost(element);
  }
}

%extend operations_research::routing::Model::VehicleTypeContainer {
  int Type(int vehicle) const {
    if (vehicle < 0 ||
        vehicle >= static_cast<int>($self->type_index_of_vehicle.size())) {
      throw std::out_of_range("vehicle index out of range");
    }
    return $self->Type(vehicle);
  }
  const std::vector<int>& GetTypeIndexOfVehicle() const {
    return $self->type_index_of_vehicle;
  }
  std::vector<std::vector<int>> GetVehiclesPerVehicleClass() const {
    std::vector<std::vector<int>> result;
    result.reserve($self->vehicles_per_vehicle_class.size());
    for (const std::deque<int>& vehicles : $self->vehicles_per_vehicle_class) {
      result.emplace_back(vehicles.begin(), vehicles.end());
    }
    return result;
  }
}

%extend operations_research::routing::Model::NodeNeighborsParameters {
  NodeNeighborsParameters() {
    return new operations_research::routing::Model::NodeNeighborsParameters();
  }
  NodeNeighborsParameters(
      int num_neighbors, bool add_vehicle_starts_to_neighbors = true,
      bool add_vehicle_ends_to_neighbors = false,
      bool only_sort_neighbors_for_partial_neighborhoods = true) {
    if (num_neighbors < 0) {
      throw std::invalid_argument("num_neighbors must be non-negative");
    }
    return new operations_research::routing::Model::NodeNeighborsParameters{
        num_neighbors, add_vehicle_starts_to_neighbors,
        add_vehicle_ends_to_neighbors,
        only_sort_neighbors_for_partial_neighborhoods};
  }
}

%csmethodmodifiers operations_research::routing::Model::ResourceGroup::AddResourceNative "private";
%csmethodmodifiers operations_research::routing::Model::ResourceGroup::NotifyVehicleRequiresAResourceNative "private";
%csmethodmodifiers operations_research::routing::Model::ResourceGroup::VehicleRequiresAResourceNative "private";
%csmethodmodifiers operations_research::routing::Model::ResourceGroup::SetAllowedResourcesForVehicleNative "private";
%csmethodmodifiers operations_research::routing::Model::ResourceGroup::ClearAllowedResourcesForVehicleNative "private";
%csmethodmodifiers operations_research::routing::Model::ResourceGroup::IsResourceAllowedForVehicleNative "private";
%extend operations_research::routing::Model::ResourceGroup {
  int AddResourceNative(
      const operations_research::routing::Model* model,
      const operations_research::routing::Model::ResourceGroup::Attributes&
          attributes,
      const operations_research::routing::Dimension* dimension) {
    if (model == nullptr) {
      throw ::RoutingInvalidOperationError(
          "resource group is not bound to a model");
    }
    if (dimension == nullptr) {
      throw ::RoutingArgumentNullError("dimension must not be null");
    }
    ::CheckModelNotClosed(*model, "AddResource");
    if (dimension->model() != model) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    const auto& affected = $self->GetAffectedDimensionIndices();
    if (!affected.empty() && !affected.contains(dimension->index())) {
      throw ::RoutingInvalidOperationError(
          "resource group can only affect a single dimension");
    }
    return $self->AddResource(attributes, dimension);
  }

  void NotifyVehicleRequiresAResourceNative(
      const operations_research::routing::Model* model, int vehicle) {
    if (model == nullptr) {
      throw ::RoutingInvalidOperationError(
          "resource group is not bound to a model");
    }
    ::CheckModelNotClosed(*model, "NotifyVehicleRequiresAResource");
    ::CheckVehicleIndex(*model, vehicle);
    $self->NotifyVehicleRequiresAResource(vehicle);
  }

  bool VehicleRequiresAResourceNative(
      const operations_research::routing::Model* model, int vehicle) const {
    if (model == nullptr) {
      throw ::RoutingInvalidOperationError(
          "resource group is not bound to a model");
    }
    ::CheckVehicleIndex(*model, vehicle);
    return $self->VehicleRequiresAResource(vehicle);
  }

  void SetAllowedResourcesForVehicleNative(
      const operations_research::routing::Model* model, int vehicle,
      const std::vector<int>& allowed_resource_indices) {
    if (model == nullptr) {
      throw ::RoutingInvalidOperationError(
          "resource group is not bound to a model");
    }
    ::CheckModelNotClosed(*model, "SetAllowedResourcesForVehicle");
    ::CheckVehicleIndex(*model, vehicle);
    if (!$self->VehicleRequiresAResource(vehicle)) {
      throw ::RoutingInvalidOperationError(
          "vehicle does not require a resource from this group");
    }
    if (allowed_resource_indices.empty()) {
      throw std::invalid_argument(
          "allowed_resource_indices must not be empty");
    }
    const int size = $self->Size();
    for (const int resource_index : allowed_resource_indices) {
      if (resource_index < 0 || resource_index >= size) {
        throw std::out_of_range("resource index out of range");
      }
    }
    $self->SetAllowedResourcesForVehicle(vehicle, allowed_resource_indices);
  }

  void ClearAllowedResourcesForVehicleNative(
      const operations_research::routing::Model* model, int vehicle) {
    if (model == nullptr) {
      throw ::RoutingInvalidOperationError(
          "resource group is not bound to a model");
    }
    ::CheckModelNotClosed(*model, "ClearAllowedResourcesForVehicle");
    ::CheckVehicleIndex(*model, vehicle);
    $self->ClearAllowedResourcesForVehicle(vehicle);
  }

  bool IsResourceAllowedForVehicleNative(
      const operations_research::routing::Model* model, int resource,
      int vehicle) const {
    if (model == nullptr) {
      throw ::RoutingInvalidOperationError(
          "resource group is not bound to a model");
    }
    ::CheckVehicleIndex(*model, vehicle);
    if (resource < 0 || resource >= $self->Size()) {
      throw std::out_of_range("resource index out of range");
    }
    return $self->IsResourceAllowedForVehicle(resource, vehicle);
  }
}

%extend operations_research::routing::Dimension {
  void AddNodePrecedence(int64_t first_node, int64_t second_node,
                         int64_t offset) {
    ::CheckModelNotClosed(*$self->model(), "AddNodePrecedence");
    const int64_t size = $self->model()->Size();
    if (first_node < 0 || first_node >= size) {
      throw std::out_of_range("first_node out of range");
    }
    if (second_node < 0 || second_node >= size) {
      throw std::out_of_range("second_node out of range");
    }
    $self->AddNodePrecedence(first_node, second_node, offset);
  }
  operations_research::IntVar* FixedTransitVar(int64_t index) const {
    if (index < 0 ||
        index >= static_cast<int64_t>($self->fixed_transits().size())) {
      throw std::out_of_range("index out of range");
    }
    return $self->FixedTransitVar(index);
  }
  operations_research::IntVar* VariableTransitVar(int64_t index) const {
    if ($self->variable_transits().empty()) {
      throw ::RoutingInvalidOperationError(
          "dimension has no variable transits");
    }
    if (index < 0 ||
        index >= static_cast<int64_t>($self->variable_transits().size())) {
      throw std::out_of_range("index out of range");
    }
    return $self->VariableTransitVar(index);
  }
  const std::vector<operations_research::IntervalVar*>&
  GetBreakIntervalsOfVehicle(int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingInvalidOperationError(
          "break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetBreakIntervalsOfVehicle(vehicle);
  }
  std::vector<std::vector<int64_t>> GetBreakDistanceDurationOfVehicle(
      int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingInvalidOperationError(
          "break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    const std::vector<std::pair<int64_t, int64_t>>& pairs =
        $self->GetBreakDistanceDurationOfVehicle(vehicle);
    std::vector<std::vector<int64_t>> result;
    result.reserve(pairs.size());
    for (const auto& p : pairs) {
      result.push_back({p.first, p.second});
    }
    return result;
  }
  int GetPreTravelEvaluatorOfVehicle(int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingInvalidOperationError(
          "break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetPreTravelEvaluatorOfVehicle(vehicle);
  }
  int GetPostTravelEvaluatorOfVehicle(int vehicle) const {
    if (!$self->HasBreakConstraints()) {
      throw ::RoutingInvalidOperationError(
          "break constraints are not initialized");
    }
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetPostTravelEvaluatorOfVehicle(vehicle);
  }
  int64_t GetSpanUpperBoundForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetSpanUpperBoundForVehicle(vehicle);
  }
  int64_t GetSpanCostCoefficientForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetSpanCostCoefficientForVehicle(vehicle);
  }
  int64_t GetSlackCostCoefficientForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetSlackCostCoefficientForVehicle(vehicle);
  }
  int64_t GetLocalOptimizerOffsetForVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self->model(), vehicle);
    return $self->GetLocalOptimizerOffsetForVehicle(vehicle);
  }
  void SetCumulVarDomain(int64_t index,
                         const operations_research::Domain& domain) {
    ::CheckModelNotClosed(*$self->model(), "SetCumulVarDomain");
    ::CheckDimensionCumulIndex(*$self, index);
    $self->SetCumulVarDomain(index, domain);
  }
  void SetCumulVarSoftUpperBound(int64_t index, int64_t upper_bound,
                                 int64_t coefficient) {
    ::CheckDimensionCumulIndex(*$self, index);
    $self->SetCumulVarSoftUpperBound(index, upper_bound, coefficient);
  }
  bool HasCumulVarSoftUpperBound(int64_t index) const {
    ::CheckDimensionCumulIndex(*$self, index);
    return $self->HasCumulVarSoftUpperBound(index);
  }
  int64_t GetCumulVarSoftUpperBound(int64_t index) const {
    ::CheckDimensionCumulIndex(*$self, index);
    return $self->GetCumulVarSoftUpperBound(index);
  }
  int64_t GetCumulVarSoftUpperBoundCoefficient(int64_t index) const {
    ::CheckDimensionCumulIndex(*$self, index);
    return $self->GetCumulVarSoftUpperBoundCoefficient(index);
  }
  void SetCumulVarSoftLowerBound(int64_t index, int64_t lower_bound,
                                 int64_t coefficient) {
    ::CheckDimensionCumulIndex(*$self, index);
    $self->SetCumulVarSoftLowerBound(index, lower_bound, coefficient);
  }
  bool HasCumulVarSoftLowerBound(int64_t index) const {
    ::CheckDimensionCumulIndex(*$self, index);
    return $self->HasCumulVarSoftLowerBound(index);
  }
  int64_t GetCumulVarSoftLowerBound(int64_t index) const {
    ::CheckDimensionCumulIndex(*$self, index);
    return $self->GetCumulVarSoftLowerBound(index);
  }
  int64_t GetCumulVarSoftLowerBoundCoefficient(int64_t index) const {
    ::CheckDimensionCumulIndex(*$self, index);
    return $self->GetCumulVarSoftLowerBoundCoefficient(index);
  }
  int64_t ShortestTransitionSlack(int64_t node) const {
    if ($self->base_dimension() != $self) {
      throw ::RoutingInvalidOperationError("dimension must be self-dependent");
    }
    const operations_research::routing::Model* const model = $self->model();
    ::CheckNodeIndex(*model, node, "node");
    if (model->IsEnd(node) || node >= model->Size()) {
      throw std::invalid_argument("node must not be a vehicle end");
    }
    const operations_research::IntVar* const next_var = model->NextVar(node);
    if (!next_var->Bound()) {
      throw ::RoutingInvalidOperationError("NextVar(node) must be bound");
    }
    const int64_t next = next_var->Value();
    if (next < 0 || next >= model->Size() + model->vehicles()) {
      throw ::RoutingInvalidOperationError("NextVar(node) value out of range");
    }
    if (!model->IsEnd(next)) {
      if (next >= model->Size()) {
        throw ::RoutingInvalidOperationError("next node index out of range");
      }
      const operations_research::IntVar* const next_next_var =
          model->NextVar(next);
      if (!next_next_var->Bound()) {
        throw ::RoutingInvalidOperationError("NextVar(next) must be bound");
      }
      const operations_research::IntVar* const vehicle_var =
          model->VehicleVar(node);
      const operations_research::IntVar* const next_vehicle_var =
          model->VehicleVar(next);
      if (!vehicle_var->Bound() || !next_vehicle_var->Bound()) {
        throw ::RoutingInvalidOperationError("VehicleVar must be bound");
      }
      const int64_t serving_vehicle = vehicle_var->Value();
      if (serving_vehicle < 0 || serving_vehicle >= model->vehicles()) {
        throw ::RoutingInvalidOperationError("serving vehicle out of range");
      }
      if (serving_vehicle != next_vehicle_var->Value()) {
        throw ::RoutingInvalidOperationError(
            "node and next must be served by the same vehicle");
      }
      if (!$self->CumulVar(node)->Bound()) {
        throw ::RoutingInvalidOperationError("CumulVar(node) must be bound");
      }
    }
    return $self->ShortestTransitionSlack(node);
  }
}

%csmethodmodifiers operations_research::routing::Model::GetKNoDisjunctionInternal "private";
%csmethodmodifiers operations_research::routing::Model::GetKNoDimensionInternal "private";
%csmethodmodifiers operations_research::routing::Model::SetFirstSolutionHintNative "private";
%newobject operations_research::routing::Model::GetPickupPosition;
%newobject operations_research::routing::Model::GetDeliveryPosition;
%extend operations_research::routing::Model {
  static int GetKNoDisjunctionInternal() {
    return operations_research::routing::Model::kNoDisjunction.value();
  }

  static int GetKNoDimensionInternal() {
    return operations_research::routing::Model::kNoDimension.value();
  }

  operations_research::IntVar* ActiveVar(int64_t index) const {
    if (index < 0 || index >= $self->Size()) {
      throw std::out_of_range("index out of range");
    }
    return $self->ActiveVar(index);
  }

  operations_research::IntVar* ActiveVehicleVar(int vehicle) const {
    ::CheckVehicleIndex(*$self, vehicle);
    return $self->ActiveVehicleVar(vehicle);
  }

  void AddToAssignment(operations_research::IntVar* var) {
    ::CheckModelIntVar(*$self, var);
    $self->AddToAssignment(var);
  }

  void AddIntervalToAssignment(operations_research::IntervalVar* interval) {
    if (interval == nullptr) {
      throw ::RoutingArgumentNullError("interval must not be null");
    }
    if (interval->solver() != $self->solver()) {
      throw std::invalid_argument(
          "interval does not belong to this model's solver");
    }
    $self->AddIntervalToAssignment(interval);
  }

  void AddVariableMaximizedByFinalizer(operations_research::IntVar* var) {
    ::CheckModelIntVar(*$self, var);
    $self->AddVariableMaximizedByFinalizer(var);
  }

  void AddVariableMinimizedByFinalizer(operations_research::IntVar* var) {
    ::CheckModelIntVar(*$self, var);
    $self->AddVariableMinimizedByFinalizer(var);
  }

  void AddVariableTargetToFinalizer(operations_research::IntVar* var,
                                    int64_t target) {
    ::CheckModelIntVar(*$self, var);
    $self->AddVariableTargetToFinalizer(var, target);
  }

  void AddWeightedVariableMaximizedByFinalizer(operations_research::IntVar* var,
                                               int64_t cost) {
    ::CheckModelIntVar(*$self, var);
    $self->AddWeightedVariableMaximizedByFinalizer(var, cost);
  }

  void AddWeightedVariableMinimizedByFinalizer(operations_research::IntVar* var,
                                               int64_t cost) {
    ::CheckModelIntVar(*$self, var);
    $self->AddWeightedVariableMinimizedByFinalizer(var, cost);
  }

  void AddWeightedVariableTargetToFinalizer(operations_research::IntVar* var,
                                            int64_t target, int64_t cost) {
    ::CheckModelIntVar(*$self, var);
    $self->AddWeightedVariableTargetToFinalizer(var, target, cost);
  }

  void AddSoftSameVehicleConstraint(const std::vector<int64_t>& indices,
                                    int64_t cost) {
    ::CheckModelNotClosed(*$self, "AddSoftSameVehicleConstraint");
    for (const int64_t index : indices) {
      ::CheckNodeIndex(*$self, index);
    }
    $self->AddSoftSameVehicleConstraint(indices, cost);
  }

  bool ArcIsMoreConstrainedThanArc(int64_t from, int64_t to1, int64_t to2) {
    ::CheckModelClosed(*$self, "ArcIsMoreConstrainedThanArc");
    if ($self->vehicles() == 0) {
      throw ::RoutingInvalidOperationError("model has no vehicles");
    }
    ::CheckNodeIndex(*$self, from, "from");
    ::CheckNodeIndex(*$self, to1, "to1");
    ::CheckNodeIndex(*$self, to2, "to2");
    if (!$self->IsEnd(to1) && to1 >= $self->Size()) {
      throw std::out_of_range("to1 out of range");
    }
    if (!$self->IsEnd(to2) && to2 >= $self->Size()) {
      throw std::out_of_range("to2 out of range");
    }
    return $self->ArcIsMoreConstrainedThanArc(from, to1, to2);
  }

  std::vector<const operations_research::routing::Dimension*>
  GetDimensionsWithGlobalCumulOptimizers() const {
    ::CheckModelClosed(*$self, "GetDimensionsWithGlobalCumulOptimizers");
    return $self->GetDimensionsWithGlobalCumulOptimizers();
  }

  std::vector<const operations_research::routing::Dimension*>
  GetDimensionsWithLocalCumulOptimizers() const {
    ::CheckModelClosed(*$self, "GetDimensionsWithLocalCumulOptimizers");
    return $self->GetDimensionsWithLocalCumulOptimizers();
  }

  bool HasGlobalCumulOptimizer(
      const operations_research::routing::Dimension& dimension) const {
    if (dimension.model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    return $self->HasGlobalCumulOptimizer(dimension);
  }

  bool HasLocalCumulOptimizer(
      const operations_research::routing::Dimension& dimension) const {
    if (dimension.model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    return $self->HasLocalCumulOptimizer(dimension);
  }

  void IgnoreDisjunctionsAlreadyForcedToZero() {
    ::CheckModelNotClosed(*$self, "IgnoreDisjunctionsAlreadyForcedToZero");
    $self->IgnoreDisjunctionsAlreadyForcedToZero();
  }

  const operations_research::Assignment* InsertNodesInAssignmentWithParameters(
      const operations_research::Assignment& assignment,
      const operations_research::routing::RoutingSearchParameters& parameters) {
    if (assignment.solver() != $self->solver()) {
      throw std::invalid_argument(
          "assignment does not belong to this model's solver");
    }
    const int num_vehicles = $self->vehicles();
    const int model_size = $self->Size();
    const int num_indices = model_size + num_vehicles;
    std::vector<bool> visited(model_size, false);
    for (int vehicle = 0; vehicle < num_vehicles; ++vehicle) {
      int64_t current = $self->Start(vehicle);
      while (!$self->IsEnd(current)) {
        if (current < 0 || current >= model_size) {
          throw std::invalid_argument(
              "assignment contains out-of-range node index");
        }
        if (visited[current]) {
          throw std::invalid_argument("assignment contains a cycle");
        }
        visited[current] = true;
        const operations_research::IntVar* const next_var =
            $self->NextVar(current);
        if (!assignment.Contains(next_var)) {
          break;
        }
        if (!assignment.Bound(next_var)) {
          throw std::invalid_argument(
              "assignment contains an unbound route next variable");
        }
        current = assignment.Value(next_var);
        if (current < 0 || current >= num_indices) {
          throw std::invalid_argument(
              "assignment contains out-of-range next node index");
        }
      }
    }
    for (int i = 0; i < model_size; ++i) {
      if (visited[i]) continue;
      const operations_research::IntVar* const next_var = $self->NextVar(i);
      if (!assignment.Contains(next_var)) continue;
      if (!assignment.Bound(next_var)) {
        throw std::invalid_argument(
            "assignment contains an unbound next variable");
      }
      const int64_t next = assignment.Value(next_var);
      if (next < 0 || next >= num_indices) {
        throw std::invalid_argument(
            "assignment contains out-of-range next node index");
      }
    }
    return $self->InsertNodesInAssignmentWithParameters(assignment, parameters);
  }

  bool AreRoutesInterdependent(
      const operations_research::routing::RoutingSearchParameters& parameters)
      const {
    ::CheckModelClosed(*$self, "AreRoutesInterdependent");
    return $self->AreRoutesInterdependent(parameters);
  }

  bool CheckIfAssignmentIsFeasible(
      const operations_research::Assignment& assignment,
      bool call_at_solution_monitors) {
    ::CheckModelClosed(*$self, "CheckIfAssignmentIsFeasible");
    if (assignment.solver() != $self->solver()) {
      throw std::invalid_argument(
          "assignment does not belong to this model's solver");
    }
    return $self->CheckIfAssignmentIsFeasible(assignment,
                                              call_at_solution_monitors);
  }

  void SetFirstSolutionHintNative(
      const operations_research::Assignment* hint) {
    if (hint != nullptr && hint->solver() != $self->solver()) {
      throw std::invalid_argument(
          "hint does not belong to this model's solver");
    }
    $self->SetFirstSolutionHint(hint);
  }

  bool CheckLimit(absl::Duration offset = absl::ZeroDuration()) {
    ::CheckModelClosed(*$self, "CheckLimit");
    return $self->CheckLimit(offset);
  }

  absl::Duration RemainingTime() const {
    ::CheckModelClosed(*$self, "RemainingTime");
    return $self->RemainingTime();
  }

  void AddLocalSearchFilter(operations_research::LocalSearchFilter* filter) {
    if (filter == nullptr) {
      throw ::RoutingArgumentNullError("filter must not be null");
    }
    $self->AddLocalSearchFilter(filter);
  }

  void AddLocalSearchOperator(
      operations_research::LocalSearchOperator* ls_operator) {
    if (ls_operator == nullptr) {
      throw ::RoutingArgumentNullError("ls_operator must not be null");
    }
    $self->AddLocalSearchOperator(ls_operator);
  }

  void AddSearchMonitor(operations_research::SearchMonitor* monitor) {
    if (monitor == nullptr) {
      throw ::RoutingArgumentNullError("monitor must not be null");
    }
    $self->AddSearchMonitor(monitor);
  }

  operations_research::routing::DisjunctionIndex AddDisjunction(
      const std::vector<int64_t>& indices,
      int64_t penalty = operations_research::routing::Model::kNoPenalty,
      int64_t max_cardinality = 1,
      operations_research::routing::Model::PenaltyCostBehavior
          penalty_cost_behavior = operations_research::routing::Model::
              PenaltyCostBehavior::PENALIZE_ONCE) {
    ::CheckModelNotClosed(*$self, "AddDisjunction");
    if (max_cardinality < 1) {
      throw std::invalid_argument("max_cardinality must be at least 1");
    }
    if (max_cardinality > static_cast<int64_t>(indices.size())) {
      throw std::invalid_argument(
          "max_cardinality must not exceed indices size");
    }
    const int64_t size = $self->Size();
    for (const int64_t index : indices) {
      if (index < 0 || index >= size) {
        throw std::out_of_range("index out of range");
      }
    }
    return $self->AddDisjunction(absl::Span<const int64_t>(indices), penalty,
                                 max_cardinality, penalty_cost_behavior);
  }

  operations_research::routing::DisjunctionIndex MakeDisjunction(
      const std::vector<int64_t>& indices) {
    ::CheckModelNotClosed(*$self, "MakeDisjunction");
    const int64_t size = $self->Size();
    for (const int64_t index : indices) {
      if (index < 0 || index >= size) {
        throw std::out_of_range("index out of range");
      }
    }
    return $self->MakeDisjunction(absl::Span<const int64_t>(indices));
  }

  void SetDisjunctionHardMaximum(
      operations_research::routing::DisjunctionIndex disj_index,
      int64_t max_cardinality) {
    ::CheckModelNotClosed(*$self, "SetDisjunctionHardMaximum");
    ::CheckDisjunctionIndex(*$self, disj_index);
    const int64_t num_indices =
        static_cast<int64_t>($self->GetDisjunctionNodeIndices(disj_index).size());
    if (max_cardinality < 0 || max_cardinality > num_indices) {
      throw std::out_of_range("max_cardinality out of range");
    }
    $self->SetDisjunctionHardMaximum(disj_index, max_cardinality);
  }

  void SetDisjunctionHardMinimum(
      operations_research::routing::DisjunctionIndex disj_index,
      int64_t min_cardinality) {
    ::CheckModelNotClosed(*$self, "SetDisjunctionHardMinimum");
    ::CheckDisjunctionIndex(*$self, disj_index);
    const int64_t num_indices =
        static_cast<int64_t>($self->GetDisjunctionNodeIndices(disj_index).size());
    if (min_cardinality < 0 || min_cardinality > num_indices) {
      throw std::out_of_range("min_cardinality out of range");
    }
    $self->SetDisjunctionHardMinimum(disj_index, min_cardinality);
  }

  void SetDisjunctionSoftMaximum(
      operations_research::routing::DisjunctionIndex disj_index,
      int64_t soft_max_cardinality, int64_t penalty,
      operations_research::routing::Model::PenaltyCostBehavior
          penalty_cost_behavior) {
    ::CheckModelNotClosed(*$self, "SetDisjunctionSoftMaximum");
    ::CheckDisjunctionIndex(*$self, disj_index);
    if (penalty < 0) {
      throw std::invalid_argument("penalty must be non-negative");
    }
    const int64_t num_indices =
        static_cast<int64_t>($self->GetDisjunctionNodeIndices(disj_index).size());
    if (soft_max_cardinality < 0 || soft_max_cardinality > num_indices) {
      throw std::out_of_range("soft_max_cardinality out of range");
    }
    $self->SetDisjunctionSoftMaximum(disj_index, soft_max_cardinality, penalty,
                                     penalty_cost_behavior);
  }

  void SetDisjunctionSoftMinimum(
      operations_research::routing::DisjunctionIndex disj_index,
      int64_t soft_min_cardinality, int64_t penalty,
      operations_research::routing::Model::PenaltyCostBehavior
          penalty_cost_behavior) {
    ::CheckModelNotClosed(*$self, "SetDisjunctionSoftMinimum");
    ::CheckDisjunctionIndex(*$self, disj_index);
    if (penalty < 0) {
      throw std::invalid_argument("penalty must be non-negative");
    }
    const int64_t num_indices =
        static_cast<int64_t>($self->GetDisjunctionNodeIndices(disj_index).size());
    if (soft_min_cardinality < 0 || soft_min_cardinality > num_indices) {
      throw std::out_of_range("soft_min_cardinality out of range");
    }
    $self->SetDisjunctionSoftMinimum(disj_index, soft_min_cardinality, penalty,
                                     penalty_cost_behavior);
  }

  int64_t GetDisjunctionMaxCardinality(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionMaxCardinality(index);
  }

  int64_t GetDisjunctionMinCardinality(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionMinCardinality(index);
  }

  int64_t GetDisjunctionSoftMaxCardinality(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionSoftMaxCardinality(index);
  }

  int64_t GetDisjunctionSoftMinCardinality(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionSoftMinCardinality(index);
  }

  int64_t GetDisjunctionSoftMaxPenalty(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionSoftMaxPenalty(index);
  }

  int64_t GetDisjunctionSoftMinPenalty(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionSoftMinPenalty(index);
  }

  int64_t GetDisjunctionPenalty(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionPenalty(index);
  }

  operations_research::routing::Model::PenaltyCostBehavior
  GetDisjunctionSoftMinPenaltyCostBehavior(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionSoftMinPenaltyCostBehavior(index);
  }

  operations_research::routing::Model::PenaltyCostBehavior
  GetDisjunctionSoftMaxPenaltyCostBehavior(
      operations_research::routing::DisjunctionIndex index) const {
    ::CheckDisjunctionIndex(*$self, index);
    return $self->GetDisjunctionSoftMaxPenaltyCostBehavior(index);
  }

  void AddPickupAndDeliverySets(
      operations_research::routing::DisjunctionIndex pickup_disjunction,
      operations_research::routing::DisjunctionIndex delivery_disjunction) {
    ::CheckModelNotClosed(*$self, "AddPickupAndDeliverySets");
    ::CheckDisjunctionIndex(*$self, pickup_disjunction);
    ::CheckDisjunctionIndex(*$self, delivery_disjunction);
    const absl::Span<const int64_t> pickups =
        $self->GetDisjunctionNodeIndices(pickup_disjunction);
    const absl::Span<const int64_t> deliveries =
        $self->GetDisjunctionNodeIndices(delivery_disjunction);
    if (!pickups.empty() && !deliveries.empty()) {
      const int64_t size = $self->Size();
      std::unordered_set<int64_t> seen;
      for (const int64_t pickup : pickups) {
        if (pickup < 0 || pickup >= size) {
          throw std::out_of_range("pickup index out of range");
        }
        if ($self->IsPickup(pickup) || $self->IsDelivery(pickup) ||
            !seen.insert(pickup).second) {
          throw std::invalid_argument(
              "pickup node already belongs to a pickup/delivery pair");
        }
      }
      for (const int64_t delivery : deliveries) {
        if (delivery < 0 || delivery >= size) {
          throw std::out_of_range("delivery index out of range");
        }
        if ($self->IsPickup(delivery) || $self->IsDelivery(delivery) ||
            !seen.insert(delivery).second) {
          throw std::invalid_argument(
              "delivery node already belongs to a pickup/delivery pair");
        }
      }
    }
    $self->AddPickupAndDeliverySets(pickup_disjunction, delivery_disjunction);
  }

  void SetPickupAndDeliveryPolicyOfVehicle(
      operations_research::routing::Model::PickupAndDeliveryPolicy policy,
      int vehicle) {
    ::CheckModelNotClosed(*$self, "SetPickupAndDeliveryPolicyOfVehicle");
    ::CheckVehicleIndex(*$self, vehicle);
    $self->SetPickupAndDeliveryPolicyOfVehicle(policy, vehicle);
  }

  void SetPickupAndDeliveryPolicyOfAllVehicles(
      operations_research::routing::Model::PickupAndDeliveryPolicy policy) {
    ::CheckModelNotClosed(*$self, "SetPickupAndDeliveryPolicyOfAllVehicles");
    if ($self->vehicles() == 0) {
      throw ::RoutingInvalidOperationError("model has no vehicles");
    }
    $self->SetPickupAndDeliveryPolicyOfAllVehicles(policy);
  }

  operations_research::routing::Model::PickupAndDeliveryPolicy
  GetPickupAndDeliveryPolicyOfVehicle(int vehicle) const {
    ::CheckVehicleIndex(*$self, vehicle);
    return $self->GetPickupAndDeliveryPolicyOfVehicle(vehicle);
  }

  int64_t GetArcCostForClass(int64_t from_index, int64_t to_index,
                             int64_t cost_class_index) const {
    ::CheckModelClosed(*$self, "GetArcCostForClass");
    ::CheckNodeIndex(*$self, from_index, "from_index");
    ::CheckNodeIndex(*$self, to_index, "to_index");
    if (cost_class_index < 0 ||
        cost_class_index >= $self->GetCostClassesCount()) {
      throw std::out_of_range("cost_class_index out of range");
    }
    return $self->GetArcCostForClass(from_index, to_index, cost_class_index);
  }

  int64_t GetHomogeneousCost(int64_t from_index, int64_t to_index) const {
    ::CheckModelClosed(*$self, "GetHomogeneousCost");
    if ($self->vehicles() == 0) {
      throw ::RoutingInvalidOperationError("model has no vehicles");
    }
    ::CheckNodeIndex(*$self, from_index, "from_index");
    ::CheckNodeIndex(*$self, to_index, "to_index");
    return $self->GetHomogeneousCost(from_index, to_index);
  }

  int64_t GetArcCostForFirstSolution(int64_t from_index,
                                     int64_t to_index) const {
    ::CheckModelClosed(*$self, "GetArcCostForFirstSolution");
    if ($self->vehicles() == 0) {
      throw ::RoutingInvalidOperationError("model has no vehicles");
    }
    ::CheckNodeIndex(*$self, from_index, "from_index");
    ::CheckNodeIndex(*$self, to_index, "to_index");
    return $self->GetArcCostForFirstSolution(from_index, to_index);
  }

  operations_research::routing::CostClassIndex GetCostClassIndexOfVehicle(
      int64_t vehicle) const {
    ::CheckModelClosed(*$self, "GetCostClassIndexOfVehicle");
    ::CheckVehicleIndex(*$self, vehicle);
    return $self->GetCostClassIndexOfVehicle(vehicle);
  }

  operations_research::routing::VehicleClassIndex GetVehicleClassIndexOfVehicle(
      int64_t vehicle) const {
    ::CheckModelClosed(*$self, "GetVehicleClassIndexOfVehicle");
    ::CheckVehicleIndex(*$self, vehicle);
    return $self->GetVehicleClassIndexOfVehicle(vehicle);
  }

  operations_research::IntVar* ResourceVar(int vehicle,
                                           int resource_group) const {
    ::CheckVehicleIndex(*$self, vehicle);
    if (resource_group < 0 ||
        resource_group >= static_cast<int>($self->GetResourceGroups().size())) {
      throw std::out_of_range("resource_group index out of range");
    }
    return $self->ResourceVar(vehicle, resource_group);
  }

  const std::vector<operations_research::IntVar*>& ResourceVars(
      int resource_group) const {
    if (resource_group < 0 ||
        resource_group >= static_cast<int>($self->GetResourceGroups().size())) {
      throw std::out_of_range("resource_group index out of range");
    }
    return $self->ResourceVars(resource_group);
  }

  int64_t UnperformedPenalty(int64_t var_index) const {
    if (var_index < 0 || var_index >= $self->Size()) {
      throw std::out_of_range("var_index out of range");
    }
    return $self->UnperformedPenalty(var_index);
  }

  int64_t UnperformedPenaltyOrValue(int64_t default_value,
                                    int64_t var_index) const {
    if (var_index < 0 || var_index >= $self->Size()) {
      throw std::out_of_range("var_index out of range");
    }
    return $self->UnperformedPenaltyOrValue(default_value, var_index);
  }

  bool RoutesToAssignment(const std::vector<std::vector<int64_t>>& routes,
                          bool ignore_inactive_indices, bool close_routes,
                          operations_research::Assignment* assignment) const {
    if (assignment == nullptr) {
      throw ::RoutingArgumentNullError("assignment must not be null");
    }
    if (assignment->solver() != $self->solver()) {
      throw std::invalid_argument(
          "assignment does not belong to this model's solver");
    }
    return $self->RoutesToAssignment(routes, ignore_inactive_indices,
                                     close_routes, assignment);
  }

  operations_research::Assignment* CompactAssignment(
      const operations_research::Assignment& assignment) const {
    ::CheckModelClosed(*$self, "CompactAssignment");
    ::CheckAssignmentForCompaction(*$self, assignment);
    return $self->CompactAssignment(assignment);
  }

  operations_research::Assignment* CompactAndCheckAssignment(
      const operations_research::Assignment& assignment) const {
    ::CheckModelClosed(*$self, "CompactAndCheckAssignment");
    ::CheckAssignmentForCompaction(*$self, assignment);
    return $self->CompactAndCheckAssignment(assignment);
  }

  std::vector<operations_research::routing::DisjunctionIndex>
  GetDisjunctionIndices(int64_t index) const {
    if (index < 0 || index >= $self->Size() + $self->vehicles()) {
      throw std::out_of_range("index out of range");
    }
    absl::Span<const operations_research::routing::DisjunctionIndex> indices =
        $self->GetDisjunctionIndices(index);
    return std::vector<operations_research::routing::DisjunctionIndex>(
        indices.begin(), indices.end());
  }

  std::vector<int64_t> GetDisjunctionNodeIndices(
      operations_research::routing::DisjunctionIndex index) const {
    if (index.value() < 0 ||
        index.value() >= $self->GetNumberOfDisjunctions()) {
      throw std::out_of_range("disjunction index out of range");
    }
    absl::Span<const int64_t> indices = $self->GetDisjunctionNodeIndices(index);
    return std::vector<int64_t>(indices.begin(), indices.end());
  }

  std::vector<std::vector<int64_t>> GetPerfectBinaryDisjunctions() const {
    const std::vector<std::pair<int64_t, int64_t>> pairs =
        $self->GetPerfectBinaryDisjunctions();
    std::vector<std::vector<int64_t>> result;
    result.reserve(pairs.size());
    for (const auto& p : pairs) {
      result.push_back({p.first, p.second});
    }
    return result;
  }

  operations_research::IntVar* ApplyLocks(const std::vector<int64_t>& locks) {
    if ($self->vehicles() != 1) {
      throw ::RoutingInvalidOperationError(
          "ApplyLocks requires a single-vehicle model");
    }
    const int64_t size = $self->Size();
    for (const int64_t index : locks) {
      if (index < 0 || index >= size) {
        throw std::out_of_range("lock index out of range");
      }
    }
    return $self->ApplyLocks(absl::Span<const int64_t>(locks));
  }

  std::vector<int> GetDimensionResourceGroupIndices(
      const operations_research::routing::Dimension* dimension) const {
    if (dimension == nullptr) {
      throw ::RoutingArgumentNullError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    ::CheckModelClosed(*$self, "GetDimensionResourceGroupIndices");
    absl::Span<const int> indices =
        $self->GetDimensionResourceGroupIndices(dimension);
    return std::vector<int>(indices.begin(), indices.end());
  }

  int GetDimensionResourceGroupIndex(
      const operations_research::routing::Dimension* dimension) const {
    if (dimension == nullptr) {
      throw ::RoutingArgumentNullError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    ::CheckModelClosed(*$self, "GetDimensionResourceGroupIndex");
    absl::Span<const int> indices =
        $self->GetDimensionResourceGroupIndices(dimension);
    if (indices.size() != 1) {
      throw ::RoutingInvalidOperationError(
          "dimension must be attached to exactly one resource group");
    }
    return indices[0];
  }

  operations_research::routing::Model::ResourceGroup* AddResourceGroup() {
    ::CheckModelNotClosed(*$self, "AddResourceGroup");
    return $self->AddResourceGroup();
  }

  operations_research::routing::Model::ResourceGroup* GetResourceGroup(
      int rg_index) const {
    if (rg_index < 0 ||
        rg_index >= static_cast<int>($self->GetResourceGroups().size())) {
      throw std::out_of_range("resource group index out of range");
    }
    return $self->GetResourceGroup(rg_index);
  }

  std::vector<operations_research::routing::Model::ResourceGroup*>
  GetResourceGroups() const {
    const auto& groups = $self->GetResourceGroups();
    std::vector<operations_research::routing::Model::ResourceGroup*> result;
    result.reserve(groups.size());
    for (const auto& group : groups) {
      result.push_back(group.get());
    }
    return result;
  }

  const std::vector<int64_t>& GetSoftSameVehicleIndices(int index) const {
    if (index < 0 || index >= $self->GetNumberOfSoftSameVehicleConstraints()) {
      throw std::out_of_range(
          "soft same vehicle constraint index out of range");
    }
    return $self->GetSoftSameVehicleIndices(index);
  }

  int64_t GetSoftSameVehicleCost(int index) const {
    if (index < 0 || index >= $self->GetNumberOfSoftSameVehicleConstraints()) {
      throw std::out_of_range(
          "soft same vehicle constraint index out of range");
    }
    return $self->GetSoftSameVehicleCost(index);
  }

  operations_research::routing::Model::PickupDeliveryPosition*
  GetPickupPosition(int64_t node_index) const {
    if (node_index < 0 || node_index >= $self->Size()) {
      throw std::out_of_range("node_index out of range");
    }
    std::optional<operations_research::routing::Model::PickupDeliveryPosition>
        pos = $self->GetPickupPosition(node_index);
    if (!pos.has_value()) return nullptr;
    return new operations_research::routing::Model::PickupDeliveryPosition(
        pos.value());
  }

  operations_research::routing::Model::PickupDeliveryPosition*
  GetDeliveryPosition(int64_t node_index) const {
    if (node_index < 0 || node_index >= $self->Size()) {
      throw std::out_of_range("node_index out of range");
    }
    std::optional<operations_research::routing::Model::PickupDeliveryPosition>
        pos = $self->GetDeliveryPosition(node_index);
    if (!pos.has_value()) return nullptr;
    return new operations_research::routing::Model::PickupDeliveryPosition(
        pos.value());
  }

  std::optional<int64_t> GetFirstMatchingPickupDeliverySibling(
      int64_t node, std::function<bool(int64_t)> is_match) const {
    if (node < 0 || node >= $self->Size()) {
      throw std::out_of_range("node index out of range");
    }
    if (!is_match) {
      throw ::RoutingArgumentNullError("is_match must not be null");
    }
    return $self->GetFirstMatchingPickupDeliverySibling(node, is_match);
  }

  int GetVisitType(int64_t index) const {
    ::CheckNodeIndex(*$self, index);
    return $self->GetVisitType(index);
  }

  operations_research::routing::Model::VisitTypePolicy GetVisitTypePolicy(
      int64_t index) const {
    ::CheckNodeIndex(*$self, index);
    return $self->GetVisitTypePolicy(index);
  }

  const std::vector<int>& GetSingleNodesOfType(int type) const {
    ::CheckModelClosed(*$self, "GetSingleNodesOfType");
    ::CheckVisitType(*$self, type);
    return $self->GetSingleNodesOfType(type);
  }

  const std::vector<int>& GetPairIndicesOfType(int type) const {
    ::CheckModelClosed(*$self, "GetPairIndicesOfType");
    ::CheckVisitType(*$self, type);
    return $self->GetPairIndicesOfType(type);
  }

  void AddHardTypeIncompatibility(int type1, int type2) {
    ::CheckModelNotClosed(*$self, "AddHardTypeIncompatibility");
    ::CheckVisitType(*$self, type1);
    ::CheckVisitType(*$self, type2);
    $self->AddHardTypeIncompatibility(type1, type2);
  }

  void AddTemporalTypeIncompatibility(int type1, int type2) {
    ::CheckModelNotClosed(*$self, "AddTemporalTypeIncompatibility");
    ::CheckVisitType(*$self, type1);
    ::CheckVisitType(*$self, type2);
    $self->AddTemporalTypeIncompatibility(type1, type2);
  }

  std::vector<int> GetHardTypeIncompatibilitiesOfType(int type) const {
    ::CheckModelClosed(*$self, "GetHardTypeIncompatibilitiesOfType");
    ::CheckVisitType(*$self, type);
    const absl::flat_hash_set<int>& types =
        $self->GetHardTypeIncompatibilitiesOfType(type);
    std::vector<int> result(types.begin(), types.end());
    std::sort(result.begin(), result.end());
    return result;
  }

  std::vector<int> GetTemporalTypeIncompatibilitiesOfType(int type) const {
    ::CheckModelClosed(*$self, "GetTemporalTypeIncompatibilitiesOfType");
    ::CheckVisitType(*$self, type);
    const absl::flat_hash_set<int>& types =
        $self->GetTemporalTypeIncompatibilitiesOfType(type);
    std::vector<int> result(types.begin(), types.end());
    std::sort(result.begin(), result.end());
    return result;
  }

  void AddSameVehicleRequiredTypeAlternatives(
      int dependent_type, const std::vector<int>& required_type_alternatives) {
    ::CheckModelNotClosed(*$self, "AddSameVehicleRequiredTypeAlternatives");
    ::CheckVisitType(*$self, dependent_type);
    for (const int required_type : required_type_alternatives) {
      ::CheckVisitType(*$self, required_type);
    }
    $self->AddSameVehicleRequiredTypeAlternatives(
        dependent_type,
        absl::flat_hash_set<int>(required_type_alternatives.begin(),
                                 required_type_alternatives.end()));
  }

  void AddRequiredTypeAlternativesWhenAddingType(
      int dependent_type, const std::vector<int>& required_type_alternatives) {
    ::CheckModelNotClosed(*$self, "AddRequiredTypeAlternativesWhenAddingType");
    ::CheckVisitType(*$self, dependent_type);
    for (const int required_type : required_type_alternatives) {
      ::CheckVisitType(*$self, required_type);
    }
    $self->AddRequiredTypeAlternativesWhenAddingType(
        dependent_type,
        absl::flat_hash_set<int>(required_type_alternatives.begin(),
                                 required_type_alternatives.end()));
  }

  void AddRequiredTypeAlternativesWhenRemovingType(
      int dependent_type, const std::vector<int>& required_type_alternatives) {
    ::CheckModelNotClosed(*$self, "AddRequiredTypeAlternativesWhenRemovingType");
    ::CheckVisitType(*$self, dependent_type);
    for (const int required_type : required_type_alternatives) {
      ::CheckVisitType(*$self, required_type);
    }
    $self->AddRequiredTypeAlternativesWhenRemovingType(
        dependent_type,
        absl::flat_hash_set<int>(required_type_alternatives.begin(),
                                 required_type_alternatives.end()));
  }

  std::vector<std::vector<int>> GetSameVehicleRequiredTypeAlternativesOfType(
      int type) const {
    ::CheckModelClosed(*$self, "GetSameVehicleRequiredTypeAlternativesOfType");
    ::CheckVisitType(*$self, type);
    const auto& sets = $self->GetSameVehicleRequiredTypeAlternativesOfType(type);
    std::vector<std::vector<int>> result;
    result.reserve(sets.size());
    for (const auto& s : sets) {
      std::vector<int> v(s.begin(), s.end());
      std::sort(v.begin(), v.end());
      result.push_back(std::move(v));
    }
    return result;
  }

  std::vector<std::vector<int>> GetRequiredTypeAlternativesWhenAddingType(
      int type) const {
    ::CheckModelClosed(*$self, "GetRequiredTypeAlternativesWhenAddingType");
    ::CheckVisitType(*$self, type);
    const auto& sets = $self->GetRequiredTypeAlternativesWhenAddingType(type);
    std::vector<std::vector<int>> result;
    result.reserve(sets.size());
    for (const auto& s : sets) {
      std::vector<int> v(s.begin(), s.end());
      std::sort(v.begin(), v.end());
      result.push_back(std::move(v));
    }
    return result;
  }

  std::vector<std::vector<int>> GetRequiredTypeAlternativesWhenRemovingType(
      int type) const {
    ::CheckModelClosed(*$self, "GetRequiredTypeAlternativesWhenRemovingType");
    ::CheckVisitType(*$self, type);
    const auto& sets = $self->GetRequiredTypeAlternativesWhenRemovingType(type);
    std::vector<std::vector<int>> result;
    result.reserve(sets.size());
    for (const auto& s : sets) {
      std::vector<int> v(s.begin(), s.end());
      std::sort(v.begin(), v.end());
      result.push_back(std::move(v));
    }
    return result;
  }

  void SetPathEnergyCostOfVehicle(const std::string& force,
                                  const std::string& distance,
                                  int64_t cost_per_unit, int vehicle) {
    ::CheckModelNotClosed(*$self, "SetPathEnergyCostOfVehicle");
    ::CheckVehicleIndex(*$self, vehicle);
    if (cost_per_unit < 0) {
      throw std::invalid_argument("cost_per_unit must be non-negative");
    }
    $self->SetPathEnergyCostOfVehicle(force, distance, cost_per_unit, vehicle);
  }

  void SetPathEnergyCostsOfVehicle(const std::string& force,
                                   const std::string& distance,
                                   int64_t threshold,
                                   int64_t cost_per_unit_below_threshold,
                                   int64_t cost_per_unit_above_threshold,
                                   int vehicle) {
    ::CheckModelNotClosed(*$self, "SetPathEnergyCostsOfVehicle");
    ::CheckVehicleIndex(*$self, vehicle);
    if (threshold < 0 || cost_per_unit_below_threshold < 0 ||
        cost_per_unit_above_threshold < 0) {
      throw std::invalid_argument("energy cost parameters must be non-negative");
    }
    $self->SetPathEnergyCostsOfVehicle(
        force, distance, threshold, cost_per_unit_below_threshold,
        cost_per_unit_above_threshold, vehicle);
  }

  std::optional<int64_t> GetRouteCost(const std::vector<int64_t>& route) const {
    return $self->GetRouteCost(absl::Span<const int64_t>(route));
  }

  void SetAllowedVehiclesForIndex(const std::vector<int>& vehicles,
                                  int64_t index) {
    ::CheckModelNotClosed(*$self, "SetAllowedVehiclesForIndex");
    ::CheckNodeIndex(*$self, index);
    for (const int vehicle : vehicles) {
      ::CheckVehicleIndex(*$self, vehicle);
    }
    $self->SetAllowedVehiclesForIndex(absl::Span<const int>(vehicles), index);
  }

  void AddRouteConstraint(
      operations_research::routing::RouteConstraintCallback* route_evaluator,
      bool costs_are_homogeneous_across_vehicles = false) {
    if (route_evaluator == nullptr) {
      throw ::RoutingArgumentNullError("route_evaluator must not be null");
    }
    ::CheckModelNotClosed(*$self, "AddRouteConstraint");
    $self->AddRouteConstraint(
        [route_evaluator](absl::Span<const int64_t> route)
        -> std::optional<int64_t> {
        const operations_research::routing::RouteConstraintResult result =
        route_evaluator->Evaluate(std::vector<int64_t>(route.begin(), route.end()));
        if (!result.is_satisfied) return std::nullopt;
        return result.cost;
        },
        costs_are_homogeneous_across_vehicles);
  }

  void SetVehicleUsedWhenEmpty(bool is_used, int vehicle) {
    ::CheckModelNotClosed(*$self, "SetVehicleUsedWhenEmpty");
    ::CheckVehicleIndex(*$self, vehicle);
    $self->SetVehicleUsedWhenEmpty(is_used, vehicle);
  }

  void SetMaximumNumberOfActiveVehicles(int max_active_vehicles) {
    ::CheckModelNotClosed(*$self, "SetMaximumNumberOfActiveVehicles");
    $self->SetMaximumNumberOfActiveVehicles(max_active_vehicles);
  }

  bool IsVehicleUsedWhenEmpty(int vehicle) const {
    ::CheckVehicleIndex(*$self, vehicle);
    return $self->IsVehicleUsedWhenEmpty(vehicle);
  }

  bool HasVehicleWithCostClassIndex(
      operations_research::routing::CostClassIndex cost_class_index) const {
    ::CheckModelClosed(*$self, "HasVehicleWithCostClassIndex");
    if (cost_class_index.value() < 0) {
      return false;
    }
    return $self->HasVehicleWithCostClassIndex(cost_class_index);
  }

  int GetVehicleOfClass(
      operations_research::routing::VehicleClassIndex vehicle_class) const {
    ::CheckModelClosed(*$self, "GetVehicleOfClass");
    if (vehicle_class.value() < 0) {
      throw std::out_of_range("vehicle_class index out of range");
    }
    return $self->GetVehicleOfClass(vehicle_class);
  }

  const operations_research::routing::Model::VehicleTypeContainer&
  GetVehicleTypeContainer() const {
    ::CheckModelClosed(*$self, "GetVehicleTypeContainer");
    return $self->GetVehicleTypeContainer();
  }

  const operations_research::routing::Model::NodeNeighborsByCostClass*
  GetOrCreateNodeNeighborsByCostClass(
      const operations_research::routing::Model::NodeNeighborsParameters& params) {
    ::CheckModelClosed(*$self, "GetOrCreateNodeNeighborsByCostClass");
    if (params.num_neighbors < 0) {
      throw std::invalid_argument("num_neighbors must be non-negative");
    }
    return $self->GetOrCreateNodeNeighborsByCostClass(params);
  }

  operations_research::DecisionBuilder* MakeGuidedSlackFinalizer(
      const operations_research::routing::Dimension* dimension,
      std::function<int64_t(int64_t)> initializer) {
    if (dimension == nullptr) {
      throw ::RoutingArgumentNullError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    if ($self->vehicles() == 0) {
      throw std::invalid_argument("model must have at least one vehicle");
    }
    if (!initializer) {
      throw ::RoutingArgumentNullError("initializer must not be null");
    }
    return $self->MakeGuidedSlackFinalizer(dimension, std::move(initializer));
  }

  operations_research::DecisionBuilder* MakeSelfDependentDimensionFinalizer(
      const operations_research::routing::Dimension* dimension) {
    if (dimension == nullptr) {
      throw ::RoutingArgumentNullError("dimension must not be null");
    }
    if (dimension->model() != $self) {
      throw std::invalid_argument("dimension does not belong to this model");
    }
    if (dimension->base_dimension() != dimension) {
      throw std::invalid_argument("dimension must be self-dependent");
    }
    if ($self->vehicles() == 0) {
      throw std::invalid_argument("model must have at least one vehicle");
    }
    return $self->MakeSelfDependentDimensionFinalizer(dimension);
  }

  const operations_research::Assignment* SolveWithParameters(
      const operations_research::routing::RoutingSearchParameters&
          search_parameters) {
    return $self->SolveWithParameters(search_parameters, nullptr);
  }

  const operations_research::Assignment* SolveWithIteratedLocalSearch(
      const operations_research::routing::RoutingSearchParameters&
          search_parameters) {
    if (!search_parameters.has_iterated_local_search_parameters()) {
      throw std::invalid_argument(
          "search_parameters must have iterated_local_search_parameters set");
    }
    const std::vector<std::string> errors =
        operations_research::routing::FindErrorsInIteratedLocalSearchParameters(
            search_parameters.iterated_local_search_parameters());
    if (!errors.empty()) {
      std::string message = "invalid iterated_local_search_parameters: ";
      for (size_t i = 0; i < errors.size(); ++i) {
        if (i > 0) message += "; ";
        message += errors[i];
      }
      throw std::invalid_argument(message);
    }
    return $self->SolveWithIteratedLocalSearch(search_parameters);
  }

  void SetAssignmentFromOtherModelAssignment(
      operations_research::Assignment* target_assignment,
      const operations_research::routing::Model* source_model,
      const operations_research::Assignment* source_assignment) {
    if (target_assignment == nullptr) {
      throw ::RoutingArgumentNullError("target_assignment must not be null");
    }
    if (source_model == nullptr) {
      throw ::RoutingArgumentNullError("source_model must not be null");
    }
    if (source_assignment == nullptr) {
      throw ::RoutingArgumentNullError("source_assignment must not be null");
    }
    ::CheckModelClosed(*$self, "SetAssignmentFromOtherModelAssignment");
    if (target_assignment->solver() != $self->solver()) {
      throw std::invalid_argument(
          "target_assignment does not belong to target model's solver");
    }
    if (source_assignment->solver() != source_model->solver()) {
      throw std::invalid_argument(
          "source_assignment does not belong to source_model's solver");
    }
    if (source_model->Size() != $self->Size() ||
        source_model->vehicles() != $self->vehicles()) {
      throw std::invalid_argument(
          "source_model must have the same size and number of vehicles as "
          "target model");
    }
    const int size = $self->Size();
    for (int i = 0; i < size; ++i) {
      const operations_research::IntVar* next_var = source_model->NextVar(i);
      if (!source_assignment->Contains(next_var) ||
          !source_assignment->Bound(next_var)) {
        throw std::invalid_argument(
            "source_assignment does not bind all next variables");
      }
    }
    if (!$self->CostsAreHomogeneousAcrossVehicles()) {
      for (int i = 0; i < size + $self->vehicles(); ++i) {
        const operations_research::IntVar* vehicle_var =
            source_model->VehicleVar(i);
        if (!source_assignment->Contains(vehicle_var) ||
            !source_assignment->Bound(vehicle_var)) {
          throw std::invalid_argument(
              "source_assignment does not bind all vehicle variables");
        }
      }
    }
    $self->SetAssignmentFromOtherModelAssignment(
        target_assignment, source_model, source_assignment);
  }

  const operations_research::Assignment* SolveFromAssignmentWithParameters(
      const operations_research::Assignment* assignment,
      const operations_research::routing::RoutingSearchParameters&
          search_parameters) {
    if (assignment != nullptr && assignment->solver() != $self->solver()) {
      throw std::invalid_argument(
          "assignment does not belong to this model's solver");
    }
    return $self->SolveFromAssignmentWithParameters(
        assignment, search_parameters, nullptr);
  }

  const operations_research::Assignment* SolveFromAssignmentsWithParameters(
      const std::vector<const operations_research::Assignment*>& assignments,
      const operations_research::routing::RoutingSearchParameters&
          search_parameters) {
    for (const operations_research::Assignment* const assignment :
         assignments) {
      if (assignment != nullptr && assignment->solver() != $self->solver()) {
        throw std::invalid_argument(
            "assignment does not belong to this model's solver");
      }
    }
    return $self->SolveFromAssignmentsWithParameters(
        assignments, search_parameters, nullptr);
  }

  const operations_research::Assignment* FastSolveFromAssignmentWithParameters(
      const operations_research::Assignment* assignment,
      const operations_research::routing::RoutingSearchParameters&
          search_parameters,
      bool check_solution_in_cp) {
    if (assignment != nullptr && assignment->solver() != $self->solver()) {
      throw std::invalid_argument(
          "assignment does not belong to this model's solver");
    }
    return $self->FastSolveFromAssignmentWithParameters(
        assignment, search_parameters, check_solution_in_cp, nullptr);
  }

  std::vector<std::vector<int64_t>> AssignmentToRoutes(
      const operations_research::Assignment& assignment) const {
    ::CheckModelClosed(*$self, "AssignmentToRoutes");
    ::CheckAssignmentRoutesBound(*$self, assignment);
    std::vector<std::vector<int64_t>> routes;
    $self->AssignmentToRoutes(assignment, &routes);
    return routes;
  }

  std::vector<std::vector<int64_t>> GetRoutesFromAssignment(
      const operations_research::Assignment& assignment) {
    ::CheckModelClosed(*$self, "GetRoutesFromAssignment");
    if (assignment.solver() != $self->solver()) {
      throw std::invalid_argument(
          "assignment does not belong to this model's solver");
    }
    const int num_vehicles = $self->vehicles();
    const int model_size = $self->Size();
    const int num_indices = model_size + num_vehicles;
    std::vector<std::vector<int64_t>> routes(num_vehicles);
    for (int vehicle = 0; vehicle < num_vehicles; ++vehicle) {
      std::vector<int64_t>& route = routes[vehicle];
      int64_t index = $self->Start(vehicle);
      route.push_back(index);
      int num_visited_indices = 0;
      while (!$self->IsEnd(index)) {
        if (index < 0 || index >= model_size) {
          throw std::invalid_argument(
              "assignment contains out-of-range node index");
        }
        const operations_research::IntVar* const next_var =
            $self->NextVar(index);
        if (!assignment.Contains(next_var) || !assignment.Bound(next_var)) {
          throw std::invalid_argument(
              "assignment does not bind all route next variables");
        }
        index = assignment.Value(next_var);
        if (index < 0 || index >= num_indices) {
          throw std::invalid_argument(
              "assignment contains out-of-range next node index");
        }
        route.push_back(index);
        if (++num_visited_indices > model_size) {
          throw std::invalid_argument("assignment contains a cycle");
        }
      }
    }
    return routes;
  }

  const operations_research::Assignment*
  PackCumulsOfOptimizerDimensionsFromAssignment(
      const operations_research::Assignment* original_assignment,
      absl::Duration duration_limit) {
    ::CheckModelClosed(*$self, "PackCumulsOfOptimizerDimensionsFromAssignment");
    if (original_assignment != nullptr &&
        original_assignment->solver() != $self->solver()) {
      throw std::invalid_argument(
          "original_assignment does not belong to this model's solver");
    }
    return $self->PackCumulsOfOptimizerDimensionsFromAssignment(
        original_assignment, duration_limit, nullptr);
  }

  std::vector<int> GetSameVehicleIndicesOfIndex(int node) const {
    ::CheckModelClosed(*$self, "GetSameVehicleIndicesOfIndex");
    if (node < 0 || node >= $self->Size()) {
      throw std::out_of_range("node index out of range");
    }
    absl::Span<const int> indices = $self->GetSameVehicleIndicesOfIndex(node);
    return std::vector<int>(indices.begin(), indices.end());
  }

  void AddSameActivityGroup(const std::vector<int>& nodes) {
    ::CheckModelNotClosed(*$self, "AddSameActivityGroup");
    const int size = $self->Size();
    for (const int node : nodes) {
      if (node < 0 || node >= size) {
        throw std::out_of_range("node index out of range");
      }
    }
    $self->AddSameActivityGroup(absl::Span<const int>(nodes));
  }

  std::vector<int> GetSameActivityIndicesOfIndex(int node) const {
    ::CheckModelClosed(*$self, "GetSameActivityIndicesOfIndex");
    if (node < 0 || node >= $self->Size()) {
      throw std::out_of_range("node index out of range");
    }
    absl::Span<const int> indices = $self->GetSameActivityIndicesOfIndex(node);
    return std::vector<int>(indices.begin(), indices.end());
  }

  int GetSameActivityGroupOfIndex(int node) const {
    ::CheckModelClosed(*$self, "GetSameActivityGroupOfIndex");
    if (node < 0 || node >= $self->Size()) {
      throw std::out_of_range("node index out of range");
    }
    return $self->GetSameActivityGroupOfIndex(node);
  }

  const std::vector<int>& GetSameActivityGroups() const {
    ::CheckModelClosed(*$self, "GetSameActivityGroups");
    return $self->GetSameActivityGroups();
  }

  int GetSameActivityGroupsCount() const {
    ::CheckModelClosed(*$self, "GetSameActivityGroupsCount");
    return $self->GetSameActivityGroupsCount();
  }

  std::vector<int> GetSameActivityIndicesOfGroup(int group) const {
    ::CheckModelClosed(*$self, "GetSameActivityIndicesOfGroup");
    if (group < 0 || group >= $self->GetSameActivityGroupsCount()) {
      throw std::out_of_range("group index out of range");
    }
    absl::Span<const int> indices = $self->GetSameActivityIndicesOfGroup(group);
    return std::vector<int>(indices.begin(), indices.end());
  }

  std::vector<int> GetVehiclesOfSameClass(int64_t start_end_index) const {
    ::CheckModelClosed(*$self, "GetVehiclesOfSameClass");
    if (start_end_index < 0 ||
        start_end_index >= $self->Size() + $self->vehicles()) {
      throw std::out_of_range("start_end_index out of range");
    }
    if (!$self->IsStart(start_end_index) && !$self->IsEnd(start_end_index)) {
      throw std::invalid_argument(
          "start_end_index must be a vehicle start or end index");
    }
    const std::deque<int>& vehicles =
        $self->GetVehiclesOfSameClass(start_end_index);
    return std::vector<int>(vehicles.begin(), vehicles.end());
  }

  std::vector<std::vector<int64_t>> GetSameVehicleClassArcs(
      int64_t from_index, int64_t to_index) const {
    ::CheckModelClosed(*$self, "GetSameVehicleClassArcs");
    const int64_t num_indices = $self->Size() + $self->vehicles();
    if (from_index < 0 || from_index >= num_indices) {
      throw std::out_of_range("from_index out of range");
    }
    if (to_index < 0 || to_index >= num_indices) {
      throw std::out_of_range("to_index out of range");
    }
    const std::vector<std::pair<int64_t, int64_t>> arcs =
        $self->GetSameVehicleClassArcs(from_index, to_index);
    std::vector<std::vector<int64_t>> result;
    result.reserve(arcs.size());
    for (const auto& arc : arcs) {
      result.push_back({arc.first, arc.second});
    }
    return result;
  }
}

%rename(SolveModelWithSat) operations_research::routing::SolveModelWithSatChecked;
%inline %{
namespace operations_research::routing {
bool SolveModelWithSatChecked(
    operations_research::routing::Model* model,
    operations_research::routing::SearchStats* search_stats,
    const operations_research::routing::RoutingSearchParameters& search_parameters,
    const operations_research::Assignment* initial_solution,
    operations_research::Assignment* solution) {
  if (model == nullptr) {
    throw ::RoutingArgumentNullError("model must not be null");
  }
  if (solution == nullptr) {
    throw ::RoutingArgumentNullError("solution must not be null");
  }
  ::CheckModelClosed(*model, "SolveModelWithSat");
  if (solution->solver() != model->solver()) {
    throw std::invalid_argument("solution does not belong to model's solver");
  }
  if (initial_solution != nullptr) {
    if (initial_solution->solver() != model->solver()) {
      throw std::invalid_argument(
          "initial_solution does not belong to model's solver");
    }
    const int num_nodes = static_cast<int>(model->Nexts().size());
    const int num_indices = model->Size() + model->vehicles();
    for (int tail = 0; tail < num_nodes; ++tail) {
      const operations_research::IntVar* const next_var = model->NextVar(tail);
      if (!initial_solution->Contains(next_var) ||
          !initial_solution->Bound(next_var)) {
        throw std::invalid_argument(
            "initial_solution does not bind all next variables");
      }
      const int64_t head = initial_solution->Value(next_var);
      if (head < 0 || head >= num_indices) {
        throw std::invalid_argument(
            "initial_solution contains out-of-range next node index");
      }
    }
  }
  return operations_research::routing::SolveModelWithSat(
      model, search_stats, search_parameters, initial_solution, solution);
}
}  // namespace operations_research::routing
%}

%exception;
%clear const operations_research::routing::Model* routing_model;
%clear int num_bounds;
%clear operations_research::LocalSearchFilter*;
%clear operations_research::LocalSearchOperator*;
%clear operations_research::SearchMonitor*;
