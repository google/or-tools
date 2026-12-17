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

using System;
using System.Linq;
using System.Runtime.CompilerServices;
using Xunit;
using Google.OrTools.ConstraintSolver;
using Google.OrTools.Routing;
using Google.OrTools.Util;
using Google.Protobuf.WellKnownTypes;

namespace Google.OrTools.Tests {
  public class RoutingModelTest {
    private sealed class ConstantRouteConstraintCallback : RouteConstraintCallback {
      private readonly long value_;

      public ConstantRouteConstraintCallback(long value) {
        value_ = value;
      }

      public override RouteConstraintResult Evaluate(long[] route) {
        return new RouteConstraintResult { is_satisfied = true, cost = value_ };
      }
    }

    private sealed class CountingSearchMonitor : SearchMonitor {
      public int EnterCount { get; private set; }

      public CountingSearchMonitor(Solver solver) : base(solver) {}

      public override void EnterSearch() {
        EnterCount++;
      }
    }

    private sealed class AcceptAllFilter : IntVarLocalSearchFilter {
      public AcceptAllFilter(IntVar[] vars) : base(vars) {}

      protected override void OnSynchronize(Assignment delta) {}

      public override bool Accept(Assignment delta, Assignment deltadelta, long objective_min,
                                  long objective_max) {
        return true;
      }
    }

    private sealed class NoOpLocalSearchOperator : IntVarLocalSearchOperator {
      public NoOpLocalSearchOperator(IntVar[] vars) : base(vars) {}

      protected override bool MakeOneNeighbor() {
        return false;
      }
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void SimpleLambdaCallback(bool callGC) {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      int transitCallbackIndex = routing.RegisterTransitCallback((long fromIndex, long toIndex) => {
        // Convert from routing variable Index to
        // distance matrix NodeIndex.
        var fromNode = manager.IndexToNode(fromIndex);
        var toNode = manager.IndexToNode(toIndex);
        return Math.Abs(toNode - fromNode);
      });
      // Define cost of each arc.
      routing.SetArcCostEvaluatorOfAllVehicles(transitCallbackIndex);
      if (callGC) {
        GC.Collect();
      }
      // Setting first solution heuristic.
      RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
      searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
      Assignment solution = routing.SolveWithParameters(searchParameters);
      // 0 --(+1)-> 1 --(+1)-> 2 --(+1)-> 3 --(+1)-> 4 --(+4)-> 0 := +8
      Assert.Equal(8, solution.ObjectiveValue());
    }

    [Fact]
    public void TestTransitMatrix() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      long[][] matrix = new long[][] {
        new long[] { 1, 1, 1, 1, 1 }, new long[] { 1, 1, 1, 1, 1 }, new long[] { 1, 1, 1, 1, 1 },
        new long[] { 1, 1, 1, 1, 1 }, new long[] { 1, 1, 1, 1, 1 },
      };
      int transitCallbackIndex = routing.RegisterTransitMatrix(matrix);
      // Define cost of each arc.
      routing.SetArcCostEvaluatorOfAllVehicles(transitCallbackIndex);
      // Setting first solution heuristic.
      RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
      searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
      Assignment solution = routing.SolveWithParameters(searchParameters);
      // 0 --(+1)-> 1 --(+1)-> 2 --(+1)-> 3 --(+1)-> 4 --(+1)-> 0 := +5
      Assert.Equal(5, solution.ObjectiveValue());
    }

    [Fact]
    public void TestTransitCallback() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      int transitCallbackIndex = routing.RegisterTransitCallback((long fromIndex, long toIndex) => {
        // Convert from routing variable Index to
        // distance matrix NodeIndex.
        var fromNode = manager.IndexToNode(fromIndex);
        var toNode = manager.IndexToNode(toIndex);
        return Math.Abs(toNode - fromNode);
      });
      // Define cost of each arc.
      routing.SetArcCostEvaluatorOfAllVehicles(transitCallbackIndex);
      // Setting first solution heuristic.
      RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
      searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
      Assignment solution = routing.SolveWithParameters(searchParameters);
      Assert.Equal(8, solution.ObjectiveValue());
    }

