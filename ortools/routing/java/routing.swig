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
//swiglint: disable full-signature

%module Globals

%include "std_pair.i"
%template(IntBoolPair) std::pair<int, bool>;

%include "ortools/util/java/vector.swig"
%include "ortools/util/java/proto.i"
%import "ortools/constraint_solver/java/constraint_solver.swig"
%import "ortools/util/java/sorted_interval_list.swig" // Domain

%include "ortools/routing/java/index_manager.swig"

// We need to forward-declare the proto here, so that PROTO_INPUT involving it
// works correctly. The order matters very much: this declaration needs to be
// before the %{ #include ".../routing.h" %}.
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

// Include the files we want to wrap a first time.
%{
#include "ortools/routing/enums.pb.h"
#include "ortools/routing/ils.pb.h"
#include "ortools/routing/types.h"
#include "ortools/routing/index_manager.h"
#include "ortools/routing/parameters.pb.h"
#include "ortools/routing/parameters.h"
#include "ortools/routing/routing.h"
#include "ortools/util/optional_boolean.pb.h"

class RAIIExceptionChecker {
  public:
    RAIIExceptionChecker(JNIEnv* jenv) : jenv_(jenv) {}
    ~RAIIExceptionChecker() { assert(jenv_->ExceptionCheck() == 0); }
  private:
    JNIEnv* const jenv_;
};
%}

// Add needed import to GlobalsJNI.java
%pragma(java) jniclassimports=%{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.IntVar;
import com.google.ortools.constraintsolver.IntervalVar;
import com.google.ortools.constraintsolver.LocalSearchFilter;
import com.google.ortools.constraintsolver.LocalSearchOperator;
import com.google.ortools.constraintsolver.SearchMonitor;

// Used to wrap Domain
import com.google.ortools.util.Domain;

// Used to wrap std::function<std::string()>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/Supplier.html
import java.util.function.Supplier;

// Used to wrap std::function<bool()>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/BooleanSupplier.html
import java.util.function.BooleanSupplier;

// Used to wrap std::function<int(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongToIntFunction.html
import java.util.function.LongToIntFunction;

// Used to wrap std::function<int64_t(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongUnaryOperator.html
import java.util.function.LongUnaryOperator;

// Used to wrap std::function<int64_t(int64_t, int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongBinaryOperator.html
import java.util.function.LongBinaryOperator;

// Used to wrap std::function<int64_t(int64_t, int64_t, int64_t)>
// note: Java does not provide TernaryOperator so we provide it
import com.google.ortools.constraintsolver.LongTernaryOperator;

// Used to wrap std::function<int64_t(int, int)>
// note: Java does not provide it, so we provide it.
import com.google.ortools.constraintsolver.IntIntToLongFunction;

// Used to wrap std::function<bool(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongPredicate.html
import java.util.function.LongPredicate;

// Used to wrap std::function<bool(int64_t, int64_t, int64_t)>
// note: Java does not provide TernaryPredicate so we provide it
import com.google.ortools.constraintsolver.LongTernaryPredicate;

// Used to wrap std::function<void(Solver*)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/Consumer.html
import java.util.function.Consumer;

// Used to wrap std::function<void(int64_t)>
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongConsumer.html
import java.util.function.LongConsumer;

// Used to wrap std::function<void()>
// see https://docs.oracle.com/javase/8/docs/api/java/lang/Runnable.html
import java.lang.Runnable;

// Used to wrap the route evaluator of Model::AddRouteConstraint
// (std::function<std::optional<int64_t>(const std::vector<int64_t>&)>)
import java.util.OptionalLong;
import java.util.function.Function;
%}

// Protobuf support
PROTO_INPUT(operations_research::routing::RoutingModelParameters,
            com.google.ortools.routing.RoutingModelParameters,
            parameters)
PROTO_INPUT(operations_research::routing::RoutingSearchParameters,
            com.google.ortools.routing.RoutingSearchParameters,
            search_parameters)
PROTO2_RETURN(operations_research::routing::IteratedLocalSearchParameters,
              com.google.ortools.routing.IteratedLocalSearchParameters)
PROTO2_RETURN(operations_research::routing::RoutingModelParameters,
              com.google.ortools.routing.RoutingModelParameters)
PROTO2_RETURN(operations_research::routing::RoutingSearchParameters,
              com.google.ortools.routing.RoutingSearchParameters)
