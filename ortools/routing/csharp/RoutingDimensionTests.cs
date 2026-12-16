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
using Xunit;
using Google.OrTools.ConstraintSolver;
using Google.OrTools.Routing;
using Google.OrTools.Util;

namespace Google.OrTools.Tests {
  public class BoundCostTest {
    [Fact]
    public void TestCtor() {
      // Create Routing Index Manager
      BoundCost boundCost = new BoundCost();
      Assert.NotNull(boundCost);
      Assert.Equal(0, boundCost.bound);
      Assert.Equal(0, boundCost.cost);

      boundCost = new BoundCost(97 /*bound*/, 101 /*cost*/);
      Assert.NotNull(boundCost);
      Assert.Equal(97, boundCost.bound);
      Assert.Equal(101, boundCost.cost);
    }
  }

  public class RoutingDimensionTest {
    [Fact]
    public void TestCtor() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(31 /*locations*/, 7 /*vehicle*/, 3 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      int transitIndex = routing.RegisterTransitCallback((long fromIndex, long toIndex) => {
        // Convert from routing variable Index to
        // distance matrix NodeIndex.
        var fromNode = manager.IndexToNode(fromIndex);
        var toNode = manager.IndexToNode(toIndex);
        return Math.Abs(toNode - fromNode);
      });
      Assert.True(routing.AddDimension(transitIndex, 100, 100, true, "Dimension"));
      Dimension dimension = routing.GetDimensionOrDie("Dimension");
    }

    [Fact]
    public void TestSoftSpanUpperBound() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(31 /*locations*/, 7 /*vehicle*/, 3 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      int transitIndex = routing.RegisterTransitCallback((long fromIndex, long toIndex) => {
        // Convert from routing variable Index to
        // distance matrix NodeIndex.
        var fromNode = manager.IndexToNode(fromIndex);
        var toNode = manager.IndexToNode(toIndex);
        return Math.Abs(toNode - fromNode);
      });
      Assert.True(routing.AddDimension(transitIndex, 100, 100, true, "Dimension"));
      Dimension dimension = routing.GetDimensionOrDie("Dimension");

      BoundCost boundCost = new BoundCost(/*bound=*/97, /*cost=*/43);
      Assert.NotNull(boundCost);
      Assert.False(dimension.HasSoftSpanUpperBounds());
      foreach (int v in Enumerable.Range(0, manager.GetNumberOfVehicles()).ToArray()) {
        dimension.SetSoftSpanUpperBoundForVehicle(boundCost, v);
        BoundCost bc = dimension.GetSoftSpanUpperBoundForVehicle(v);
        Assert.NotNull(bc);
        Assert.Equal(97, bc.bound);
        Assert.Equal(43, bc.cost);
      }
      Assert.True(dimension.HasSoftSpanUpperBounds());
    }

    [Fact]
    public void TestQuadraticCostSoftSpanUpperBound() {
      // Create Routing Index Manager
      IndexManager manager = new IndexManager(31 /*locations*/, 7 /*vehicle*/, 3 /*depot*/);
      Assert.NotNull(manager);
      // Create Routing Model.
      Model routing = new Model(manager);
      Assert.NotNull(routing);
      // Create a distance callback.
      int transitIndex = routing.RegisterTransitCallback((long fromIndex, long toIndex) => {
        // Convert from routing variable Index to
        // distance matrix NodeIndex.
        var fromNode = manager.IndexToNode(fromIndex);
        var toNode = manager.IndexToNode(toIndex);
        return Math.Abs(toNode - fromNode);
      });
      Assert.True(routing.AddDimension(transitIndex, 100, 100, true, "Dimension"));
      Dimension dimension = routing.GetDimensionOrDie("Dimension");

      BoundCost boundCost = new BoundCost(/*bound=*/97, /*cost=*/43);
      Assert.NotNull(boundCost);
      Assert.False(dimension.HasQuadraticCostSoftSpanUpperBounds());
      foreach (int v in Enumerable.Range(0, manager.GetNumberOfVehicles()).ToArray()) {
        dimension.SetQuadraticCostSoftSpanUpperBoundForVehicle(boundCost, v);
        BoundCost bc = dimension.GetQuadraticCostSoftSpanUpperBoundForVehicle(v);
        Assert.NotNull(bc);
        Assert.Equal(97, bc.bound);
        Assert.Equal(43, bc.cost);
      }
      Assert.True(dimension.HasQuadraticCostSoftSpanUpperBounds());
    }