    [Fact]
    public void TestMatrixDimension() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      long[][] matrix = new long[][] {
        new long[] { 1, 1, 1, 1, 1 }, new long[] { 1, 1, 1, 1, 1 }, new long[] { 1, 1, 1, 1, 1 },
        new long[] { 1, 1, 1, 1, 1 }, new long[] { 1, 1, 1, 1, 1 },
      };
      IntBoolPair result =
          routing.AddMatrixDimension(matrix,
                                     /*capacity=*/10,
                                     /*fix_start_cumul_to_zero=*/true, "Dimension");
      // Define cost of each arc.
      routing.SetArcCostEvaluatorOfAllVehicles(result.first);
      // Setting first solution heuristic.
      RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
      searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
      Assignment solution = routing.SolveWithParameters(searchParameters);
      // 0 --(+1)-> 1 --(+1)-> 2 --(+1)-> 3 --(+1)-> 4 --(+1)-> 0 := +5
      Assert.Equal(5, solution.ObjectiveValue());
    }

    [Fact]
    public void TestUnaryTransitVector() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      long[] vector = { 1, 1, 1, 1, 1 };
      int transitCallbackIndex = routing.RegisterUnaryTransitVector(vector);
      // Define cost of each arc.
      routing.SetArcCostEvaluatorOfAllVehicles(transitCallbackIndex);
      // Setting first solution heuristic.
      RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
      searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
      Assignment solution = routing.SolveWithParameters(searchParameters);
      // 0 --(+1)-> 1 --(+1)-> 2 --(+1)-> 3 --(+1)-> 4 --(+1)-> 0 := +5
      Assert.Equal(5, solution.ObjectiveValue());
    }

    [Fact]
    public void TestUnaryTransitCallback() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      int transitCallbackIndex = routing.RegisterUnaryTransitCallback((long fromIndex) => {
        // Convert from routing variable Index to
        // distance matrix NodeIndex.
        var fromNode = manager.IndexToNode(fromIndex);
        return fromNode + 1;
      });
      // Define cost of each arc.
      routing.SetArcCostEvaluatorOfAllVehicles(transitCallbackIndex);
      // Setting first solution heuristic.
      RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
      searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
      Assignment solution = routing.SolveWithParameters(searchParameters);
      // 0 --(+1)-> 1 --(+2)-> 2 --(+3)-> 3 --(+4)-> 4 --(+5)-> 0 := +15
      Assert.Equal(15, solution.ObjectiveValue());
    }

    [Fact]
    public void TestVectorDimension() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      long[] vector = new long[] { 1, 1, 1, 1, 1 };
      IntBoolPair result =
          routing.AddVectorDimension(vector,
                                     /*capacity=*/10,
                                     /*fix_start_cumul_to_zero=*/true, "Dimension");
      // Define cost of each arc.
      routing.SetArcCostEvaluatorOfAllVehicles(result.first);
      // Setting first solution heuristic.
      RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
      searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
      Assignment solution = routing.SolveWithParameters(searchParameters);
      // 0 --(+1)-> 1 --(+1)-> 2 --(+1)-> 3 --(+1)-> 4 --(+1)-> 0 := +5
      Assert.Equal(5, solution.ObjectiveValue());
    }

    [Fact]
    public void TestAddRouteConstraint() {
      long SolveObjective(bool addRouteConstraint) {
        IndexManager manager = new IndexManager(5 /*locations*/, 1 /*vehicle*/, 0 /*depot*/);
        Assert.NotNull(manager);
        Model routing = new Model(manager);
        Assert.NotNull(routing);

        int transitCallbackIndex =
            routing.RegisterTransitCallback((long fromIndex, long toIndex) => {
              var fromNode = manager.IndexToNode(fromIndex);
              var toNode = manager.IndexToNode(toIndex);
              return Math.Abs(toNode - fromNode);
            });
        routing.SetArcCostEvaluatorOfAllVehicles(transitCallbackIndex);

        if (addRouteConstraint) {
          routing.AddRouteConstraint(new ConstantRouteConstraintCallback(10),
                                     /*costs_are_homogeneous_across_vehicles=*/true);
          Assert.Equal(10, routing.GetRouteCost(new long[] { 0, 2, 4, 0 }));
        }

        RoutingSearchParameters searchParameters = RoutingGlobals.DefaultRoutingSearchParameters();
        searchParameters.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.PathCheapestArc;
        Assignment solution = routing.SolveWithParameters(searchParameters);
        return solution.ObjectiveValue();
      }

      long baselineObjective = SolveObjective(addRouteConstraint: false);
      long constrainedObjective = SolveObjective(addRouteConstraint: true);

      Assert.Equal(8, baselineObjective);
      Assert.Equal(18, constrainedObjective);
    }

    [Fact]
    public void TestAllowedVehicles() {
      IndexManager manager = new IndexManager(2, 2, 0);
      Assert.NotNull(manager);
      Model model = new Model(manager);
      Assert.NotNull(model);

      // out of range vehicle index is rejected.
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetAllowedVehiclesForIndex(new int[] { 13 }, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetAllowedVehiclesForIndex(new int[] { -1 }, 1));

      // only allow second vehicle for node 1.
      model.SetAllowedVehiclesForIndex(new int[] { 1 }, 1);
      Assert.False(model.IsVehicleAllowedForIndex(0, 1));
      Assert.True(model.IsVehicleAllowedForIndex(1, 1));

      // empty array means any vehicles are allowed.
      model.SetAllowedVehiclesForIndex(new int[] {}, 1);
      Assert.True(model.IsVehicleAllowedForIndex(0, 1));
      Assert.True(model.IsVehicleAllowedForIndex(1, 1));
      Assert.True(model.IsVehicleAllowedForIndex(42, 1));

      // only allow first vehicle for node 1.
      model.SetAllowedVehiclesForIndex(new int[] { 0 }, 1);
      Assert.True(model.IsVehicleAllowedForIndex(0, 1));
      Assert.False(model.IsVehicleAllowedForIndex(1, 1));
      Assert.False(model.IsVehicleAllowedForIndex(2, 1));

      Assignment solution = model.Solve(null);
      Assert.NotNull(solution);
      Assert.Equal(1, solution.Value(model.NextVar(model.Start(0))));
      Assert.Equal(2, model.GetVehicleClassesCount());
    }

    private static LongLongToLong CreateManhattanCostCallback(IndexManager manager) {
      int[,] coords = { { 0, 0 }, { -1, 0 }, { -1, 2 }, { 2, 1 }, { 1, 0 } };
      return (long fromIndex, long toIndex) => {
        int fromNode = manager.IndexToNode(fromIndex);
        int toNode = manager.IndexToNode(toIndex);
        return Math.Abs(coords[fromNode, 0] - coords[toNode, 0]) +
               Math.Abs(coords[fromNode, 1] - coords[toNode, 1]);
      };
    }

    [Fact]
    public void TestConstantsAndEnums() {
      Assert.True(Model.kNoPenalty < 0);
      Assert.True(Model.kNoDisjunction < 0);
      Assert.True(Model.kNoDimension < 0);

      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int posEval = model.RegisterTransitCallback(CreateManhattanCostCallback(manager),
                                                  Model.kTransitEvaluatorSignPositiveOrZero);
      int negEval = model.RegisterUnaryTransitCallback((long idx) => -1L,
                                                       Model.kTransitEvaluatorSignNegativeOrZero);
      int unkEval = model.RegisterTransitCallback((long from, long to) => 1L,
                                                  Model.kTransitEvaluatorSignUnknown);
      Assert.True(posEval >= 0);
      Assert.True(negEval >= 0);
      Assert.True(unkEval >= 0);
      model.SetArcCostEvaluatorOfAllVehicles(posEval);
      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.Equal(10, solution.ObjectiveValue());
    }

    [Fact]
    public void TestCancelSearch() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      int solutionCount = 0;
      model.AddAtSolutionCallback(() => {
        solutionCount++;
        model.CancelSearch();
      });

      RoutingSearchParameters parameters = RoutingGlobals.DefaultRoutingSearchParameters();
      parameters.LocalSearchMetaheuristic = LocalSearchMetaheuristic.Types.Value.GuidedLocalSearch;
      parameters.TimeLimit = new Duration { Seconds = 30 };
      Assignment solution = model.SolveWithParameters(parameters);
      Assert.NotNull(solution);
      Assert.Equal(1, solutionCount);
    }

    [Fact]
    public void TestVehicleUsedWhenEmpty() {
      IndexManager manager = new IndexManager(3, 2, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback((long from, long to) => 5);
      model.SetArcCostEvaluatorOfAllVehicles(cost);
      // Force all customer nodes onto vehicle 1 so vehicle 0 stays empty.
      model.SetAllowedVehiclesForIndex(new int[] { 1 }, 1);
      model.SetAllowedVehiclesForIndex(new int[] { 1 }, 2);

      Assert.False(model.IsVehicleUsedWhenEmpty(0));
      Assert.False(model.IsVehicleUsedWhenEmpty(1));
      model.SetVehicleUsedWhenEmpty(true, 0);
      Assert.True(model.IsVehicleUsedWhenEmpty(0));
      Assert.False(model.IsVehicleUsedWhenEmpty(1));
      Assert.NotNull(model.VehicleRouteConsideredVar(0));
      model.AddToAssignment(model.VehicleRouteConsideredVar(0));
      model.AddToAssignment(model.VehicleRouteConsideredVar(1));

      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.False(model.IsVehicleUsed(solution, 0));
      Assert.True(model.IsVehicleUsed(solution, 1));
      Assert.Equal(1, solution.Value(model.VehicleRouteConsideredVar(0)));
      Assert.Equal(1, solution.Value(model.VehicleRouteConsideredVar(1)));
    }

    [Fact]
    public void TestParametersAndIteratedLocalSearch() {
      RoutingSearchParameters defaultParams = RoutingGlobals.DefaultRoutingSearchParameters();
      Assert.Empty(RoutingGlobals.FindErrorsInRoutingSearchParameters(defaultParams));

      RoutingSearchParameters invalidParams = RoutingGlobals.DefaultRoutingSearchParameters();
      invalidParams.SolutionLimit = -1;
      Assert.NotEmpty(RoutingGlobals.FindErrorsInRoutingSearchParameters(invalidParams));

      IteratedLocalSearchParameters recommendedIls =
          RoutingGlobals.RecommendedIteratedLocalSearchParameters();
      Assert.NotNull(recommendedIls);
      Assert.Empty(RoutingGlobals.FindErrorsInIteratedLocalSearchParameters(recommendedIls));

      IteratedLocalSearchParameters emptyIls = new IteratedLocalSearchParameters();
      Assert.NotEmpty(RoutingGlobals.FindErrorsInIteratedLocalSearchParameters(emptyIls));

      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      RoutingSearchParameters ilsSearchParams = RoutingGlobals.DefaultRoutingSearchParameters();
      ilsSearchParams.IteratedLocalSearchParameters = recommendedIls;
      ilsSearchParams.SolutionLimit = 5;
      ilsSearchParams.TimeLimit = new Duration { Seconds = 5 };
      Assignment solution = model.SolveWithIteratedLocalSearch(ilsSearchParams);
      Assert.NotNull(solution);
      Assert.Equal(10, solution.ObjectiveValue());
    }

    [Fact]
    public void TestCallbacksHintsAndFinalizers() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);
      Assert.True(model.AddDimension(cost, 100, 100, false, "time"));
      Dimension timeDim = model.GetMutableDimension("time");

      int enterCount = 0;
      int resetCount = 0;
      model.AddEnterSearchCallback(() => { enterCount++; });
      model.AddRestoreDimensionValuesResetCallback(() => { resetCount++; });

      model.AddWeightedVariableMinimizedByFinalizer(timeDim.CumulVar(model.End(0)), 2);
      model.AddWeightedVariableMaximizedByFinalizer(timeDim.CumulVar(model.Start(0)), 1);
      model.AddWeightedVariableTargetToFinalizer(timeDim.CumulVar(1), 5, 3);

      Assert.Null(model.GetFirstSolutionHint());
      Assignment firstSolution = model.Solve();
      Assert.NotNull(firstSolution);
      Assert.True(enterCount >= 1);

      model.SetFirstSolutionHint(firstSolution);
      Assert.NotNull(model.GetFirstSolutionHint());
      RoutingSearchParameters hintParams = RoutingGlobals.DefaultRoutingSearchParameters();
      hintParams.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.LocalCheapestInsertion;
      Assignment hintedSolution = model.SolveWithParameters(hintParams);
      Assert.NotNull(hintedSolution);
      Assert.Equal(10, hintedSolution.ObjectiveValue());
      Assert.True(resetCount >= 0);
    }

    [Fact]
    public void TestVehicleLimitsClassesAndMetadata() {
      IndexManager manager = new IndexManager(5, 3, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      model.SetMaximumNumberOfActiveVehicles(2);
      Assert.Equal(2, model.GetMaximumNumberOfActiveVehicles());

      for (int v = 0; v < 3; ++v) {
        Assert.Equal(v, model.VehicleIndex(model.Start(v)));
        Assert.Equal(v, model.VehicleIndex(model.End(v)));
      }
      Assert.Equal(-1, model.VehicleIndex(1));

      PathsMetadata fromManager = new PathsMetadata(manager);
      PathsMetadata fromModel = model.GetPathsMetadata();
      Assert.Equal(3, fromManager.NumPaths());
      Assert.Equal(3, fromModel.NumPaths());
      Assert.True(fromModel.IsStart(fromModel.Start(0)));
      Assert.True(fromModel.IsEnd(fromModel.End(0)));
      Assert.Equal(0, fromModel.GetPath(fromModel.Start(0)));
      Assert.Equal(fromManager.Starts(), fromModel.Starts());
      Assert.Equal(fromManager.Ends(), fromModel.Ends());
      Assert.Equal(fromManager.Paths(), fromModel.Paths());

      model.CloseModel();
      int vc = model.GetVehicleClassIndexOfVehicle(0);
      Assert.True(model.GetVehicleOfClass(vc) >= 0);
      int[] sameClass = model.GetVehiclesOfSameClass(model.Start(0));
      Assert.Equal(3, sameClass.Length);
      long[][] sameClassArcs = model.GetSameVehicleClassArcs(model.Start(0), 1);
      Assert.Equal(3, sameClassArcs.Length);
      foreach (long[] arc in sameClassArcs) {
        Assert.Equal(2, arc.Length);
        Assert.Equal(1, arc[1]);
      }

      Model.VehicleTypeContainer vtc = model.GetVehicleTypeContainer();
      Assert.NotNull(vtc);
      Assert.Equal(1, vtc.NumTypes());
      Assert.Equal(0, vtc.Type(0));
      Assert.Equal(3, vtc.GetTypeIndexOfVehicle().Length);
      Assert.Single(vtc.GetVehiclesPerVehicleClass());
      Assert.Equal(3, vtc.GetVehiclesPerVehicleClass()[0].Length);
    }

    [Fact]
    public void TestDimensionsAndOptimizers() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int binaryCost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      int unaryDemand = model.RegisterUnaryTransitVector(new long[] { 0, 1, 1, 1, 1 });
      model.SetArcCostEvaluatorOfAllVehicles(binaryCost);
      Assert.True(model.AddDimension(binaryCost, 100, 100, false, "time"));
      Assert.True(model.AddDimension(unaryDemand, 0, 10, true, "capacity"));

      Dimension timeDim = model.GetMutableDimension("time");
      timeDim.SetSpanCostCoefficientForAllVehicles(1);
      timeDim.SetCumulVarSoftUpperBound(1, 5, 2);

      Assert.True(model.HasDimension("time"));
      Assert.True(model.HasDimension("capacity"));
      Assert.False(model.HasDimension("missing"));
      string[] dimNames = model.GetAllDimensionNames();
      Assert.Equal(2, dimNames.Length);
      Assert.Contains("time", dimNames);
      Assert.Contains("capacity", dimNames);
      Assert.Equal(2, model.GetDimensions().Length);
      Assert.Single(model.GetDimensionsWithSoftOrSpanCosts());
      Assert.Equal("time", model.GetDimensionsWithSoftOrSpanCosts() [0].Name());
      Assert.Single(model.GetUnaryDimensions());
      Assert.Equal("capacity", model.GetUnaryDimensions() [0].Name());

      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.True(model.HasLocalCumulOptimizer(timeDim));
      Assert.False(model.HasGlobalCumulOptimizer(timeDim));
      Assert.Single(model.GetDimensionsWithLocalCumulOptimizers());
      Assert.Empty(model.GetDimensionsWithGlobalCumulOptimizers());

      Assignment packed =
          model.PackCumulsOfOptimizerDimensionsFromAssignment(solution, TimeSpan.FromSeconds(5));
      Assert.NotNull(packed);

      SubSolverStatistics stats = model.GetSubSolverStatistics();
      Assert.NotNull(stats);
      Assert.True(stats.NumGlopCallsInLpScheduling > 0);
    }

    [Fact]
    public void TestDisjunctionsPickupsDeliveriesAndSameVehicleActivity() {
      IndexManager manager = new IndexManager(6, 2, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      Assert.False(model.HasHardDisjunctions());
      int hardDisj = model.AddDisjunction(new long[] { 1, 2 });
      Assert.True(model.HasHardDisjunctions());
      Assert.Equal(new long[] { 1, 2 }, model.GetDisjunctionNodeIndices(hardDisj));

      long[][] perfectBinary = model.GetPerfectBinaryDisjunctions();
      Assert.Single(perfectBinary);
      Assert.Equal(new long[] { 1, 2 }, perfectBinary[0]);

      model.AddPickupAndDelivery(3, 4);
      Assert.True(model.IsPickup(3));
      Assert.False(model.IsDelivery(3));
      Assert.True(model.IsDelivery(4));
      Assert.False(model.IsPickup(4));

      Model.PickupDeliveryPosition pickupPos = model.GetPickupPosition(3);
      Assert.NotNull(pickupPos);
      Assert.Equal(0, pickupPos.PdPairIndex);
      Assert.Equal(0, pickupPos.AlternativeIndex);
      Assert.Null(model.GetPickupPosition(4));

      Model.PickupDeliveryPosition deliveryPos = model.GetDeliveryPosition(4);
      Assert.NotNull(deliveryPos);
      Assert.Equal(0, deliveryPos.PdPairIndex);
      Assert.Equal(0, deliveryPos.AlternativeIndex);
      Assert.Null(model.GetDeliveryPosition(3));

      Assert.Equal(4L, model.GetFirstMatchingPickupDeliverySibling(3, (long idx) => idx == 4));
      Assert.Null(model.GetFirstMatchingPickupDeliverySibling(3, (long idx) => idx == 5));

      model.AddSoftSameVehicleConstraint(new long[] { 3, 5 }, 100);
      Assert.Equal(1, model.GetNumberOfSoftSameVehicleConstraints());
      Assert.Equal(new long[] { 3, 5 }, model.GetSoftSameVehicleIndices(0));
      Assert.Equal(100, model.GetSoftSameVehicleCost(0));

      model.solver().Add(model.solver().MakeEquality(model.VehicleVar(3), model.VehicleVar(4)));
      int optDisj3 = model.AddDisjunction(new long[] { 3 }, 1000);
      int optDisj4 = model.AddDisjunction(new long[] { 4 }, 1000);
      Assert.True(optDisj3 >= 0 && optDisj4 >= 0);
      model.AddSameActivityGroup(new int[] { 3, 4 });

      model.CloseModel();
      int[] sameVeh = model.GetSameVehicleIndicesOfIndex(3);
      Assert.True(sameVeh.Length >= 2);

      Assert.True(model.GetSameActivityGroupsCount() > 0);
      Assert.Equal(model.Size(), model.GetSameActivityGroups().Length);
      int group3 = model.GetSameActivityGroupOfIndex(3);
      Assert.Equal(group3, model.GetSameActivityGroupOfIndex(4));
      Assert.Equal(model.GetSameActivityIndicesOfGroup(group3),
                   model.GetSameActivityIndicesOfIndex(3));
      Assert.Equal(2, model.GetSameActivityIndicesOfGroup(group3).Length);
    }

    [Fact]
    public void TestVisitTypesAndRegulations() {
      IndexManager manager = new IndexManager(6, 2, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      Assert.False(model.HasTypeRegulations());
      model.SetVisitType(1, 0, Model.TYPE_ADDED_TO_VEHICLE);
      model.SetVisitType(2, 1, Model.TYPE_ADDED_TO_VEHICLE);
      model.SetVisitType(3, 2, Model.ADDED_TYPE_REMOVED_FROM_VEHICLE);
      model.SetVisitType(4, 0, Model.TYPE_ADDED_TO_VEHICLE);
      model.SetVisitType(5, 1, Model.ADDED_TYPE_REMOVED_FROM_VEHICLE);
      model.AddPickupAndDelivery(4, 5);

      Assert.Equal(Model.TYPE_ADDED_TO_VEHICLE, model.GetVisitTypePolicy(1));
      Assert.Equal(Model.ADDED_TYPE_REMOVED_FROM_VEHICLE, model.GetVisitTypePolicy(3));

      model.AddHardTypeIncompatibility(0, 1);
      model.AddTemporalTypeIncompatibility(1, 2);
      model.AddSameVehicleRequiredTypeAlternatives(2, new int[] { 0 });
      model.AddRequiredTypeAlternativesWhenAddingType(1, new int[] { 0 });
      model.AddRequiredTypeAlternativesWhenRemovingType(2, new int[] { 0 });

      Assert.True(model.HasTypeRegulations());
      model.CloseModel();
      Assert.Equal(new int[] { 1 }, model.GetHardTypeIncompatibilitiesOfType(0));
      Assert.Equal(new int[] { 2 }, model.GetTemporalTypeIncompatibilitiesOfType(1));
      Assert.Equal(new int[][] { new int[] { 0 } },
                   model.GetSameVehicleRequiredTypeAlternativesOfType(2));
      Assert.Equal(new int[][] { new int[] { 0 } },
                   model.GetRequiredTypeAlternativesWhenAddingType(1));
      Assert.Equal(new int[][] { new int[] { 0 } },
                   model.GetRequiredTypeAlternativesWhenRemovingType(2));
      Assert.Equal(new int[] { 1 }, model.GetSingleNodesOfType(0));
      Assert.Equal(new int[] { 0 }, model.GetPairIndicesOfType(0));

      using TypeIncompatibilityChecker incompChecker = new TypeIncompatibilityChecker(model, true);
      using TypeRequirementChecker reqChecker = new TypeRequirementChecker(model);
      using TypeRegulationsConstraint constraint = new TypeRegulationsConstraint(model);
      Assert.NotNull(incompChecker);
      Assert.NotNull(reqChecker);
      Assert.NotNull(constraint);

      Assert.False(string.IsNullOrEmpty(ModelVisitor.kLightElement));
      Assert.False(string.IsNullOrEmpty(ModelVisitor.kLightElement2));
      Assert.False(string.IsNullOrEmpty(ModelVisitor.kRemoveValues));
    }

    [Fact]
    public void TestResourceGroups() {
      IndexManager manager = new IndexManager(4, 2, 0);
      Model model = new Model(manager);
      int timeCb = model.RegisterTransitCallback((long from, long to) => 5);
      model.SetArcCostEvaluatorOfAllVehicles(timeCb);
      Assert.True(model.AddDimension(timeCb, 100, 100, false, "time"));
      Dimension timeDim = model.GetMutableDimension("time");

      Model.ResourceGroup rg = model.AddResourceGroup();
      Assert.NotNull(rg);
      Assert.Equal(0, rg.Index());

      Model.ResourceGroup.Attributes attrs0 =
          new Model.ResourceGroup.Attributes(new Domain(0, 10), new Domain(0, 50),
                                             /*span_upper_bound=*/40, /*fixed_cost=*/5);
      Assert.Equal(0, attrs0.StartDomain().Min());
      Assert.Equal(10, attrs0.StartDomain().Max());
      Assert.Equal(50, attrs0.EndDomain().Max());
      Assert.Equal(40, attrs0.SpanUpperBound());
      Assert.Equal(5, attrs0.FixedCost());

      Model.ResourceGroup.Attributes attrs1 =
          new Model.ResourceGroup.Attributes(new Domain(0, 20), new Domain(0, 60));
      Assert.Equal(0, rg.AddResource(attrs0, timeDim));
      Assert.Equal(1, rg.AddResource(attrs1, timeDim));
      Assert.Equal(2, rg.Size());

      rg.NotifyVehicleRequiresAResource(0);
      rg.NotifyVehicleRequiresAResource(1);
      Assert.True(rg.VehicleRequiresAResource(0));
      Assert.Equal(new int[] { 0, 1 }, rg.GetVehiclesRequiringAResource());

      rg.SetAllowedResourcesForVehicle(0, new int[] { 0 });
      Assert.True(rg.IsResourceAllowedForVehicle(0, 0));
      Assert.False(rg.IsResourceAllowedForVehicle(1, 0));
      rg.ClearAllowedResourcesForVehicle(0);
      Assert.True(rg.IsResourceAllowedForVehicle(1, 0));

      Assert.Single(model.GetResourceGroups());
      Assert.Equal(0, model.GetResourceGroup(0).Index());

      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.Equal(0, model.GetDimensionResourceGroupIndex(timeDim));
      Assert.Equal(new int[] { 0 }, model.GetDimensionResourceGroupIndices(timeDim));
      Assert.NotNull(model.ResourceVar(0, 0));
      Assert.Equal(2, model.ResourceVars(0).Count);
    }

    [Fact]
    public void TestPathEnergyAndFuncRouteConstraint() {
      IndexManager manager = new IndexManager(4, 2, 0);
      Model model = new Model(manager);
      int distCb = model.RegisterTransitCallback((long from, long to) => 2);
      int loadCb = model.RegisterUnaryTransitVector(new long[] { 0, 3, 4, 5 });
      Assert.True(model.AddDimension(distCb, 0, 100, true, "distance"));
      Assert.True(model.AddDimension(loadCb, 0, 100, true, "load"));
      model.SetPathEnergyCostOfVehicle("load", "distance", 2, 0);
      model.SetPathEnergyCostsOfVehicle("load", "distance", 5, 1, 3, 1);
      Assignment energySolution = model.Solve();
      Assert.NotNull(energySolution);

      IndexManager rcManager = new IndexManager(3, 1, 0);
      Model rcModel = new Model(rcManager);
      int rcCost = rcModel.RegisterTransitCallback((long from, long to) => 1);
      rcModel.SetArcCostEvaluatorOfAllVehicles(rcCost);
      rcModel.AddRouteConstraint((long[] route) => {
        // Forbid visiting node 2 before node 1.
        if (route.Length >= 3 && route[1] == 2) {
          return null;
        }
        return 10L;
      });
      Assert.Equal(10L,
                   rcModel.GetRouteCost(new long[] { rcModel.Start(0), 1, 2, rcModel.End(0) }));
      Assert.Null(rcModel.GetRouteCost(new long[] { rcModel.Start(0), 2, 1, rcModel.End(0) }));

      Assignment rcSolution = rcModel.Solve();
      Assert.NotNull(rcSolution);
      // Route must be start(0) -> 1 -> 2 -> end(0): 3 arcs * 1 + 10 route cost = 13.
      Assert.Equal(1, rcSolution.Value(rcModel.NextVar(rcModel.Start(0))));
      Assert.Equal(2, rcSolution.Value(rcModel.NextVar(1)));
      Assert.Equal(13, rcSolution.ObjectiveValue());
    }

    [Fact]
    public void TestLocksRoutesFeasibilityTimeLimitsNeighborsAndSat() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      RoutingSearchParameters parameters = RoutingGlobals.DefaultRoutingSearchParameters();
      parameters.TimeLimit = new Duration { Seconds = 10 };
      model.CloseModelWithParameters(parameters);

      // Check locks, time limits, accessors, and node neighbors.
      IntVar lockEnd = model.ApplyLocks(new long[] { model.Start(0), 1 });
      Assert.NotNull(lockEnd);
      Assert.False(model.CheckLimit());
      Assert.False(model.CheckLimit(TimeSpan.Zero));
      Assert.True(model.RemainingTime() > TimeSpan.Zero);
      model.UpdateTimeLimit(TimeSpan.FromSeconds(15));
      Assert.True(model.TimeBuffer() >= TimeSpan.Zero);
      Assert.True(model.EnableDeepSerialization());
      Assert.False(model.AreRoutesInterdependent(parameters));

      Model.NodeNeighborsParameters nnParams = new Model.NodeNeighborsParameters(2);
      Assert.Equal(2, nnParams.NumNeighbors);
      Model.NodeNeighborsByCostClass cachedNeighbors =
          model.GetOrCreateNodeNeighborsByCostClass(nnParams);
      Assert.NotNull(cachedNeighbors);
      Assert.NotEmpty(cachedNeighbors.GetOutgoingNeighborsOfNodeForCostClass(1, 1));
      Assert.NotEmpty(cachedNeighbors.GetIncomingNeighborsOfNodeForCostClass(1, 1));
      Assert.False(cachedNeighbors.IsFullNeighborhood());

      Model.NodeNeighborsByCostClass standaloneNeighbors =
          new Model.NodeNeighborsByCostClass(model);
      standaloneNeighbors.ComputeNeighbors(new Model.NodeNeighborsParameters(10));
      Assert.True(standaloneNeighbors.IsFullNeighborhood());
      Assert.True(standaloneNeighbors.IsNeighborhoodArcForCostClass(1, 0, 1));

      // Solve and test solution/route/feasibility/fast-solve/multi-assignment/insertion APIs.
      Assignment solution = model.SolveWithParameters(parameters);
      Assert.NotNull(solution);
      Assert.Equal(10, solution.ObjectiveValue());
      Assert.NotNull(model.GetSearchStats());
      Assert.True(model.ObjectiveLowerBound() <= solution.ObjectiveValue());
      Assert.True(model.CheckIfAssignmentIsFeasible(solution, false));

      long[][] routes = model.GetRoutesFromAssignment(solution);
      Assert.Single(routes);
      Assert.Equal(model.Start(0), routes[0][0]);
      Assert.Equal(model.End(0), routes[0][routes[0].Length - 1]);

      long[][] innerRoutes = model.AssignmentToRoutes(solution);
      Assert.Single(innerRoutes);
      Assert.Equal(4, innerRoutes[0].Length);
      model.AssignmentToRoutes(solution, out long[][] outRoutes);
      Assert.Equal(innerRoutes, outRoutes);

      Assignment fastSol = model.FastSolveFromAssignmentWithParameters(solution, parameters, true);
      Assert.NotNull(fastSol);
      Assert.Equal(10, fastSol.ObjectiveValue());

      Assignment fromMany =
          model.SolveFromAssignmentsWithParameters(new Assignment[] { solution }, parameters);
      Assert.NotNull(fromMany);
      Assert.Equal(10, fromMany.ObjectiveValue());

      // Partial route insertion via InsertNodesInAssignmentWithParameters.
      Assignment partial = new Assignment(model.solver());
      Assert.True(
          model.RoutesToAssignment(new long[][] { new long[] { 1, 2 } }, false, true, partial));
      Assignment inserted = model.InsertNodesInAssignmentWithParameters(partial, parameters);
      Assert.NotNull(inserted);
      Assert.Equal(10, inserted.ObjectiveValue());

      // Test RoutingGlobals.SolveModelWithSat on a fresh single-vehicle TSP.
      IndexManager satManager = new IndexManager(5, 1, 0);
      Model satModel = new Model(satManager);
      int satCost = satModel.RegisterTransitCallback(CreateManhattanCostCallback(satManager));
      satModel.SetArcCostEvaluatorOfAllVehicles(satCost);
      satModel.CloseModelWithParameters(parameters);
      SearchStats satStats = new SearchStats();
      Assignment satSolution = new Assignment(satModel.solver());
      Assert.True(
          RoutingGlobals.SolveModelWithSat(satModel, satStats, parameters, null, satSolution));
      Assert.Equal(10, satSolution.ObjectiveValue());
      Assert.True(satStats.NumCpSatCallsInRouting >= 1);
    }

    [Fact]
    public void TestRouteEvaluatorExceptionHandling() {
      IndexManager manager = new IndexManager(3, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      Assert.Throws<ArgumentNullException>(() =>
                                               model.AddRouteConstraint((Func<long[], long?>)null));
      Assert.Throws<ArgumentNullException>(
          () => model.AddRouteConstraint((RouteConstraintCallback)null));

      // Throwing from the managed route evaluator must not crash across native solver frames.
      model.AddRouteConstraint((long[] route) => {
        if (route.Length >= 3 && route[1] == 2) {
          throw new InvalidOperationException("simulated evaluator failure");
        }
        return 5L;
      });

      Assert.Null(model.GetRouteCost(new long[] { model.Start(0), 2, 1, model.End(0) }));
      Assert.Equal(5L, model.GetRouteCost(new long[] { model.Start(0), 1, 2, model.End(0) }));

      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.Equal(1, solution.Value(model.NextVar(model.Start(0))));
      Assert.Equal(2, solution.Value(model.NextVar(1)));
    }

    [Fact]
    public void TestNodeNeighborsValidation() {
      Assert.Throws<ArgumentException>(() => new Model.NodeNeighborsParameters(-1));
      Assert.Throws<ArgumentNullException>(() => new Model.NodeNeighborsByCostClass(null));

      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      Model.NodeNeighborsByCostClass standalone = new Model.NodeNeighborsByCostClass(model);
      Model.NodeNeighborsParameters twoNeighbors = new Model.NodeNeighborsParameters(2);
      Assert.Throws<InvalidOperationException>(() => standalone.ComputeNeighbors(twoNeighbors));
      Assert.Throws<InvalidOperationException>(
          () => standalone.GetIncomingNeighborsOfNodeForCostClass(0, 0));
      Assert.Throws<InvalidOperationException>(
          () => standalone.GetOutgoingNeighborsOfNodeForCostClass(0, 0));
      Assert.Throws<InvalidOperationException>(
          () => standalone.IsNeighborhoodArcForCostClass(0, 0, 1));
      Assert.Throws<InvalidOperationException>(
          () => model.GetOrCreateNodeNeighborsByCostClass(twoNeighbors));

      model.CloseModel();

      Assert.Throws<ArgumentNullException>(() => model.GetOrCreateNodeNeighborsByCostClass(null));
      Model.NodeNeighborsParameters mutatedInvalid = new Model.NodeNeighborsParameters();
      mutatedInvalid.NumNeighbors = -1;
      Assert.Throws<ArgumentException>(
          () => model.GetOrCreateNodeNeighborsByCostClass(mutatedInvalid));
      Assert.Throws<ArgumentNullException>(() => standalone.ComputeNeighbors(null));
      Assert.Throws<ArgumentException>(() => standalone.ComputeNeighbors(mutatedInvalid));

      Model.NodeNeighborsByCostClass cached =
          model.GetOrCreateNodeNeighborsByCostClass(twoNeighbors);
      Assert.Throws<InvalidOperationException>(() => cached.ComputeNeighbors(twoNeighbors));

      standalone.ComputeNeighbors(twoNeighbors);
      int costClasses = model.GetCostClassesCount();
      int numIndices = (int)model.Size() + model.vehicles();

      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetIncomingNeighborsOfNodeForCostClass(-1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetIncomingNeighborsOfNodeForCostClass(costClasses, 0));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetIncomingNeighborsOfNodeForCostClass(1, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetIncomingNeighborsOfNodeForCostClass(1, numIndices));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetOutgoingNeighborsOfNodeForCostClass(-1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetOutgoingNeighborsOfNodeForCostClass(costClasses, 0));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetOutgoingNeighborsOfNodeForCostClass(1, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.GetOutgoingNeighborsOfNodeForCostClass(1, numIndices));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.IsNeighborhoodArcForCostClass(-1, 0, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.IsNeighborhoodArcForCostClass(costClasses, 0, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.IsNeighborhoodArcForCostClass(1, -1, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.IsNeighborhoodArcForCostClass(1, numIndices, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.IsNeighborhoodArcForCostClass(1, 0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => standalone.IsNeighborhoodArcForCostClass(1, 0, numIndices));

      // Cost class 0 has no vehicles when all vehicles use a non-zero arc cost evaluator.
      Assert.False(model.HasVehicleWithCostClassIndex(0));
      Assert.False(standalone.IsNeighborhoodArcForCostClass(0, 0, 1));
    }

    [Fact]
    public void TestDimensionResourceGroupValidation() {
      IndexManager manager = new IndexManager(4, 2, 0);
      Model model = new Model(manager);
      int cb = model.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(model.AddDimension(cb, 10, 100, true, "time"));
      Dimension timeDim = model.GetMutableDimension("time");

      IndexManager otherManager = new IndexManager(4, 2, 0);
      Model otherModel = new Model(otherManager);
      int otherCb = otherModel.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(otherModel.AddDimension(otherCb, 10, 100, true, "other_time"));
      Dimension otherDim = otherModel.GetMutableDimension("other_time");

      Assert.Throws<ArgumentNullException>(() => model.GetDimensionResourceGroupIndices(null));
      Assert.Throws<ArgumentNullException>(() => model.GetDimensionResourceGroupIndex(null));
      Assert.Throws<ArgumentException>(() => model.GetDimensionResourceGroupIndices(otherDim));
      Assert.Throws<ArgumentException>(() => model.GetDimensionResourceGroupIndex(otherDim));
      Assert.Throws<InvalidOperationException>(() =>
                                                   model.GetDimensionResourceGroupIndices(timeDim));
      Assert.Throws<InvalidOperationException>(() => model.GetDimensionResourceGroupIndex(timeDim));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetResourceGroup(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetResourceGroup(0));

      model.CloseModel();
      Assert.Empty(model.GetDimensionResourceGroupIndices(timeDim));
      Assert.Throws<InvalidOperationException>(() => model.GetDimensionResourceGroupIndex(timeDim));
    }

    [Fact]
    public void TestGetRoutesFromAssignmentValidation() {
      IndexManager manager = new IndexManager(4, 1, 0);
      Model model = new Model(manager);
      int cb = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cb);

      Assignment empty = new Assignment(model.solver());
      Assert.Throws<InvalidOperationException>(() => model.GetRoutesFromAssignment(empty));

      model.CloseModel();
      Assert.Throws<ArgumentNullException>(() => model.GetRoutesFromAssignment(null));
      Assert.Throws<ArgumentException>(() => model.GetRoutesFromAssignment(empty));

      // Build a cyclic assignment: start(0) -> 1 -> 2 -> 1.
      Assignment cyclic = new Assignment(model.solver());
      cyclic.Add(model.NextVar(model.Start(0)));
      cyclic.SetValue(model.NextVar(model.Start(0)), 1);
      cyclic.Add(model.NextVar(1));
      cyclic.SetValue(model.NextVar(1), 2);
      cyclic.Add(model.NextVar(2));
      cyclic.SetValue(model.NextVar(2), 1);
      Assert.Throws<ArgumentException>(() => model.GetRoutesFromAssignment(cyclic));
    }

    [Fact]
    public void TestClosedStateAndArgumentValidation() {
      IndexManager manager = new IndexManager(5, 2, 0);
      Model model = new Model(manager);
      int cb = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cb);
      Assert.True(model.AddDimension(cb, 10, 100, true, "distance"));
      Assert.True(model.AddDimension(cb, 10, 100, true, "load"));
      Dimension distDim = model.GetMutableDimension("distance");

      PathsMetadata meta = model.GetPathsMetadata();
      int numPathNodes = meta.Paths().Length;
      int numPaths = meta.NumPaths();
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.IsStart(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.IsStart(numPathNodes));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.IsEnd(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.IsEnd(numPathNodes));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.GetPath(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.GetPath(numPathNodes));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.Start(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.Start(numPaths));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.End(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => meta.End(numPaths));

      // Unclosed model checks.
      long start0 = model.Start(0);
      TimeSpan oneSecond = TimeSpan.FromSeconds(1);
      Assert.Throws<InvalidOperationException>(() => model.CheckLimit());
      Assert.Throws<InvalidOperationException>(() => model.CheckLimit(TimeSpan.Zero));
      Assert.Throws<InvalidOperationException>(() => model.RemainingTime());
      Assert.Throws<InvalidOperationException>(() => model.GetVehicleTypeContainer());
      Assert.Throws<InvalidOperationException>(() => model.HasVehicleWithCostClassIndex(0));
      Assert.Throws<InvalidOperationException>(() => model.GetVehicleOfClass(0));
      Assert.Throws<InvalidOperationException>(() => model.GetSameVehicleIndicesOfIndex(0));
      Assert.Throws<InvalidOperationException>(() => model.GetSameActivityIndicesOfIndex(0));
      Assert.Throws<InvalidOperationException>(() => model.GetSameActivityGroupOfIndex(0));
      Assert.Throws<InvalidOperationException>(() => model.GetSameActivityGroups());
      Assert.Throws<InvalidOperationException>(() => model.GetSameActivityGroupsCount());
      Assert.Throws<InvalidOperationException>(() => model.GetSameActivityIndicesOfGroup(0));
      Assert.Throws<InvalidOperationException>(() => model.GetVehiclesOfSameClass(start0));
      Assert.Throws<InvalidOperationException>(() => model.GetSameVehicleClassArcs(0, 1));
      Assert.Throws<InvalidOperationException>(() => model.GetSingleNodesOfType(0));
      Assert.Throws<InvalidOperationException>(() => model.GetPairIndicesOfType(0));
      Assert.Throws<InvalidOperationException>(
          () => model.PackCumulsOfOptimizerDimensionsFromAssignment(null, oneSecond));

      // Vehicle / disjunction / soft same vehicle / path energy checks.
      Assert.Throws<ArgumentOutOfRangeException>(() => model.SetVehicleUsedWhenEmpty(true, -1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.SetVehicleUsedWhenEmpty(true, 2));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.IsVehicleUsedWhenEmpty(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.IsVehicleUsedWhenEmpty(2));

      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSoftSameVehicleIndices(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSoftSameVehicleIndices(0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSoftSameVehicleCost(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSoftSameVehicleCost(0));

      int numIndices = (int)model.Size() + model.vehicles();
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDisjunctionIndices(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDisjunctionIndices(numIndices));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDisjunctionNodeIndices(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDisjunctionNodeIndices(0));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetPathEnergyCostOfVehicle("load", "distance", 1, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetPathEnergyCostOfVehicle("load", "distance", 1, 2));
      Assert.Throws<ArgumentException>(
          () => model.SetPathEnergyCostOfVehicle("load", "distance", -1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetPathEnergyCostsOfVehicle("load", "distance", 5, 1, 2, -1));
      Assert.Throws<ArgumentException>(
          () => model.SetPathEnergyCostsOfVehicle("load", "distance", -1, 1, 2, 0));
      Assert.Throws<ArgumentException>(
          () => model.SetPathEnergyCostsOfVehicle("load", "distance", 5, -1, 2, 0));
      Assert.Throws<ArgumentException>(
          () => model.SetPathEnergyCostsOfVehicle("load", "distance", 5, 1, -2, 0));

      // Finalizer & callback null / cross-model validation.
      IndexManager otherManager = new IndexManager(5, 2, 0);
      Model otherModel = new Model(otherManager);
      int otherCb = otherModel.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(otherModel.AddDimension(otherCb, 10, 100, true, "other_dim"));
      Dimension otherDim = otherModel.GetMutableDimension("other_dim");

      Assert.Throws<ArgumentNullException>(
          () => model.MakeGuidedSlackFinalizer(null, (long idx) => 0));
      Assert.Throws<ArgumentNullException>(() => model.MakeGuidedSlackFinalizer(distDim, null));
      Assert.Throws<ArgumentException>(
          () => model.MakeGuidedSlackFinalizer(otherDim, (long idx) => 0));
      Assert.Throws<ArgumentNullException>(() => model.MakeSelfDependentDimensionFinalizer(null));
      Assert.Throws<ArgumentException>(() => model.MakeSelfDependentDimensionFinalizer(otherDim));
      Assert.Throws<ArgumentException>(() => model.MakeSelfDependentDimensionFinalizer(distDim));
      Assert.Throws<ArgumentNullException>(
          () => model.GetFirstMatchingPickupDeliverySibling(1, null));

      // ILS parameter validation.
      RoutingSearchParameters defaultParams = RoutingGlobals.DefaultRoutingSearchParameters();
      Assert.Throws<ArgumentException>(() => model.SolveWithIteratedLocalSearch(defaultParams));
      RoutingSearchParameters emptyIlsParams = RoutingGlobals.DefaultRoutingSearchParameters();
      emptyIlsParams.IteratedLocalSearchParameters = new IteratedLocalSearchParameters();
      Assert.Throws<ArgumentException>(() => model.SolveWithIteratedLocalSearch(emptyIlsParams));

      // Close model and verify bounds checks on closed accessors.
      model.CloseModel();
      Assert.False(model.HasVehicleWithCostClassIndex(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVehicleOfClass(-1));
      Assert.Equal(-1, model.GetVehicleOfClass(model.GetVehicleClassesCount() + 5));
      Assert.Throws<ArgumentException>(() => model.GetVehiclesOfSameClass(1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVehiclesOfSameClass(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVehiclesOfSameClass(numIndices));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSameVehicleClassArcs(-1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.GetSameVehicleClassArcs(numIndices, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSameVehicleClassArcs(0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.GetSameVehicleClassArcs(0, numIndices));

      int modelSize = (int)model.Size();
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSameVehicleIndicesOfIndex(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.GetSameVehicleIndicesOfIndex(modelSize));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSameActivityIndicesOfIndex(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetSameActivityIndicesOfIndex(modelSize));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSameActivityGroupOfIndex(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.GetSameActivityGroupOfIndex(modelSize));
      int sameActivityGroupsCount = model.GetSameActivityGroupsCount();
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSameActivityIndicesOfGroup(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetSameActivityIndicesOfGroup(sameActivityGroupsCount));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetSingleNodesOfType(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetPairIndicesOfType(-1));

      Model.VehicleTypeContainer vtc = model.GetVehicleTypeContainer();
      int numVehicles = model.vehicles();
      Assert.Throws<ArgumentOutOfRangeException>(() => vtc.Type(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => vtc.Type(numVehicles));

      // Cross-solver assignment validation.
      Assignment targetAssignment = new Assignment(model.solver());
      Assignment otherAssignment = new Assignment(otherModel.solver());
      Assert.Throws<ArgumentException>(
          () => model.PackCumulsOfOptimizerDimensionsFromAssignment(otherAssignment, oneSecond));
      Assert.Throws<ArgumentNullException>(
          () => model.SetAssignmentFromOtherModelAssignment(null, otherModel, otherAssignment));
      Assert.Throws<ArgumentNullException>(() => model.SetAssignmentFromOtherModelAssignment(
                                               targetAssignment, null, otherAssignment));
      Assert.Throws<ArgumentNullException>(
          () => model.SetAssignmentFromOtherModelAssignment(targetAssignment, otherModel, null));
      Assert.Throws<ArgumentException>(() => model.SetAssignmentFromOtherModelAssignment(
                                           otherAssignment, otherModel, otherAssignment));
      Assert.Throws<ArgumentException>(() => model.SetAssignmentFromOtherModelAssignment(
                                           targetAssignment, otherModel, targetAssignment));
      Assert.Throws<ArgumentException>(() => model.SetAssignmentFromOtherModelAssignment(
                                           targetAssignment, otherModel, otherAssignment));

      IndexManager diffSizeManager = new IndexManager(3, 1, 0);
      Model diffSizeModel = new Model(diffSizeManager);
      Assignment diffSizeAssignment = new Assignment(diffSizeModel.solver());
      Assert.Throws<ArgumentException>(() => model.SetAssignmentFromOtherModelAssignment(
                                           targetAssignment, diffSizeModel, diffSizeAssignment));
    }

    [Fact]
    public void TestSolveModelWithSatValidation() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      RoutingSearchParameters parameters = RoutingGlobals.DefaultRoutingSearchParameters();
      SearchStats stats = new SearchStats();
      Assignment solution = new Assignment(model.solver());

      Assert.Throws<ArgumentNullException>(
          () => RoutingGlobals.SolveModelWithSat(null, stats, parameters, null, solution));
      Assert.Throws<ArgumentNullException>(
          () => RoutingGlobals.SolveModelWithSat(model, stats, parameters, null, null));
      Assert.Throws<InvalidOperationException>(
          () => RoutingGlobals.SolveModelWithSat(model, stats, parameters, null, solution));

      model.CloseModelWithParameters(parameters);
      IndexManager otherManager = new IndexManager(5, 1, 0);
      Model otherModel = new Model(otherManager);
      Assignment wrongSolverAssignment = new Assignment(otherModel.solver());

      Assert.Throws<ArgumentException>(() => RoutingGlobals.SolveModelWithSat(
                                           model, stats, parameters, null, wrongSolverAssignment));
      Assert.Throws<ArgumentException>(
          () => RoutingGlobals.SolveModelWithSat(model, stats, parameters, wrongSolverAssignment,
                                                 solution));

      // Partial, unbound, and out-of-range same-solver initial_solution must be rejected.
      Assignment partialInit = new Assignment(model.solver());
      Assert.Throws<ArgumentException>(
          () => RoutingGlobals.SolveModelWithSat(model, stats, parameters, partialInit, solution));

      Assignment unboundInit = new Assignment(model.solver());
      for (int i = 0; i < model.Size(); ++i) {
        IntVar nextVar = model.NextVar(i);
        unboundInit.Add(nextVar);
        if (i < model.Size() - 1) {
          unboundInit.SetValue(nextVar, model.End(0));
        }
      }
      Assert.Throws<ArgumentException>(
          () => RoutingGlobals.SolveModelWithSat(model, stats, parameters, unboundInit, solution));

      Assignment outOfRangeInit = new Assignment(model.solver());
      for (int i = 0; i < model.Size(); ++i) {
        IntVar nextVar = model.NextVar(i);
        outOfRangeInit.Add(nextVar);
        outOfRangeInit.SetValue(nextVar, i == 0 ? -1 : model.End(0));
      }
      Assert.Throws<ArgumentException>(() => RoutingGlobals.SolveModelWithSat(
                                           model, stats, parameters, outOfRangeInit, solution));

      // Valid bound initial_solution succeeds as a CP-SAT hint.
      Assignment validInit = model.SolveWithParameters(parameters);
      Assert.NotNull(validInit);
      Assert.True(RoutingGlobals.SolveModelWithSat(model, stats, parameters, validInit, solution));
      Assert.Equal(10, solution.ObjectiveValue());
    }

    [Fact]
    public void TestDirectorHookNullAndGcRetention() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      Assert.Throws<ArgumentNullException>(() => model.AddLocalSearchFilter(null));
      Assert.Throws<ArgumentNullException>(() => model.AddLocalSearchOperator(null));
      Assert.Throws<ArgumentNullException>(() => model.AddSearchMonitor(null));

      // Attach inline-constructed directors without keeping local references, force GC,
      // and verify Model retains them safely across Solve().
      IntVar[] nextVars = model.Nexts().ToArray();
      model.AddLocalSearchFilter(new AcceptAllFilter(nextVars));
      model.AddLocalSearchOperator(new NoOpLocalSearchOperator(nextVars));
      model.AddSearchMonitor(new CountingSearchMonitor(model.solver()));
      GC.Collect();
      GC.WaitForPendingFinalizers();
      GC.Collect();

      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.Equal(10, solution.ObjectiveValue());
    }

    [Fact]
    public void TestResourceGroupAndModelValidation() {
      IndexManager manager = new IndexManager(5, 2, 0);
      Model model = new Model(manager);
      int cb = model.RegisterTransitCallback((long from, long to) => 2);
      model.SetArcCostEvaluatorOfAllVehicles(cb);
      Assert.True(model.AddDimension(cb, 10, 100, true, "time"));
      Assert.True(model.AddDimension(cb, 10, 100, true, "load"));
      Dimension timeDim = model.GetMutableDimension("time");
      Dimension loadDim = model.GetMutableDimension("load");

      IndexManager otherManager = new IndexManager(5, 2, 0);
      Model otherModel = new Model(otherManager);
      int otherCb = otherModel.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(otherModel.AddDimension(otherCb, 10, 100, true, "other_time"));
      Dimension otherDim = otherModel.GetMutableDimension("other_time");

      // ResourceGroup validation.
      Model.ResourceGroup rg = model.AddResourceGroup();
      Model.ResourceGroup.Attributes attrs =
          new Model.ResourceGroup.Attributes(new Domain(0, 10), new Domain(0, 50));
      Assert.Throws<ArgumentNullException>(() => rg.AddResource(null, timeDim));
      Assert.Throws<ArgumentNullException>(() => rg.AddResource(attrs, null));
      Assert.Throws<ArgumentException>(() => rg.AddResource(attrs, otherDim));
      Assert.Equal(0, rg.AddResource(attrs, timeDim));
      Assert.Throws<InvalidOperationException>(() => rg.AddResource(attrs, loadDim));

      Assert.Throws<ArgumentOutOfRangeException>(() => rg.NotifyVehicleRequiresAResource(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.NotifyVehicleRequiresAResource(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.VehicleRequiresAResource(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.VehicleRequiresAResource(2));
      Assert.Throws<ArgumentNullException>(() => rg.SetAllowedResourcesForVehicle(0, null));
      Assert.Throws<InvalidOperationException>(
          () => rg.SetAllowedResourcesForVehicle(0, new int[] { 0 }));
      rg.NotifyVehicleRequiresAResource(0);
      Assert.Throws<ArgumentException>(() =>
                                           rg.SetAllowedResourcesForVehicle(0, Array.Empty<int>()));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => rg.SetAllowedResourcesForVehicle(0, new int[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => rg.SetAllowedResourcesForVehicle(0, new int[] { 1 }));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.ClearAllowedResourcesForVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.ClearAllowedResourcesForVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.IsResourceAllowedForVehicle(-1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.IsResourceAllowedForVehicle(1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.IsResourceAllowedForVehicle(0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(() => rg.IsResourceAllowedForVehicle(0, 2));

      // Verify ResourceGroup retrieved via GetResourceGroup / GetResourceGroups stays bound.
      Assert.True(model.GetResourceGroup(0).VehicleRequiresAResource(0));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetResourceGroups() [0].VehicleRequiresAResource(-1));

      // Disjunction, pickup/delivery, allowed vehicles, locks, resource vars, penalties.
      int numIndices = (int)model.Size() + model.vehicles();
      int modelSize = (int)model.Size();
      Assert.Throws<ArgumentOutOfRangeException>(() => model.AddDisjunction(new long[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddDisjunction(new long[] { modelSize }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddDisjunction(new long[] { 1, model.End(0) }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddDisjunction(new long[] { numIndices }));
      Assert.Throws<ArgumentException>(() => model.AddDisjunction(new long[] { 1 }, 100, 0));
      Assert.Throws<ArgumentException>(() => model.AddDisjunction(new long[] { 1 }, 100, 2));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.MakeDisjunction(new long[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.MakeDisjunction(new long[] { modelSize }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.MakeDisjunction(new long[] { 1, model.End(0) }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.MakeDisjunction(new long[] { numIndices }));

      int d0 = model.MakeDisjunction(new long[] { 1, 2 });
      Assert.Throws<ArgumentOutOfRangeException>(() => model.SetDisjunctionHardMaximum(-1, 1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.SetDisjunctionHardMaximum(d0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.SetDisjunctionHardMaximum(d0, 3));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.SetDisjunctionHardMinimum(-1, 1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.SetDisjunctionHardMinimum(d0, 3));
      Assert.Throws<ArgumentException>(
          () => model.SetDisjunctionSoftMaximum(d0, 1, -1, Model.PENALIZE_ONCE));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetDisjunctionSoftMaximum(d0, 3, 10, Model.PENALIZE_ONCE));
      Assert.Throws<ArgumentException>(
          () => model.SetDisjunctionSoftMinimum(d0, 1, -1, Model.PENALIZE_ONCE));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetDisjunctionSoftMinimum(d0, 3, 10, Model.PENALIZE_ONCE));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDisjunctionPenalty(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDisjunctionPenalty(1));

      Assert.Throws<ArgumentOutOfRangeException>(() => model.AddPickupAndDeliverySets(-1, d0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.AddPickupAndDeliverySets(d0, 1));
      Assert.Throws<ArgumentException>(() => model.AddPickupAndDeliverySets(d0, d0));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetPickupAndDeliveryPolicyOfVehicle(Model.PICKUP_AND_DELIVERY_FIFO, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetPickupAndDeliveryPolicyOfVehicle(Model.PICKUP_AND_DELIVERY_FIFO, 2));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.GetPickupAndDeliveryPolicyOfVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.GetPickupAndDeliveryPolicyOfVehicle(2));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetAllowedVehiclesForIndex(new int[] { 0 }, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetAllowedVehiclesForIndex(new int[] { 0 }, numIndices));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetAllowedVehiclesForIndex(new int[] { -1 }, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.SetAllowedVehiclesForIndex(new int[] { 2 }, 1));

      Assert.Throws<InvalidOperationException>(() => model.ApplyLocks(new long[] { 0, 1 }));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetPickupPosition(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetPickupPosition(modelSize));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDeliveryPosition(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetDeliveryPosition(modelSize));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetFirstMatchingPickupDeliverySibling(-1, (long idx) => true));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetFirstMatchingPickupDeliverySibling(modelSize, (long idx) => true));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.AddSameActivityGroup(new int[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddSameActivityGroup(new int[] { modelSize }));

      Assert.Throws<ArgumentOutOfRangeException>(() => model.ResourceVar(-1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ResourceVar(0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ResourceVar(0, 1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ResourceVars(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ResourceVars(1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.UnperformedPenalty(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.UnperformedPenalty(modelSize));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.UnperformedPenaltyOrValue(0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.UnperformedPenaltyOrValue(0, modelSize));

      // Arc cost & class index closed-state checks.
      Assert.Throws<InvalidOperationException>(() => model.GetCostClassIndexOfVehicle(0));
      Assert.Throws<InvalidOperationException>(() => model.GetVehicleClassIndexOfVehicle(0));
      Assert.Throws<InvalidOperationException>(() => model.GetArcCostForClass(0, 1, 0));
      Assert.Throws<InvalidOperationException>(() => model.GetHomogeneousCost(0, 1));
      Assert.Throws<InvalidOperationException>(() => model.GetArcCostForFirstSolution(0, 1));

      // Assignment null / pre-close checks.
      Assignment otherAssignment = new Assignment(otherModel.solver());
      Assignment emptyAssignment = new Assignment(model.solver());
      Assert.Throws<ArgumentNullException>(
          () => model.RoutesToAssignment(new long[][] { new long[] { 1 } }, false, true, null));
      Assert.Throws<ArgumentException>(
          () => model.RoutesToAssignment(new long[][] { new long[] { 1 } }, false, true,
                                         otherAssignment));
      Assert.Throws<ArgumentNullException>(() => model.CompactAssignment(null));
      Assert.Throws<ArgumentNullException>(() => model.CompactAndCheckAssignment(null));
      Assert.Throws<InvalidOperationException>(() => model.CompactAssignment(emptyAssignment));
      Assert.Throws<InvalidOperationException>(
          () => model.CompactAndCheckAssignment(emptyAssignment));
      Assert.Throws<InvalidOperationException>(() => model.AssignmentToRoutes(emptyAssignment));
      Assert.Throws<InvalidOperationException>(() => model.SetAssignmentFromOtherModelAssignment(
                                                   emptyAssignment, otherModel, otherAssignment));

      int d1 = model.MakeDisjunction(new long[] { 3 });

      // Post-close checks.
      model.CloseModel();
      Assert.Throws<ArgumentException>(() => model.CompactAssignment(otherAssignment));
      Assert.Throws<ArgumentException>(() => model.CompactAndCheckAssignment(otherAssignment));
      Assert.Throws<ArgumentException>(() => model.CompactAndCheckAssignment(emptyAssignment));
      Assert.Throws<ArgumentException>(() => model.AssignmentToRoutes(otherAssignment));
      Assert.Throws<ArgumentException>(() => model.AssignmentToRoutes(emptyAssignment));

      Assert.Throws<InvalidOperationException>(() => rg.AddResource(attrs, timeDim));
      Assert.Throws<InvalidOperationException>(() => rg.NotifyVehicleRequiresAResource(1));
      Assert.Throws<InvalidOperationException>(
          () => rg.SetAllowedResourcesForVehicle(0, new int[] { 0 }));
      Assert.Throws<InvalidOperationException>(() => rg.ClearAllowedResourcesForVehicle(0));
      Assert.Throws<InvalidOperationException>(() => model.AddResourceGroup());
      Assert.Throws<InvalidOperationException>(() => model.AddDisjunction(new long[] { 3 }));
      Assert.Throws<InvalidOperationException>(() => model.MakeDisjunction(new long[] { 3 }));
      Assert.Throws<InvalidOperationException>(() => model.SetDisjunctionHardMaximum(d0, 1));
      Assert.Throws<InvalidOperationException>(() => model.SetDisjunctionHardMinimum(d0, 0));
      Assert.Throws<InvalidOperationException>(
          () => model.SetDisjunctionSoftMaximum(d0, 1, 10, Model.PENALIZE_ONCE));
      Assert.Throws<InvalidOperationException>(
          () => model.SetDisjunctionSoftMinimum(d0, 0, 10, Model.PENALIZE_ONCE));
      Assert.Throws<InvalidOperationException>(() => model.AddPickupAndDeliverySets(d0, d1));
      Assert.Throws<InvalidOperationException>(
          () => model.SetPickupAndDeliveryPolicyOfVehicle(Model.PICKUP_AND_DELIVERY_FIFO, 0));
      Assert.Throws<InvalidOperationException>(
          () => model.SetPickupAndDeliveryPolicyOfAllVehicles(Model.PICKUP_AND_DELIVERY_FIFO));
      Assert.Throws<InvalidOperationException>(
          () => model.SetAllowedVehiclesForIndex(new int[] { 0 }, 1));
      Assert.Throws<InvalidOperationException>(() => model.AddSameActivityGroup(new int[] { 1 }));
      Assert.Throws<InvalidOperationException>(() => model.SetMaximumNumberOfActiveVehicles(1));
      Assert.Throws<InvalidOperationException>(
          () => model.SetPathEnergyCostOfVehicle("time", "load", 1, 0));
      Assert.Throws<InvalidOperationException>(
          () => model.SetPathEnergyCostsOfVehicle("time", "load", 5, 1, 2, 0));
      Assert.Throws<InvalidOperationException>(() =>
                                                   model.AddRouteConstraint((long[] route) => 0L));
      Assert.Throws<InvalidOperationException>(() => model.SetVehicleUsedWhenEmpty(true, 0));

      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetCostClassIndexOfVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetCostClassIndexOfVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVehicleClassIndexOfVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVehicleClassIndexOfVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetArcCostForClass(-1, 1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetArcCostForClass(0, numIndices, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetArcCostForClass(0, 1, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetArcCostForClass(0, 1, model.GetCostClassesCount()));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetHomogeneousCost(-1, 1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetArcCostForFirstSolution(0, -1));

      // Single-vehicle ApplyLocks out-of-range check.
      IndexManager singleManager = new IndexManager(4, 1, 0);
      Model singleModel = new Model(singleManager);
      Assert.Throws<ArgumentOutOfRangeException>(() => singleModel.ApplyLocks(new long[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => singleModel.ApplyLocks(new long[] { singleModel.Size() }));
    }

    [Fact]
    public void TestCompactAssignmentValidationAndCompaction() {
      // Model without dimensions: RoutesToAssignment only adds NextVars, not VehicleVars.
      IndexManager noDimManager = new IndexManager(4, 2, 0);
      Model noDimModel = new Model(noDimManager);
      int noDimCb = noDimModel.RegisterTransitCallback((long from, long to) => 1);
      noDimModel.SetArcCostEvaluatorOfAllVehicles(noDimCb);
      noDimModel.CloseModel();

      long noDimIdx1 = noDimManager.NodeToIndex(1);
      long noDimIdx2 = noDimManager.NodeToIndex(2);
      long noDimIdx3 = noDimManager.NodeToIndex(3);
      long[][] noDimRoutes = new long[][] {
        Array.Empty<long>(),
        new long[] { noDimIdx1, noDimIdx2, noDimIdx3 },
      };
      Assignment nextOnly = new Assignment(noDimModel.solver());
      Assert.True(noDimModel.RoutesToAssignment(noDimRoutes, false, true, nextOnly));
      Assert.Throws<ArgumentException>(() => noDimModel.CompactAssignment(nextOnly));
      Assert.Throws<ArgumentException>(() => noDimModel.CompactAndCheckAssignment(nextOnly));

      // Route visiting another vehicle's start node must be rejected.
      Assignment visitsStart = new Assignment(noDimModel.solver());
      visitsStart.Add(noDimModel.NextVar(noDimModel.Start(0)));
      visitsStart.SetValue(noDimModel.NextVar(noDimModel.Start(0)), noDimModel.End(0));
      visitsStart.Add(noDimModel.NextVar(noDimModel.Start(1)));
      visitsStart.SetValue(noDimModel.NextVar(noDimModel.Start(1)), noDimModel.Start(0));
      visitsStart.Add(noDimModel.VehicleVar(noDimModel.Start(0)));
      visitsStart.SetValue(noDimModel.VehicleVar(noDimModel.Start(0)), 0);
      Assert.Throws<ArgumentException>(() => noDimModel.CompactAssignment(visitsStart));
      Assert.Throws<ArgumentException>(() => noDimModel.CompactAndCheckAssignment(visitsStart));

      // Model with a dimension: missing or unbound end CumulVars and unbound start TransitVars.
      IndexManager manager = new IndexManager(4, 2, 0);
      Model model = new Model(manager);
      int cb = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cb);
      Assert.True(model.AddDimension(cb, 0, 100, true, "distance"));
      Dimension distDim = model.GetMutableDimension("distance");
      model.CloseModel();

      long idx1 = manager.NodeToIndex(1);
      long idx2 = manager.NodeToIndex(2);
      long idx3 = manager.NodeToIndex(3);
      long[][] routes = new long[][] {
        Array.Empty<long>(),
        new long[] { idx1, idx2, idx3 },
      };

      Assignment missingCumuls = new Assignment(model.solver());
      Assert.True(model.RoutesToAssignment(routes, false, true, missingCumuls));
      missingCumuls.Add(model.VehicleVar(idx1));
      missingCumuls.SetValue(model.VehicleVar(idx1), 1);
      missingCumuls.Add(model.VehicleVar(idx2));
      missingCumuls.SetValue(model.VehicleVar(idx2), 1);
      missingCumuls.Add(model.VehicleVar(idx3));
      missingCumuls.SetValue(model.VehicleVar(idx3), 1);
      Assert.Throws<ArgumentException>(() => model.CompactAssignment(missingCumuls));
      Assert.Throws<ArgumentException>(() => model.CompactAndCheckAssignment(missingCumuls));

      // Add end CumulVars without binding them.
      missingCumuls.Add(distDim.CumulVar(model.End(0)));
      missingCumuls.Add(distDim.CumulVar(model.End(1)));
      Assert.Throws<ArgumentException>(() => model.CompactAssignment(missingCumuls));
      Assert.Throws<ArgumentException>(() => model.CompactAndCheckAssignment(missingCumuls));

      // Bind end CumulVars, then add an unbound start TransitVar.
      missingCumuls.SetValue(distDim.CumulVar(model.End(0)), 1);
      missingCumuls.SetValue(distDim.CumulVar(model.End(1)), 4);
      missingCumuls.Add(distDim.TransitVar(model.Start(0)));
      Assert.Throws<ArgumentException>(() => model.CompactAssignment(missingCumuls));
      Assert.Throws<ArgumentException>(() => model.CompactAndCheckAssignment(missingCumuls));

      // Valid full solution from ReadAssignmentFromRoutes compacts vehicle 1 onto vehicle 0.
      Assignment fullSolution = model.ReadAssignmentFromRoutes(routes, false);
      Assert.NotNull(fullSolution);
      Assert.False(model.IsVehicleUsed(fullSolution, 0));
      Assert.True(model.IsVehicleUsed(fullSolution, 1));

      Assignment compacted = model.CompactAssignment(fullSolution);
      Assert.NotNull(compacted);
      Assert.True(model.IsVehicleUsed(compacted, 0));
      Assert.False(model.IsVehicleUsed(compacted, 1));

      Assignment compactedChecked = model.CompactAndCheckAssignment(fullSolution);
      Assert.NotNull(compactedChecked);
      Assert.True(model.IsVehicleUsed(compactedChecked, 0));
      Assert.False(model.IsVehicleUsed(compactedChecked, 1));
    }

    [Fact]
    public void TestCheckIfAssignmentIsFeasibleAndAreRoutesInterdependentValidation() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);
      Assert.True(model.AddDimension(cost, 100, 100, true, "time"));

      RoutingSearchParameters parameters = RoutingGlobals.DefaultRoutingSearchParameters();
      Assignment modelAssignment = new Assignment(model.solver());

      Assert.Throws<InvalidOperationException>(() => model.AreRoutesInterdependent(parameters));
      Assert.Throws<InvalidOperationException>(
          () => model.CheckIfAssignmentIsFeasible(modelAssignment, false));
      Assert.Throws<ArgumentNullException>(() => model.CheckIfAssignmentIsFeasible(null, false));

      model.CloseModelWithParameters(parameters);
      Assert.False(model.AreRoutesInterdependent(parameters));
      Assert.Throws<ArgumentNullException>(() => model.CheckIfAssignmentIsFeasible(null, false));

      IndexManager otherManager = new IndexManager(5, 1, 0);
      Model otherModel = new Model(otherManager);
      Assignment otherAssignment = new Assignment(otherModel.solver());
      Assert.Throws<ArgumentException>(
          () => model.CheckIfAssignmentIsFeasible(otherAssignment, false));

      Assignment solution = model.SolveWithParameters(parameters);
      Assert.NotNull(solution);
      Assert.True(model.CheckIfAssignmentIsFeasible(solution, false));
    }

    [Fact]
    public void TestVisitTypeValidation() {
      IndexManager manager = new IndexManager(5, 2, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      int numIndices = (int)model.Size() + model.vehicles();
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVisitType(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVisitType(numIndices));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVisitTypePolicy(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.GetVisitTypePolicy(numIndices));

      Assert.Equal(-1, model.GetVisitType(1));
      Assert.Equal(-1, model.GetVisitType(model.End(0)));

      model.SetVisitType(1, 0, Model.TYPE_ADDED_TO_VEHICLE);
      model.SetVisitType(2, 1, Model.ADDED_TYPE_REMOVED_FROM_VEHICLE);
      Assert.Equal(0, model.GetVisitType(1));
      Assert.Equal(1, model.GetVisitType(2));
      Assert.Equal(Model.TYPE_ADDED_TO_VEHICLE, model.GetVisitTypePolicy(1));
      Assert.Equal(Model.ADDED_TYPE_REMOVED_FROM_VEHICLE, model.GetVisitTypePolicy(2));

      // Getters require the model to be closed.
      Assert.Throws<InvalidOperationException>(() => model.GetHardTypeIncompatibilitiesOfType(0));
      Assert.Throws<InvalidOperationException>(() =>
                                                   model.GetTemporalTypeIncompatibilitiesOfType(0));
      Assert.Throws<InvalidOperationException>(
          () => model.GetSameVehicleRequiredTypeAlternativesOfType(0));
      Assert.Throws<InvalidOperationException>(
          () => model.GetRequiredTypeAlternativesWhenAddingType(0));
      Assert.Throws<InvalidOperationException>(
          () => model.GetRequiredTypeAlternativesWhenRemovingType(0));

      // Mutators validate type indices against [0, GetNumberOfVisitTypes()).
      int numTypes = model.GetNumberOfVisitTypes();
      Assert.Equal(2, numTypes);
      Assert.Throws<ArgumentOutOfRangeException>(() => model.AddHardTypeIncompatibility(-1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.AddHardTypeIncompatibility(0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.AddHardTypeIncompatibility(numTypes, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.AddHardTypeIncompatibility(0, numTypes));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.AddTemporalTypeIncompatibility(-1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.AddTemporalTypeIncompatibility(0, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddTemporalTypeIncompatibility(numTypes, 0));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddTemporalTypeIncompatibility(0, numTypes));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddSameVehicleRequiredTypeAlternatives(-1, new int[] { 0 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddSameVehicleRequiredTypeAlternatives(numTypes, new int[] { 0 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddSameVehicleRequiredTypeAlternatives(0, new int[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddSameVehicleRequiredTypeAlternatives(0, new int[] { numTypes }));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenAddingType(-1, new int[] { 0 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenAddingType(numTypes, new int[] { 0 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenAddingType(0, new int[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenAddingType(0, new int[] { numTypes }));

      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenRemovingType(-1, new int[] { 0 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenRemovingType(numTypes, new int[] { 0 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenRemovingType(0, new int[] { -1 }));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddRequiredTypeAlternativesWhenRemovingType(0, new int[] { numTypes }));

      // Valid mutations before closing.
      model.AddHardTypeIncompatibility(0, 1);
      model.AddTemporalTypeIncompatibility(0, 1);
      model.AddSameVehicleRequiredTypeAlternatives(1, new int[] { 0 });
      model.AddRequiredTypeAlternativesWhenAddingType(1, new int[] { 0 });
      model.AddRequiredTypeAlternativesWhenRemovingType(1, new int[] { 0 });

      model.CloseModel();

      // Mutators reject calls after closing.
      Assert.Throws<InvalidOperationException>(() => model.AddHardTypeIncompatibility(0, 1));
      Assert.Throws<InvalidOperationException>(() => model.AddTemporalTypeIncompatibility(0, 1));
      Assert.Throws<InvalidOperationException>(
          () => model.AddSameVehicleRequiredTypeAlternatives(1, new int[] { 0 }));
      Assert.Throws<InvalidOperationException>(
          () => model.AddRequiredTypeAlternativesWhenAddingType(1, new int[] { 0 }));
      Assert.Throws<InvalidOperationException>(
          () => model.AddRequiredTypeAlternativesWhenRemovingType(1, new int[] { 0 }));

      // Closed getters validate type index bounds.
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     model.GetHardTypeIncompatibilitiesOfType(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetHardTypeIncompatibilitiesOfType(numTypes));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetTemporalTypeIncompatibilitiesOfType(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetTemporalTypeIncompatibilitiesOfType(numTypes));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetSameVehicleRequiredTypeAlternativesOfType(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetSameVehicleRequiredTypeAlternativesOfType(numTypes));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetRequiredTypeAlternativesWhenAddingType(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetRequiredTypeAlternativesWhenAddingType(numTypes));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetRequiredTypeAlternativesWhenRemovingType(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.GetRequiredTypeAlternativesWhenRemovingType(numTypes));

      Assert.Equal(new int[] { 1 }, model.GetHardTypeIncompatibilitiesOfType(0));
      Assert.Equal(new int[] { 1 }, model.GetTemporalTypeIncompatibilitiesOfType(0));
      Assert.Equal(new int[][] { new int[] { 0 } },
                   model.GetSameVehicleRequiredTypeAlternativesOfType(1));
      Assert.Equal(new int[][] { new int[] { 0 } },
                   model.GetRequiredTypeAlternativesWhenAddingType(1));
      Assert.Equal(new int[][] { new int[] { 0 } },
                   model.GetRequiredTypeAlternativesWhenRemovingType(1));
    }

    [Fact]
    public void TestActiveVarAndActiveVehicleVarValidation() {
      IndexManager manager = new IndexManager(5, 2, 0);
      Model model = new Model(manager);

      Assert.NotNull(model.ActiveVar(0));
      Assert.NotNull(model.ActiveVar(model.Size() - 1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ActiveVar(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ActiveVar(model.Size()));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ActiveVar(model.End(0)));

      Assert.NotNull(model.ActiveVehicleVar(0));
      Assert.NotNull(model.ActiveVehicleVar(1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ActiveVehicleVar(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ActiveVehicleVar(2));
    }

    [MethodImpl(MethodImplOptions.NoInlining)]
    private static WeakReference AttachTransientFirstSolutionHint(Model model) {
      Assignment hint = new Assignment(model.solver());
      Assert.True(
          model.RoutesToAssignment(new long[][] { new long[] { 1, 2, 3, 4 } }, false, true, hint));
      model.SetFirstSolutionHint(hint);
      return new WeakReference(hint);
    }

    [Fact]
    public void TestFirstSolutionHintGcRetentionAndValidation() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);
      model.CloseModel();

      WeakReference weakHint = AttachTransientFirstSolutionHint(model);
      GC.Collect();
      GC.WaitForPendingFinalizers();
      GC.Collect();

      Assert.True(weakHint.IsAlive);
      Assert.NotNull(model.GetFirstSolutionHint());

      // Rejecting a hint from another solver must not clobber the retained hint.
      IndexManager otherManager = new IndexManager(5, 1, 0);
      Model otherModel = new Model(otherManager);
      Assignment otherAssignment = new Assignment(otherModel.solver());
      Assert.Throws<ArgumentException>(() => model.SetFirstSolutionHint(otherAssignment));
      Assert.True(weakHint.IsAlive);
      Assert.NotNull(model.GetFirstSolutionHint());

      RoutingSearchParameters hintParams = RoutingGlobals.DefaultRoutingSearchParameters();
      hintParams.FirstSolutionStrategy = FirstSolutionStrategy.Types.Value.LocalCheapestInsertion;
      Assignment hintedSolution = model.SolveWithParameters(hintParams);
      Assert.NotNull(hintedSolution);
      Assert.Equal(10, hintedSolution.ObjectiveValue());

      // Passing null clears both native and managed hint references.
      model.SetFirstSolutionHint(null);
      Assert.Null(model.GetFirstSolutionHint());
      GC.Collect();
      GC.WaitForPendingFinalizers();
      GC.Collect();
      Assert.False(weakHint.IsAlive);

      Assignment unhintedSolution = model.SolveWithParameters(hintParams);
      Assert.NotNull(unhintedSolution);
      Assert.Equal(10, unhintedSolution.ObjectiveValue());
    }

    [Fact]
    public void TestIntervalAndFinalizerNullAndSolverValidation() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);
      Assert.True(model.AddDimension(cost, 100, 100, false, "time"));
      Dimension timeDim = model.GetMutableDimension("time");

      Assert.Throws<ArgumentNullException>(() => model.AddToAssignment(null));
      Assert.Throws<ArgumentNullException>(() => model.AddIntervalToAssignment(null));
      Assert.Throws<ArgumentNullException>(() => model.AddVariableMaximizedByFinalizer(null));
      Assert.Throws<ArgumentNullException>(() => model.AddVariableMinimizedByFinalizer(null));
      Assert.Throws<ArgumentNullException>(() => model.AddVariableTargetToFinalizer(null, 5));
      Assert.Throws<ArgumentNullException>(
          () => model.AddWeightedVariableMaximizedByFinalizer(null, 2));
      Assert.Throws<ArgumentNullException>(
          () => model.AddWeightedVariableMinimizedByFinalizer(null, 2));
      Assert.Throws<ArgumentNullException>(
          () => model.AddWeightedVariableTargetToFinalizer(null, 5, 2));

      IndexManager otherManager = new IndexManager(5, 1, 0);
      Model otherModel = new Model(otherManager);
      IntVar otherVar = otherModel.solver().MakeIntVar(0, 10, "other_var");
      IntervalVar otherInterval =
          otherModel.solver().MakeFixedDurationIntervalVar(0, 10, 2, false, "other_interval");

      Assert.Throws<ArgumentException>(() => model.AddToAssignment(otherVar));
      Assert.Throws<ArgumentException>(() => model.AddIntervalToAssignment(otherInterval));
      Assert.Throws<ArgumentException>(() => model.AddVariableMaximizedByFinalizer(otherVar));
      Assert.Throws<ArgumentException>(() => model.AddVariableMinimizedByFinalizer(otherVar));
      Assert.Throws<ArgumentException>(() => model.AddVariableTargetToFinalizer(otherVar, 5));
      Assert.Throws<ArgumentException>(
          () => model.AddWeightedVariableMaximizedByFinalizer(otherVar, 2));
      Assert.Throws<ArgumentException>(
          () => model.AddWeightedVariableMinimizedByFinalizer(otherVar, 2));
      Assert.Throws<ArgumentException>(
          () => model.AddWeightedVariableTargetToFinalizer(otherVar, 5, 2));

      // Verify valid interval & finalizer calls succeed through Solve().
      IntervalVar interval =
          model.solver().MakeFixedDurationIntervalVar(0, 20, 5, false, "extra_interval");
      model.AddIntervalToAssignment(interval);
      model.AddVariableMinimizedByFinalizer(timeDim.CumulVar(model.End(0)));
      model.AddVariableMaximizedByFinalizer(timeDim.CumulVar(model.Start(0)));
      model.AddVariableTargetToFinalizer(timeDim.CumulVar(1), 5);

      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.True(solution.Contains(interval));
    }

    [Fact]
    public void TestSoftSameVehicleAndIgnoreDisjunctionsValidation() {
      IndexManager manager = new IndexManager(5, 2, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback((long from, long to) => 1);
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      int numIndices = (int)model.Size() + model.vehicles();
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddSoftSameVehicleConstraint(new long[] { -1, 1 }, 10));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.AddSoftSameVehicleConstraint(new long[] { 1, numIndices }, 10));

      model.AddSoftSameVehicleConstraint(new long[] { 1, 2 }, 10);
      Assert.Equal(1, model.GetNumberOfSoftSameVehicleConstraints());

      model.AddDisjunction(new long[] { 3 }, 100);
      model.ActiveVar(3).SetMax(0);
      model.IgnoreDisjunctionsAlreadyForcedToZero();

      model.CloseModel();
      Assert.Throws<InvalidOperationException>(
          () => model.AddSoftSameVehicleConstraint(new long[] { 1, 2 }, 10));
      Assert.Throws<InvalidOperationException>(() => model.IgnoreDisjunctionsAlreadyForcedToZero());
    }

    [Fact]
    public void TestArcIsMoreConstrainedThanArcValidation() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      Assert.Throws<InvalidOperationException>(() => model.ArcIsMoreConstrainedThanArc(0, 1, 2));

      model.CloseModel();
      int numIndices = (int)model.Size() + model.vehicles();
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ArcIsMoreConstrainedThanArc(-1, 1, 2));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.ArcIsMoreConstrainedThanArc(numIndices, 1, 2));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ArcIsMoreConstrainedThanArc(0, -1, 2));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.ArcIsMoreConstrainedThanArc(0, numIndices, 2));
      Assert.Throws<ArgumentOutOfRangeException>(() => model.ArcIsMoreConstrainedThanArc(0, 1, -1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => model.ArcIsMoreConstrainedThanArc(0, 1, numIndices));

      // Non-end destination is preferred over vehicle end.
      Assert.True(model.ArcIsMoreConstrainedThanArc(0, 1, model.End(0)));
      Assert.False(model.ArcIsMoreConstrainedThanArc(0, model.End(0), 1));

      // Zero-vehicle model must be rejected even after CloseModel().
      IndexManager zeroVehManager = new IndexManager(3, 0, Array.Empty<int>(), Array.Empty<int>());
      Model zeroVehModel = new Model(zeroVehManager);
      Assert.Throws<InvalidOperationException>(
          () =>
              zeroVehModel.SetPickupAndDeliveryPolicyOfAllVehicles(Model.PICKUP_AND_DELIVERY_FIFO));
      zeroVehModel.CloseModel();
      Assert.Throws<InvalidOperationException>(
          () => zeroVehModel.ArcIsMoreConstrainedThanArc(0, 1, 2));
    }

    [Fact]
    public void TestCumulOptimizerValidation() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);
      Assert.True(model.AddDimension(cost, 100, 100, false, "time"));
      Dimension timeDim = model.GetMutableDimension("time");
      timeDim.SetSpanCostCoefficientForAllVehicles(1);
      timeDim.SetCumulVarSoftUpperBound(1, 5, 2);
      Assert.True(model.AddDimension(cost, 100, 100, false, "global_time"));
      Dimension globalDim = model.GetMutableDimension("global_time");
      globalDim.SetGlobalSpanCostCoefficient(1);

      IndexManager otherManager = new IndexManager(5, 1, 0);
      Model otherModel = new Model(otherManager);
      int otherCost = otherModel.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(otherModel.AddDimension(otherCost, 100, 100, false, "other_time"));
      Dimension otherDim = otherModel.GetMutableDimension("other_time");

      Assert.Throws<InvalidOperationException>(() =>
                                                   model.GetDimensionsWithGlobalCumulOptimizers());
      Assert.Throws<InvalidOperationException>(() => model.GetDimensionsWithLocalCumulOptimizers());
      Assert.Throws<ArgumentNullException>(() => model.HasGlobalCumulOptimizer(null));
      Assert.Throws<ArgumentNullException>(() => model.HasLocalCumulOptimizer(null));
      Assert.Throws<ArgumentException>(() => model.HasGlobalCumulOptimizer(otherDim));
      Assert.Throws<ArgumentException>(() => model.HasLocalCumulOptimizer(otherDim));
      Assert.False(model.HasGlobalCumulOptimizer(timeDim));
      Assert.False(model.HasLocalCumulOptimizer(timeDim));

      model.CloseModel();
      Assert.Single(model.GetDimensionsWithGlobalCumulOptimizers());
      Assert.NotEmpty(model.GetDimensionsWithLocalCumulOptimizers());
      Assert.True(model.HasGlobalCumulOptimizer(globalDim));
      Assert.False(model.HasGlobalCumulOptimizer(timeDim));
      Assert.True(model.HasLocalCumulOptimizer(timeDim));
      Assert.Throws<ArgumentException>(() => model.HasGlobalCumulOptimizer(otherDim));
      Assert.Throws<ArgumentException>(() => model.HasLocalCumulOptimizer(otherDim));
    }

    [Fact]
    public void TestInsertAndSolveFromAssignmentCrossSolverValidation() {
      IndexManager manager = new IndexManager(5, 1, 0);
      Model model = new Model(manager);
      int cost = model.RegisterTransitCallback(CreateManhattanCostCallback(manager));
      model.SetArcCostEvaluatorOfAllVehicles(cost);

      IndexManager otherManager = new IndexManager(5, 1, 0);
      Model otherModel = new Model(otherManager);
      Assignment otherAssignment = new Assignment(otherModel.solver());
      RoutingSearchParameters parameters = RoutingGlobals.DefaultRoutingSearchParameters();

      Assert.Throws<ArgumentNullException>(
          () => model.InsertNodesInAssignmentWithParameters(null, parameters));
      Assert.Throws<ArgumentException>(
          () => model.InsertNodesInAssignmentWithParameters(otherAssignment, parameters));
      Assert.Throws<ArgumentException>(
          () => model.SolveFromAssignmentWithParameters(otherAssignment, parameters));
      Assert.Throws<ArgumentException>(() => model.SolveFromAssignmentsWithParameters(
                                           new Assignment[] { otherAssignment }, parameters));
      Assert.Throws<ArgumentException>(
          () => model.FastSolveFromAssignmentWithParameters(otherAssignment, parameters, false));

      // Unbound, out-of-range, and cyclic route NextVars in InsertNodesInAssignmentWithParameters.
      long numIndices = model.Size() + model.vehicles();
      Assignment unboundRoute = new Assignment(model.solver());
      unboundRoute.Add(model.NextVar(model.Start(0)));
      Assert.Throws<ArgumentException>(
          () => model.InsertNodesInAssignmentWithParameters(unboundRoute, parameters));

      Assignment negNextRoute = new Assignment(model.solver());
      negNextRoute.Add(model.NextVar(model.Start(0)));
      negNextRoute.SetValue(model.NextVar(model.Start(0)), -1);
      Assert.Throws<ArgumentException>(
          () => model.InsertNodesInAssignmentWithParameters(negNextRoute, parameters));

      Assignment oobNextRoute = new Assignment(model.solver());
      oobNextRoute.Add(model.NextVar(model.Start(0)));
      oobNextRoute.SetValue(model.NextVar(model.Start(0)), numIndices);
      Assert.Throws<ArgumentException>(
          () => model.InsertNodesInAssignmentWithParameters(oobNextRoute, parameters));

      Assignment cyclicRoute = new Assignment(model.solver());
      cyclicRoute.Add(model.NextVar(model.Start(0)));
      cyclicRoute.SetValue(model.NextVar(model.Start(0)), 1);
      cyclicRoute.Add(model.NextVar(1));
      cyclicRoute.SetValue(model.NextVar(1), 1);
      Assert.Throws<ArgumentException>(
          () => model.InsertNodesInAssignmentWithParameters(cyclicRoute, parameters));

      Assignment unboundUnvisited = new Assignment(model.solver());
      unboundUnvisited.Add(model.NextVar(model.Start(0)));
      unboundUnvisited.SetValue(model.NextVar(model.Start(0)), model.End(0));
      unboundUnvisited.Add(model.NextVar(1));
      Assert.Throws<ArgumentException>(
          () => model.InsertNodesInAssignmentWithParameters(unboundUnvisited, parameters));

      Assignment oobUnvisited = new Assignment(model.solver());
      oobUnvisited.Add(model.NextVar(model.Start(0)));
      oobUnvisited.SetValue(model.NextVar(model.Start(0)), model.End(0));
      oobUnvisited.Add(model.NextVar(1));
      oobUnvisited.SetValue(model.NextVar(1), -1);
      Assert.Throws<ArgumentException>(
          () => model.InsertNodesInAssignmentWithParameters(oobUnvisited, parameters));

      // AssignmentToRoutes must also reject cyclic/out-of-range assignments on a closed model.
      model.CloseModelWithParameters(parameters);
      Assert.Throws<ArgumentException>(() => model.AssignmentToRoutes(cyclicRoute));
      Assert.Throws<ArgumentException>(() => model.AssignmentToRoutes(negNextRoute));
    }
  }

  // TODO(user): Add tests for Routing[Cost|Vehicle|Resource]ClassIndex

}  // namespace Google.OrTools.Tests