PROTO_ENUM_RETURN(operations_research::routing::FirstSolutionStrategy::Value,
                  com.google.ortools.routing.FirstSolutionStrategy.Value)
PROTO_ENUM_RETURN(operations_research::routing::RoutingSearchStatus::Value,
                  com.google.ortools.routing.RoutingSearchStatus.Value)

// Add needed import to Globals.java
%pragma(java) moduleimports=%{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.IntVar;
%}

// Wrap parameters.h according to the SWIG style guide.
%ignoreall
%unignore operations_research::routing;
namespace operations_research::routing {
// parameters.h
// NOTE(user): These functions are global, so in Java, they are in the
// Globals.java file. (import com.[...].routing.Globals).
%rename (defaultRoutingSearchParameters) DefaultRoutingSearchParameters;
%rename (defaultRoutingModelParameters) DefaultRoutingModelParameters;
%rename (defaultSecondaryRoutingSearchParameters) DefaultSecondaryRoutingSearchParameters;
%rename (defaultIteratedLocalSearchParameters) DefaultIteratedLocalSearchParameters;
%rename (findErrorInRoutingSearchParameters) FindErrorInRoutingSearchParameters;
%rename (findErrorsInRoutingSearchParameters) FindErrorsInRoutingSearchParameters;
%rename (makeSetValuesFromTargets) MakeSetValuesFromTargets;
}  // namespace operations_research::routing

%include "ortools/routing/parameters.h"
%unignoreall

// Route evaluator used by Model::AddRouteConstraint().
// Maps std::function<std::optional<int64_t>(const std::vector<int64_t>&)> to
// java.util.function.Function<long[], java.util.OptionalLong>: the route is
// passed as a long[] of indices (start and end included), an empty
// OptionalLong (or null) marks the route as infeasible, otherwise its value is
// the cost of the route.
%typemap(in) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> %{
  jclass $input_object_class = jenv->GetObjectClass($input);
  if (nullptr == $input_object_class || jenv->ExceptionCheck()) return $null;
  jmethodID $input_apply_id = jenv->GetMethodID(
      $input_object_class, "apply", "(Ljava/lang/Object;)Ljava/lang/Object;");
  if (nullptr == $input_apply_id || jenv->ExceptionCheck()) return $null;

  jclass $input_optional_class = jenv->FindClass("java/util/OptionalLong");
  if (nullptr == $input_optional_class || jenv->ExceptionCheck()) return $null;
  jmethodID $input_is_present_id =
      jenv->GetMethodID($input_optional_class, "isPresent", "()Z");
  if (nullptr == $input_is_present_id || jenv->ExceptionCheck()) return $null;
  jmethodID $input_get_as_long_id =
      jenv->GetMethodID($input_optional_class, "getAsLong", "()J");
  if (nullptr == $input_get_as_long_id || jenv->ExceptionCheck()) return $null;

  // $input will be deleted once this function return.
  jobject $input_object = jenv->NewGlobalRef($input);

  // Global JNI reference deleter
  std::shared_ptr<GlobalRefGuard> $input_guard;
  {
    JavaVM* jvm;
    jenv->GetJavaVM(&jvm);
    $input_guard = std::make_shared<GlobalRefGuard>(jvm, $input_object);
  }
  $1 = [jenv, $input_object, $input_apply_id, $input_is_present_id,
        $input_get_as_long_id, $input_guard](
           const std::vector<int64_t>& route) -> std::optional<int64_t> {
    RAIIExceptionChecker exception_checker(jenv);
    const jsize size = static_cast<jsize>(route.size());
    jlongArray route_array = jenv->NewLongArray(size);
    jenv->SetLongArrayRegion(route_array, 0, size,
                             reinterpret_cast<const jlong*>(route.data()));
    jobject result =
        jenv->CallObjectMethod($input_object, $input_apply_id, route_array);
    // The evaluator is called once per changed route of every candidate
    // neighbor during the search; free local references right away so they
    // don't pile up until the solve returns to Java.
    jenv->DeleteLocalRef(route_array);
    if (result == nullptr) return std::nullopt;
    std::optional<int64_t> cost;
    if (jenv->CallBooleanMethod(result, $input_is_present_id)) {
      cost = jenv->CallLongMethod(result, $input_get_as_long_id);
    }
    jenv->DeleteLocalRef(result);
    return cost;
  };
%}
// These 4 typemaps tell SWIG which JNI and Java types to use.
%typemap(jni) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "jobject"
%typemap(jtype) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "Function<long[], OptionalLong>"
%typemap(jstype) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "Function<long[], OptionalLong>"
%typemap(javain) std::function<std::optional<int64_t>(const std::vector<int64_t>&)> "$javainput"