    [Fact]
    public void TestBreakIntervalsOrdering() {
      IndexManager manager = new IndexManager(31 /*locations*/, 7 /*vehicle*/, 3 /*depot*/);
      Model routing = new Model(manager);
      int transitIndex = routing.RegisterTransitCallback((long fromIndex, long toIndex) => {
        var fromNode = manager.IndexToNode(fromIndex);
        var toNode = manager.IndexToNode(toIndex);
        return Math.Abs(toNode - fromNode);
      });
      Assert.True(routing.AddDimension(transitIndex, 100, 100, true, "Dimension"));
      Dimension dimension = routing.GetDimensionOrDie("Dimension");
      foreach (int v in Enumerable.Range(0, manager.GetNumberOfVehicles()).ToArray()) {
        Assert.Equal(Dimension.kUnordered, dimension.GetBreakIntervalsOrderingOfVehicle(v));
        dimension.SetBreakIntervalsOrderingOfVehicle(v, Dimension.kOrdered);
        Assert.Equal(Dimension.kOrdered, dimension.GetBreakIntervalsOrderingOfVehicle(v));
      }
    }

    [Fact]
    public void TestSimpleBoundCosts() {
      SimpleBoundCosts boundCosts =
          new SimpleBoundCosts(/*num_bounds=*/3, new BoundCost(/*bound=*/50, /*cost=*/7));
      Assert.Equal(3, boundCosts.GetSize());
      for (int i = 0; i < 3; ++i) {
        BoundCost bc = boundCosts.GetBoundCost(i);
        Assert.Equal(50, bc.bound);
        Assert.Equal(7, bc.cost);
      }
    }

    [Fact]
    public void TestSlackCostCoefficient() {
      IndexManager manager = new IndexManager(3, 2, 0);
      Model model = new Model(manager);
      int transitIndex = model.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(model.AddDimension(transitIndex, 100, 100, true, "time"));
      Dimension dimension = model.GetMutableDimension("time");

      Assert.Equal(0, dimension.GetSlackCostCoefficientForVehicle(0));
      Assert.Equal(0, dimension.GetSlackCostCoefficientForVehicle(1));

      dimension.SetSlackCostCoefficientForVehicle(5, 0);
      Assert.Equal(5, dimension.GetSlackCostCoefficientForVehicle(0));
      Assert.Equal(0, dimension.GetSlackCostCoefficientForVehicle(1));

      dimension.SetSlackCostCoefficientForAllVehicles(3);
      Assert.Equal(3, dimension.GetSlackCostCoefficientForVehicle(0));
      Assert.Equal(3, dimension.GetSlackCostCoefficientForVehicle(1));

      // Force waiting (slack) before visiting node 1 on vehicle 0 and verify slack cost is charged.
      model.SetAllowedVehiclesForIndex(new int[] { 0 }, 1);
      model.SetAllowedVehiclesForIndex(new int[] { 1 }, 2);
      dimension.SetCumulVarRange(1, 10, 10);
      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      // Vehicle 0 visits node 1 at cumul 10 after transit 1 -> slack 9, cost = 3 * 9 = 27.
      Assert.Equal(27, solution.ObjectiveValue());
    }

    [Fact]
    public void TestCumulVarRangeDomainAndSoftBounds() {
      IndexManager manager = new IndexManager(4, 1, 0);
      Model model = new Model(manager);
      int transitIndex = model.RegisterTransitCallback((long from, long to) => 5);
      Assert.True(model.AddDimension(transitIndex, 100, 100, true, "time"));
      Dimension dimension = model.GetMutableDimension("time");

      dimension.SetCumulVarRange(1, 10, 50);
      Assert.Equal(10, dimension.GetCumulVarMin(1));
      Assert.Equal(50, dimension.GetCumulVarMax(1));

      Domain domain =
          Domain.FromIntervals(new long[][] { new long[] { 15, 20 }, new long[] { 30, 40 } });
      dimension.SetCumulVarDomain(2, domain);
      Assert.Equal(15, dimension.GetCumulVarMin(2));
      Assert.Equal(40, dimension.GetCumulVarMax(2));

      Assert.False(dimension.HasCumulVarSoftUpperBounds());
      Assert.False(dimension.HasCumulVarSoftLowerBounds());
      dimension.SetCumulVarSoftUpperBound(1, 30, 2);
      dimension.SetCumulVarSoftLowerBound(2, 20, 4);
      Assert.True(dimension.HasCumulVarSoftUpperBounds());
      Assert.True(dimension.HasCumulVarSoftLowerBounds());
      Assert.True(dimension.HasCumulVarSoftUpperBound(1));
      Assert.True(dimension.HasCumulVarSoftLowerBound(2));
      Assert.Equal(30, dimension.GetCumulVarSoftUpperBound(1));
      Assert.Equal(2, dimension.GetCumulVarSoftUpperBoundCoefficient(1));
      Assert.Equal(20, dimension.GetCumulVarSoftLowerBound(2));
      Assert.Equal(4, dimension.GetCumulVarSoftLowerBoundCoefficient(2));

      // Verify the cumul domain hole (21..29) is respected when solving.
      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      long cumul2 = solution.Value(dimension.CumulVar(2));
      Assert.True((cumul2 >= 15 && cumul2 <= 20) || (cumul2 >= 30 && cumul2 <= 40));
    }

    [Fact]
    public void TestBreaks() {
      IndexManager manager = new IndexManager(4, 2, 0);
      Model model = new Model(manager);
      int transitIndex = model.RegisterTransitCallback((long from, long to) => 10);
      int preTravel = model.RegisterTransitCallback((long from, long to) => 2);
      int postTravel = model.RegisterTransitCallback((long from, long to) => 3);
      Assert.True(model.AddDimension(transitIndex, 100, 200, true, "time"));
      Dimension dimension = model.GetMutableDimension("time");

      Assert.False(dimension.HasBreakConstraints());
      dimension.InitializeBreaks();
      Assert.True(dimension.HasBreakConstraints());
      IntervalVar breakVar =
          model.solver().MakeFixedDurationIntervalVar(10, 30, 5, false, "break_0");
      dimension.SetBreakIntervalsOfVehicle(new IntervalVar[] { breakVar }, 0, preTravel,
                                           postTravel);
      dimension.SetBreakDistanceDurationOfVehicle(25, 5, 0);

      Assert.Equal(preTravel, dimension.GetPreTravelEvaluatorOfVehicle(0));
      Assert.Equal(postTravel, dimension.GetPostTravelEvaluatorOfVehicle(0));
      Assert.Single(dimension.GetBreakIntervalsOfVehicle(0));
      long[][] distanceDurations = dimension.GetBreakDistanceDurationOfVehicle(0);
      Assert.Single(distanceDurations);
      Assert.Equal(new long[] { 25, 5 }, distanceDurations[0]);
    }

    [Fact]
    public void TestAccessorsAndVariableTransits() {
      IndexManager manager = new IndexManager(4, 2, 0);
      Model model = new Model(manager);
      int transitIndex = model.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(model.AddDimension(transitIndex,
                                     /*slack_max=*/10,
                                     /*capacity=*/100,
                                     /*fix_start_cumul_to_zero=*/true, "time",
                                     /*has_variable_transits=*/true));
      Dimension dimension = model.GetMutableDimension("time");

      Assert.NotNull(dimension.model());
      Assert.Equal(model.nodes(), dimension.model().nodes());
      Assert.Equal("time", dimension.Name());
      Assert.Equal(0, dimension.Index());
      Assert.Null(dimension.BaseDimension());
      Assert.NotEmpty(dimension.FixedTransits());
      Assert.NotEmpty(dimension.VariableTransits());
      Assert.NotNull(dimension.VariableTransitVar(0));

      dimension.SetGlobalSpanCostCoefficient(1);
      Assert.Equal(1, dimension.GetGlobalSpanCostCoefficient());
      model.CloseModelWithParameters(RoutingGlobals.DefaultRoutingSearchParameters());
      Assert.True(dimension.GetGlobalOptimizerOffset() >= 0);
    }

    [Fact]
    public void TestAddNodePrecedence() {
      IndexManager manager = new IndexManager(4, 1, 0);
      Model model = new Model(manager);
      int transitIndex = model.RegisterTransitCallback((long from, long to) => 5);
      model.SetArcCostEvaluatorOfAllVehicles(transitIndex);
      Assert.True(model.AddDimension(transitIndex, 100, 100, true, "time"));
      Dimension dimension = model.GetMutableDimension("time");

      dimension.AddNodePrecedence(2, 1, 10);
      Assignment solution = model.Solve();
      Assert.NotNull(solution);
      Assert.True(solution.Value(dimension.CumulVar(1)) >=
                  solution.Value(dimension.CumulVar(2)) + 10);
    }