// Routing
// Wrap routing.h according to the SWIG style guide.
%ignoreall
%unignore operations_research::routing;
namespace operations_research::routing {

// GlobalVehicleBreaksConstraint
%typemap(javaimports) GlobalVehicleBreaksConstraint %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Constraint;
%}

// routing::Model
%unignore Model;
%unignore Model::Model;
// Map transit callback to Java @FunctionalInterface types.
// This replaces the RoutingTransitCallback[1-2] in the Java proxy class
%typemap(javaimports) Model %{
import com.google.errorprone.annotations.CanIgnoreReturnValue;
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.DecisionBuilder;
import com.google.ortools.constraintsolver.IntVar;
import com.google.ortools.constraintsolver.IntervalVar;
import com.google.ortools.constraintsolver.LocalSearchFilter;
import com.google.ortools.constraintsolver.LocalSearchOperator;
import com.google.ortools.constraintsolver.SearchMonitor;
import com.google.ortools.constraintsolver.Solver;
// Used to wrap Domain
import com.google.ortools.util.Domain;
// Used to wrap RoutingTransitCallback2
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongBinaryOperator.html
import java.util.function.LongBinaryOperator;
// Used to wrap RoutingTransitCallback1
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongUnaryOperator.html
import java.util.function.LongUnaryOperator;
// Used to wrap the route evaluator of AddRouteConstraint
import java.util.OptionalLong;
import java.util.function.Function;
%}

%ignore Model::AddDimensionDependentDimensionWithVehicleCapacity;
%ignore Model::AddSameVehicleRequiredTypeAlternatives;
%ignore Model::GetAllDimensionNames;
%ignore Model::GetAutomaticFirstSolutionStrategy;
%ignore Model::GetDeliveryIndexPairs;
%ignore Model::GetDimensions;
%ignore Model::GetDimensionsWithSoftAndSpanCosts;
%ignore Model::GetDimensionsWithSoftOrSpanCosts;
%ignore Model::GetGlobalDimensionCumulOptimizers;
%ignore Model::GetHardTypeIncompatibilitiesOfType;
%ignore Model::GetLocalDimensionCumulMPOptimizers;
%ignore Model::GetLocalDimensionCumulOptimizers;
%ignore Model::GetMutableGlobalCumulOptimizer;
%ignore Model::GetMutableLocalCumulOptimizer;
%ignore Model::GetMutableLocalCumulMPOptimizer;
%ignore Model::GetPerfectBinaryDisjunctions;
%ignore Model::GetPickupIndexPairs;
%ignore Model::GetSameVehicleRequiredTypeAlternativesOfType;
%ignore Model::HasTypeRegulations;
%ignore Model::MakeStateDependentTransit;
%ignore Model::PackCumulsOfOptimizerDimensionsFromAssignment;
%ignore Model::RegisterStateDependentTransitCallback;
%ignore Model::RemainingTime;
%ignore Model::SolveWithParameters(
    const RoutingSearchParameters& search_parameters,
    std::vector<const Assignment*>* solutions);
%ignore Model::SolveFromAssignmentWithParameters(
      const Assignment* assignment,
      const RoutingSearchParameters& search_parameters,
      std::vector<const Assignment*>* solutions);
%ignore Model::TransitCallback;
%ignore Model::StateDependentTransitCallback;
%ignore Model::UnaryTransitCallbackOrNull;
%rename (activeVar) Model::ActiveVar;
%rename (activeVehicleVar) Model::ActiveVehicleVar;
%rename (addAllActive) Model::AddAllActive;
%rename (addAtSolutionCallback) Model::AddAtSolutionCallback;