    [Fact]
    public void TestSimpleBoundCostsInvalidArguments() {
      BoundCost defaultBoundCost = new BoundCost(/*bound=*/10, /*cost=*/1);
      Assert.Throws<ArgumentException>(() => new SimpleBoundCosts(-1, defaultBoundCost));
      SimpleBoundCosts boundCosts = new SimpleBoundCosts(/*num_bounds=*/2, defaultBoundCost);
      Assert.Throws<ArgumentOutOfRangeException>(() => boundCosts.GetBoundCost(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => boundCosts.GetBoundCost(2));
    }

    [Fact]
    public void TestDimensionArgumentValidation() {
      IndexManager manager = new IndexManager(4, 2, 0);
      Model model = new Model(manager);
      int transitIndex = model.RegisterTransitCallback((long from, long to) => 1);
      Assert.True(model.AddDimension(transitIndex, 10, 100, true, "no_var_transits"));
      Assert.True(model.AddDimension(transitIndex, 10, 100, true, "with_var_transits",
                                     /*has_variable_transits=*/true));
      Dimension dim = model.GetMutableDimension("no_var_transits");
      Dimension varDim = model.GetMutableDimension("with_var_transits");

      int fixedTransitsCount = dim.FixedTransits().Count;
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.FixedTransitVar(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.FixedTransitVar(fixedTransitsCount));

      int varTransitsCount = varDim.VariableTransits().Count;
      Assert.Throws<InvalidOperationException>(() => dim.VariableTransitVar(0));
      Assert.Throws<ArgumentOutOfRangeException>(() => varDim.VariableTransitVar(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => varDim.VariableTransitVar(varTransitsCount));

      Assert.Throws<InvalidOperationException>(() => dim.GetBreakIntervalsOfVehicle(0));
      Assert.Throws<InvalidOperationException>(() => dim.GetBreakDistanceDurationOfVehicle(0));
      Assert.Throws<InvalidOperationException>(() => dim.GetPreTravelEvaluatorOfVehicle(0));
      Assert.Throws<InvalidOperationException>(() => dim.GetPostTravelEvaluatorOfVehicle(0));

      dim.InitializeBreaks();
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetBreakIntervalsOfVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetBreakIntervalsOfVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetBreakDistanceDurationOfVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetBreakDistanceDurationOfVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetPreTravelEvaluatorOfVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetPreTravelEvaluatorOfVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetPostTravelEvaluatorOfVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetPostTravelEvaluatorOfVehicle(2));

      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetSpanUpperBoundForVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetSpanUpperBoundForVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetSpanCostCoefficientForVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetSpanCostCoefficientForVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetSlackCostCoefficientForVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetSlackCostCoefficientForVehicle(2));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetLocalOptimizerOffsetForVehicle(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetLocalOptimizerOffsetForVehicle(2));

      int cumulsCount = dim.Cumuls().Count;
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.HasCumulVarSoftUpperBound(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.HasCumulVarSoftUpperBound(cumulsCount));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetCumulVarSoftUpperBound(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetCumulVarSoftUpperBound(cumulsCount));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     dim.GetCumulVarSoftUpperBoundCoefficient(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => dim.GetCumulVarSoftUpperBoundCoefficient(cumulsCount));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.SetCumulVarSoftUpperBound(-1, 10, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => dim.SetCumulVarSoftUpperBound(cumulsCount, 10, 1));

      Assert.Throws<ArgumentOutOfRangeException>(() => dim.HasCumulVarSoftLowerBound(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.HasCumulVarSoftLowerBound(cumulsCount));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetCumulVarSoftLowerBound(-1));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.GetCumulVarSoftLowerBound(cumulsCount));
      Assert.Throws<ArgumentOutOfRangeException>(() =>
                                                     dim.GetCumulVarSoftLowerBoundCoefficient(-1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => dim.GetCumulVarSoftLowerBoundCoefficient(cumulsCount));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.SetCumulVarSoftLowerBound(-1, 10, 1));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => dim.SetCumulVarSoftLowerBound(cumulsCount, 10, 1));

      Domain validDomain = new Domain(0, 50);
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.SetCumulVarDomain(-1, validDomain));
      Assert.Throws<ArgumentOutOfRangeException>(
          () => dim.SetCumulVarDomain(cumulsCount, validDomain));
      Assert.Throws<InvalidOperationException>(() => dim.ShortestTransitionSlack(0));

      int modelSize = (int)model.Size();
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.AddNodePrecedence(-1, 1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.AddNodePrecedence(modelSize, 1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.AddNodePrecedence(model.End(0), 1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.AddNodePrecedence(1, -1, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.AddNodePrecedence(1, modelSize, 0));
      Assert.Throws<ArgumentOutOfRangeException>(() => dim.AddNodePrecedence(1, model.End(0), 0));

      model.CloseModelWithParameters(RoutingGlobals.DefaultRoutingSearchParameters());
      Assert.Throws<InvalidOperationException>(() => dim.SetCumulVarDomain(0, validDomain));
      Assert.Throws<InvalidOperationException>(() => dim.AddNodePrecedence(1, 2, 0));
    }
  }
}  // namespace Google.OrTools.Tests