%rename (addConstantDimension) Model::AddConstantDimension;
%rename (addConstantDimensionWithSlack) Model::AddConstantDimensionWithSlack;
%rename (addVectorDimension) Model::AddVectorDimension;
%rename (addMatrixDimension) Model::AddMatrixDimension;
%javamethodmodifiers Model::AddDimension "@CanIgnoreReturnValue\n  public";
%rename (addDimension) Model::AddDimension;
%javamethodmodifiers Model::AddDimensionWithVehicleCapacity "@CanIgnoreReturnValue\n  public";
%rename (addDimensionWithVehicleCapacity) Model::AddDimensionWithVehicleCapacity;
%javamethodmodifiers Model::AddDimensionWithVehicleTransitAndCapacity "@CanIgnoreReturnValue\n  public";
%rename (addDimensionWithVehicleTransitAndCapacity) Model::AddDimensionWithVehicleTransitAndCapacity;
%javamethodmodifiers Model::AddDimensionWithVehicleTransits "@CanIgnoreReturnValue\n  public";
%rename (addDimensionWithVehicleTransits) Model::AddDimensionWithVehicleTransits;

%rename (addDisjunction) Model::AddDisjunction;
%extend Model {
  /// Adds a disjunction constraint on the indices.
  ///
  ///
  /// Exactly 'max_cardinality' of the indices are active.
  /// 
  /// If a penalty is given, at most 'max_cardinality' of the indices can be
  /// active, and if less are active, 'penalty' is payed per inactive index
  /// if the penalty cost is set to `PENALIZE_PER_INACTIVE`. This is
  /// equivalent to adding the constraint:
  ///     p + Sum(i)active[i] == max_cardinality
  /// where p is an integer variable. If the penalty cost is set to
  /// `PENALIZE_ONCE`, then 'penalty' is payed once if there are less than
  /// `max_cardinality` of the indices active. This is equivalent to adding
  /// the constraint:
  ///     p == (Sum(i)active[i] != max_cardinality)
  /// where p is a boolean variable. The following cost is added to the cost
  /// function: p * penalty. @param[in] penalty must be positive to make the
  /// disjunction optional; a negative penalty will force 'max_cardinality'
  /// indices of the disjunction to be performed, and therefore p == 0.
  /// Note: passing a vector with a single index will model an optional
  ///       index
  /// with a penalty cost if it is not visited. @warning Start and end
  /// indices of any vehicle cannot be part of a disjunction.
  DisjunctionIndex AddDisjunction(
      const std::vector<int64_t>& indices,
      int64_t penalty = operations_research::routing::Model::kNoPenalty,
      int64_t max_cardinality = 1,
      operations_research::routing::Model::PenaltyCostBehavior
          penalty_cost_behavior = operations_research::routing::Model::
              PenaltyCostBehavior::PENALIZE_ONCE) {
    return $self->AddDisjunction(
        absl::Span<const int64_t>(indices), penalty, max_cardinality,
        penalty_cost_behavior);
  }
}
%rename (addHardTypeIncompatibility) Model::AddHardTypeIncompatibility;
%rename (addIntervalToAssignment) Model::AddIntervalToAssignment;
%rename (addLocalSearchFilter) Model::AddLocalSearchFilter;
%rename (addLocalSearchOperator) Model::AddLocalSearchOperator;
%rename (addPickupAndDelivery) Model::AddPickupAndDelivery;
%rename (addPickupAndDeliverySets) Model::AddPickupAndDeliverySets;
%rename (addRequiredTypeAlternativesWhenAddingType) Model::AddRequiredTypeAlternativesWhenAddingType;
%rename (addRequiredTypeAlternativesWhenRemovingType) Model::AddRequiredTypeAlternativesWhenRemovingType;
%rename (addRouteConstraint) Model::AddRouteConstraint;
%extend Model {
  /// Adds a custom route constraint based on a route evaluator. The evaluator
  /// receives the route of a vehicle as an array of indices, start and end
  /// included (an unused vehicle gets [start, end]). It returns an empty
  /// OptionalLong if the route is infeasible; otherwise its value, which must
  /// be non-negative, is added to the cost of the solution. The evaluator must
  /// always return the same value for a given route.
  void AddRouteConstraint(
      std::function<std::optional<int64_t>(const std::vector<int64_t>&)>
          route_evaluator,
      bool costs_are_homogeneous_across_vehicles = false) {
    $self->AddRouteConstraint(
        [route_evaluator = std::move(route_evaluator)](
            absl::Span<const int64_t> route) -> std::optional<int64_t> {
          return route_evaluator(
              std::vector<int64_t>(route.begin(), route.end()));
        },
        costs_are_homogeneous_across_vehicles);
  }
}
%rename (addSearchMonitor) Model::AddSearchMonitor;
%rename (addSoftSameVehicleConstraint) Model::AddSoftSameVehicleConstraint;
%rename (addTemporalTypeIncompatibility) Model::AddTemporalTypeIncompatibility;
%rename (addToAssignment) Model::AddToAssignment;
%rename (addVariableMaximizedByFinalizer) Model::AddVariableMaximizedByFinalizer;
%rename (addVariableMinimizedByFinalizer) Model::AddVariableMinimizedByFinalizer;
%rename (addVariableTargetToFinalizer) Model::AddVariableTargetToFinalizer;
%rename (applyLocks) Model::ApplyLocks;
%rename (applyLocksToAllVehicles) Model::ApplyLocksToAllVehicles;
%rename (arcIsMoreConstrainedThanArc) Model::ArcIsMoreConstrainedThanArc;
%rename (assignmentToRoutes) Model::AssignmentToRoutes;
%rename (checkLimit) Model::CheckLimit;
%rename (closeModel) Model::CloseModel;
%rename (closeModelWithParameters) Model::CloseModelWithParameters;
%rename (compactAndCheckAssignment) Model::CompactAndCheckAssignment;
%rename (compactAssignment) Model::CompactAssignment;
%rename (computeLowerBound) Model::ComputeLowerBound;
%rename (costVar) Model::CostVar;
%rename (costsAreHomogeneousAcrossVehicles) Model::CostsAreHomogeneousAcrossVehicles;
%rename (debugOutputAssignment) Model::DebugOutputAssignment;
%rename (end) Model::End;
%rename (getAmortizedLinearCostFactorOfVehicles) Model::GetAmortizedLinearCostFactorOfVehicles;
%rename (getAmortizedQuadraticCostFactorOfVehicles) Model::GetAmortizedQuadraticCostFactorOfVehicles;
%rename (getArcCostForClass) Model::GetArcCostForClass;
%rename (getArcCostForFirstSolution) Model::GetArcCostForFirstSolution;
%rename (getArcCostForVehicle) Model::GetArcCostForVehicle;
%rename (getCostClassIndexOfVehicle) Model::GetCostClassIndexOfVehicle;
%rename (getCostClassesCount) Model::GetCostClassesCount;
%rename (getDepot) Model::GetDepot;
%rename (getDimensionOrDie) Model::GetDimensionOrDie;
%rename (getDisjunctionIndices) Model::GetDisjunctionIndices;
%extend Model {  // Overload, same as for Model::AddDisjunction.
  std::vector<DisjunctionIndex> GetDisjunctionIndices(int64_t index) const {
    absl::Span<const operations_research::routing::DisjunctionIndex> indices =
        $self->GetDisjunctionIndices(index);
    return std::vector<operations_research::routing::DisjunctionIndex>(
        indices.begin(), indices.end());
  }
}
%rename (getDisjunctionMaxCardinality) Model::GetDisjunctionMaxCardinality;
%rename (getDisjunctionMinCardinality) Model::GetDisjunctionMinCardinality;
%rename (getDisjunctionSoftMaxCardinality) Model::GetDisjunctionSoftMaxCardinality;
%rename (getDisjunctionSoftMaxPenalty) Model::GetDisjunctionSoftMaxPenalty;
%rename (getDisjunctionSoftMaxPenaltyCostBehavior) Model::GetDisjunctionSoftMaxPenaltyCostBehavior;
%rename (getDisjunctionSoftMinCardinality) Model::GetDisjunctionSoftMinCardinality;
%rename (getDisjunctionSoftMinPenalty) Model::GetDisjunctionSoftMinPenalty;
%rename (getDisjunctionSoftMinPenaltyCostBehavior) Model::GetDisjunctionSoftMinPenaltyCostBehavior;
%rename (getDisjunctionPenalty) Model::GetDisjunctionPenalty;
%rename (getFixedCostOfVehicle) Model::GetFixedCostOfVehicle;
%rename (getHomogeneousCost) Model::GetHomogeneousCost;
%rename (getMutableDimension) Model::GetMutableDimension;
%rename (getNonZeroCostClassesCount) Model::GetNonZeroCostClassesCount;
%rename (getNumOfSingletonNodes) Model::GetNumOfSingletonNodes;
%rename (getNumberOfDecisionsInFirstSolution) Model::GetNumberOfDecisionsInFirstSolution;
%rename (getNumberOfDisjunctions) Model::GetNumberOfDisjunctions;
%rename (getNumberOfRejectsInFirstSolution) Model::GetNumberOfRejectsInFirstSolution;
%rename (getNumberOfVisitTypes) Model::GetNumberOfVisitTypes;
%rename (getPickupAndDeliveryPolicyOfVehicle) Model::GetPickupAndDeliveryPolicyOfVehicle;
%rename (getPrimaryConstrainedDimension) Model::GetPrimaryConstrainedDimension;
%rename (getSameVehicleIndicesOfIndex) Model::GetSameVehicleIndicesOfIndex;
%rename (getTemporalTypeIncompatibilitiesOfType) Model::GetTemporalTypeIncompatibilitiesOfType;
%rename (getVehicleClassIndexOfVehicle) Model::GetVehicleClassIndexOfVehicle;
%rename (getVehicleClassesCount) Model::GetVehicleClassesCount;
%rename (getVisitType) Model::GetVisitType;
%rename (hasDimension) Model::HasDimension;
%rename (hasHardTypeIncompatibilities) Model::HasHardTypeIncompatibilities;
%rename (hasSameVehicleTypeRequirements) Model::HasSameVehicleTypeRequirements;
%rename (hasTemporalTypeIncompatibilities) Model::HasTemporalTypeIncompatibilities;
%rename (hasTemporalTypeRequirements) Model::HasTemporalTypeRequirements;
%rename (hasVehicleWithCostClassIndex) Model::HasVehicleWithCostClassIndex;
%rename (ignoreDisjunctionsAlreadyForcedToZero) Model::IgnoreDisjunctionsAlreadyForcedToZero;
%rename (isEnd) Model::IsEnd;
%rename (isMatchingModel) Model::IsMatchingModel;
%rename (isStart) Model::IsStart;
%rename (isVehicleAllowedForIndex) Model::IsVehicleAllowedForIndex;
%rename (isVehicleUsed) Model::IsVehicleUsed;
%rename (makeDisjunction) Model::MakeDisjunction;
%extend Model {  // Overload, same as for Model::AddDisjunction.
  DisjunctionIndex MakeDisjunction(const std::vector<int64_t>& indices) {
    return $self->MakeDisjunction(absl::Span<const int64_t>(indices));
  }
}
%rename (makeGuidedSlackFinalizer) Model::MakeGuidedSlackFinalizer;
%rename (makeSelfDependentDimensionFinalizer) Model::MakeSelfDependentDimensionFinalizer;
%rename (mutablePreAssignment) Model::MutablePreAssignment;
%rename (next) Model::Next;
%rename (nextVar) Model::NextVar;
%rename (nexts) Model::Nexts;
%rename (preAssignment) Model::PreAssignment;
%rename (readAssignment) Model::ReadAssignment;
%rename (readAssignmentFromRoutes) Model::ReadAssignmentFromRoutes;

%rename (registerUnaryTransitVector) Model::RegisterUnaryTransitVector;
%rename (registerUnaryTransitCallback) Model::RegisterUnaryTransitCallback;

%rename (registerTransitMatrix) Model::RegisterTransitMatrix;
%rename (registerTransitCallback) Model::RegisterTransitCallback;

%rename (restoreAssignment) Model::RestoreAssignment;
%rename (routesToAssignment) Model::RoutesToAssignment;
%rename (setAllowedVehiclesForIndex) Model::SetAllowedVehiclesForIndex(const std::vector<int>&, int64_t);
%extend Model {
  void SetAllowedVehiclesForIndex(const std::vector<int>& vehicles,
                                  int64_t index) {
    $self->SetAllowedVehiclesForIndex(absl::Span<const int>(vehicles), index);
  }
}
%rename (setAmortizedCostFactorsOfAllVehicles) Model::SetAmortizedCostFactorsOfAllVehicles;
%rename (setAmortizedCostFactorsOfVehicle) Model::SetAmortizedCostFactorsOfVehicle;
%rename (setArcCostEvaluatorOfAllVehicles) Model::SetArcCostEvaluatorOfAllVehicles;
%rename (setArcCostEvaluatorOfVehicle) Model::SetArcCostEvaluatorOfVehicle;
%rename (setAssignmentFromOtherModelAssignment) Model::SetAssignmentFromOtherModelAssignment;
%rename (setDisjunctionHardMaximum) Model::SetDisjunctionHardMaximum;
%rename (setDisjunctionHardMinimum) Model::SetDisjunctionHardMinimum;
%rename (setDisjunctionSoftMaximum) Model::SetDisjunctionSoftMaximum;
%rename (setDisjunctionSoftMinimum) Model::SetDisjunctionSoftMinimum;
%rename (setFirstSolutionEvaluator) Model::SetFirstSolutionEvaluator;
%rename (setFixedCostOfAllVehicles) Model::SetFixedCostOfAllVehicles;
%rename (setFixedCostOfVehicle) Model::SetFixedCostOfVehicle;
%rename (setPickupAndDeliveryPolicyOfAllVehicles) Model::SetPickupAndDeliveryPolicyOfAllVehicles;
%rename (setPickupAndDeliveryPolicyOfVehicle) Model::SetPickupAndDeliveryPolicyOfVehicle;
%rename (setPrimaryConstrainedDimension) Model::SetPrimaryConstrainedDimension;
%rename (setVisitType) Model::SetVisitType;
%rename (size) Model::Size;
%rename (solve) Model::Solve;
%rename (solveFromAssignmentWithParameters) Model::SolveFromAssignmentWithParameters;
%rename (solveWithParameters) Model::SolveWithParameters;
%rename (start) Model::Start;
%rename (status) Model::status;
%rename (unperformedPenalty) Model::UnperformedPenalty;
%rename (unperformedPenaltyOrValue) Model::UnperformedPenaltyOrValue;
%rename (vehicleVar) Model::VehicleVar;
%rename (vehicleVars) Model::VehicleVars;
%rename (writeAssignment) Model::WriteAssignment;
%unignore Model::nodes;
%unignore Model::solver;
%unignore Model::vehicles;
// Model nested enum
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
%typemap(javaimports) ModelVisitor %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.BaseObject;
%}

// RoutingDimension
%unignore Dimension;
// Map transit callback to Java @FunctionalInterface types.
// This replaces the RoutingTransitCallback[1-2] in the Java proxy class
%typemap(javaimports) Dimension %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.IntVar;
import com.google.ortools.constraintsolver.IntervalVar;
import com.google.ortools.constraintsolver.LocalSearchOperator;
// Used to wrap std::function<int64_t(int, int)>
// note: Java does not provide it, so we provide it.
import com.google.ortools.constraintsolver.IntIntToLongFunction;
// Used to wrap std::function<int64_t(int64_t from_index, int64_t to_index)> group_delay
// see https://docs.oracle.com/javase/8/docs/api/java/util/function/LongBinaryOperator.html
import java.util.function.LongBinaryOperator;
%}
%ignore Dimension::GetBreakDistanceDurationOfVehicle;
%rename (addNodePrecedence) Dimension::AddNodePrecedence;
%rename (cumulVar) Dimension::CumulVar;
%rename (fixedTransitVar) Dimension::FixedTransitVar;
%rename (getBreakIntervalsOfVehicle) Dimension::GetBreakIntervalsOfVehicle;
%rename (getBreakIntervalsOrderingOfVehicle) Dimension::GetBreakIntervalsOrderingOfVehicle;
%rename (getCumulVarSoftLowerBound) Dimension::GetCumulVarSoftLowerBound;
%rename (getCumulVarSoftLowerBoundCoefficient) Dimension::GetCumulVarSoftLowerBoundCoefficient;
%rename (getCumulVarSoftUpperBound) Dimension::GetCumulVarSoftUpperBound;
%rename (getCumulVarSoftUpperBoundCoefficient) Dimension::GetCumulVarSoftUpperBoundCoefficient;
%rename (getGlobalSpanCostCoefficient) Dimension::global_span_cost_coefficient;
%rename (getLocalOptimizerOffsetForVehicle) Dimension::GetLocalOptimizerOffsetForVehicle;
%rename (setSoftSpanUpperBoundForVehicle) Dimension::SetSoftSpanUpperBoundForVehicle;
%rename (hasSoftSpanUpperBounds) Dimension::HasSoftSpanUpperBounds;
%rename (getSoftSpanUpperBoundForVehicle) Dimension::GetSoftSpanUpperBoundForVehicle;
%rename (setQuadraticCostSoftSpanUpperBoundForVehicle) Dimension::SetQuadraticCostSoftSpanUpperBoundForVehicle;
%rename (hasQuadraticCostSoftSpanUpperBounds) Dimension::HasQuadraticCostSoftSpanUpperBounds;
%rename (getQuadraticCostSoftSpanUpperBoundForVehicle) Dimension::GetQuadraticCostSoftSpanUpperBoundForVehicle;
%rename (getGroupDelay) Dimension::GetGroupDelay;
%rename (getNodeVisitTransitsOfVehicle) Dimension::GetNodeVisitTransitsOfVehicle;
%rename (getSpanCostCoefficientForVehicle) Dimension::GetSpanCostCoefficientForVehicle;
%rename (getSpanUpperBoundForVehicle) Dimension::GetSpanUpperBoundForVehicle;
%rename (getTransitValue) Dimension::GetTransitValue;
%rename (getTransitValueFromClass) Dimension::GetTransitValueFromClass;
%rename (hasCumulVarSoftLowerBound) Dimension::HasCumulVarSoftLowerBound;
%rename (hasCumulVarSoftUpperBound) Dimension::HasCumulVarSoftUpperBound;
%rename (hasPickupToDeliveryLimits) Dimension::HasPickupToDeliveryLimits;
%rename (setBreakDistanceDurationOfVehicle) Dimension::SetBreakDistanceDurationOfVehicle;
%rename (setBreakIntervalsOfVehicle) Dimension::SetBreakIntervalsOfVehicle;
%rename (setBreakIntervalsOrderingOfVehicle) Dimension::SetBreakIntervalsOrderingOfVehicle;
%rename (setCumulVarSoftLowerBound) Dimension::SetCumulVarSoftLowerBound;
%rename (setCumulVarSoftUpperBound) Dimension::SetCumulVarSoftUpperBound;
%rename (setGlobalSpanCostCoefficient) Dimension::SetGlobalSpanCostCoefficient;
%rename (setPickupToDeliveryLimitFunctionForPair) Dimension::SetPickupToDeliveryLimitFunctionForPair;
%rename (setSpanCostCoefficientForAllVehicles) Dimension::SetSpanCostCoefficientForAllVehicles;
%rename (setSpanCostCoefficientForVehicle) Dimension::SetSpanCostCoefficientForVehicle;
%rename (setSpanUpperBoundForVehicle) Dimension::SetSpanUpperBoundForVehicle;
%rename (shortestTransitionSlack) Dimension::ShortestTransitionSlack;
%rename (slackVar) Dimension::SlackVar;
%rename (transitVar) Dimension::TransitVar;
%rename (vehicleHasBreakIntervals) Dimension::VehicleHasBreakIntervals;
%unignore Dimension::cumuls;
%unignore Dimension::slacks;
%unignore Dimension::transits;
// Dimension nested enum
%unignore Dimension::BreakIntervalsOrdering;
%unignore Dimension::kUnordered;
%unignore Dimension::kOrdered;

// RoutingFilteredDecisionBuilder
%unignore RoutingFilteredDecisionBuilder;
%rename (getEndChainStart) RoutingFilteredDecisionBuilder::GetEndChainStart;
%rename (getStartChainEnd) RoutingFilteredDecisionBuilder::GetStartChainEnd;
%rename (initializeRoutes) RoutingFilteredDecisionBuilder::InitializeRoutes;
%rename (makeDisjunctionNodesUnperformed) RoutingFilteredDecisionBuilder::MakeDisjunctionNodesUnperformed;
%rename (makeUnassignedNodesUnperformed) RoutingFilteredDecisionBuilder::MakeUnassignedNodesUnperformed;

// TypeRegulationsChecker
%unignore TypeRegulationsChecker;
%ignore TypeRegulationsChecker::CheckVehicle;

%typemap(javaimports) TypeRegulationsConstraint %{
// Types from ConstraintSolver
import com.google.ortools.constraintsolver.Constraint;
%}

// SimpleBoundCosts
%unignore BoundCost;
%unignore BoundCost::BoundCost;
%unignore BoundCost::bound;
%unignore BoundCost::cost;

%unignore SimpleBoundCosts;
%rename (getBoundCost) SimpleBoundCosts::bound_cost;
%rename (getSize) SimpleBoundCosts::Size;

}  // namespace operations_research::routing

// Generic rename rules.
%rename (buildSolution) *::BuildSolution;

%include "ortools/routing/routing.h"
%unignoreall
