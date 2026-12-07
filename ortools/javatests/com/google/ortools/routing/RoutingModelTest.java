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

package com.google.ortools.routing;

import static com.google.common.truth.Truth.assertThat;
import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import com.google.auto.value.AutoValue;
import com.google.ortools.Loader;
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.IntVar;
import com.google.ortools.constraintsolver.SubSolverStatistics;
import com.google.ortools.routing.FirstSolutionStrategy;
import com.google.ortools.routing.IteratedLocalSearchParameters;
import com.google.ortools.routing.LocalSearchMetaheuristic;
import com.google.ortools.routing.RoutingModelParameters;
import com.google.ortools.routing.RoutingSearchParameters;
import com.google.ortools.routing.RoutingSearchStatus;
import com.google.ortools.util.Domain;
import com.google.protobuf.Duration;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.LongBinaryOperator;
import java.util.function.LongUnaryOperator;
import org.junit.jupiter.api.BeforeEach;
import org.junit.jupiter.api.Test;

/** Tests the Routing java interface. */
public final class RoutingModelTest {
  @AutoValue
  abstract static class Location {
    static Location create(int latitude, int longitude) {
      return new AutoValue_RoutingModelTest_Location(latitude, longitude);
    }

    abstract int latitude();

    abstract int longitude();
  }

  private ArrayList<Location> coordinates;

  @BeforeEach
  public void setUp() {
    Loader.loadNativeLibraries();
    coordinates = new ArrayList<>();
    coordinates.add(Location.create(0, 0));
    coordinates.add(Location.create(-1, 0));
    coordinates.add(Location.create(-1, 2));
    coordinates.add(Location.create(2, 1));
    coordinates.add(Location.create(1, 0));
  }

  public LongBinaryOperator createManhattanCostCallback(IndexManager manager) {
    return (long i, long j) -> {
      final int firstIndex = manager.indexToNode(i);
      final int secondIndex = manager.indexToNode(j);
      final Location firstCoordinate = coordinates.get(firstIndex);
      final Location secondCoordinate = coordinates.get(secondIndex);
      return (long) Math.abs(firstCoordinate.latitude() - secondCoordinate.latitude())
          + Math.abs(firstCoordinate.longitude() - secondCoordinate.longitude());
    };
  }

  public LongUnaryOperator createUnaryCostCallback(IndexManager manager) {
    return (long fromIndex) -> {
      final int fromNode = manager.indexToNode(fromIndex);
      final Location firstCoordinate = coordinates.get(fromNode);
      return (long) Math.abs(firstCoordinate.latitude()) + Math.abs(firstCoordinate.longitude());
    };
  }

  public LongBinaryOperator createReturnOneCallback() {
    return (long unusedI, long unusedJ) -> 1;
  }

  @Test
  public void testRoutingModel_checkGlobalRefGuard() {
    for (int i = 0; i < 500; ++i) {
      final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
      assertNotNull(manager);
      final Model model = new Model(manager);
      assertNotNull(model);
      LongBinaryOperator transit = (long fromIndex, long toIndex) -> {
        final int fromNode = manager.indexToNode(fromIndex);
        final int toNode = manager.indexToNode(toIndex);
        return (long) Math.abs(toNode - fromNode);
      };
      final int unused = model.registerTransitCallback(transit);
      System.gc(); // model should keep alive the callback
    }
  }

  @Test
  public void testRoutingModel() {
    final IndexManager manager = new IndexManager(42, 3, new int[] {1, 2, 3}, new int[] {4, 5, 6});
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    for (int i = 0; i < manager.getNumberOfVehicles(); ++i) {
      assertEquals(i + 1, manager.indexToNode(model.start(i)));
      assertEquals(i + 4, manager.indexToNode(model.end(i)));
    }
  }

  @Test
  public void testRoutingModelParameters() {
    final RoutingModelParameters parameters = Globals.defaultRoutingModelParameters();
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager, parameters);
    assertNotNull(model);
    assertEquals(1, model.vehicles());
  }

  @Test
  public void testRoutingModel_solveWithParameters() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final RoutingSearchParameters parameters = Globals.defaultRoutingSearchParameters();
    final LongBinaryOperator callback = createManhattanCostCallback(manager);
    final int cost = model.registerTransitCallback(callback);
    System.gc();
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    Assignment solution = model.solveWithParameters(parameters);
    assertEquals(10, solution.objectiveValue());
    solution = model.solveFromAssignmentWithParameters(solution, parameters);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_costsAndSolve() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(5, model.nodes());
    final LongBinaryOperator callback = createManhattanCostCallback(manager);
    final int cost = model.registerTransitCallback(callback);
    System.gc();
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_matrixTransitOwnership() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(5, model.nodes());
    final long[][] matrix = {
        {0, 1, 3, 3, 1},
        {1, 0, 2, 4, 2},
        {3, 2, 0, 4, 4},
        {3, 4, 4, 0, 2},
        {1, 2, 4, 2, 0},
    };
    final int cost = model.registerTransitMatrix(matrix);
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_transitCallbackOwnership() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(5, model.nodes());
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_lambdaTransitCallbackOwnership() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(5, model.nodes());
    final int cost = model.registerTransitCallback((long fromIndex, long toIndex) -> {
      final int fromNode = manager.indexToNode(fromIndex);
      final int toNode = manager.indexToNode(toIndex);
      return (long) Math.abs(toNode - fromNode);
    });
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(8, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_unaryTransitVectorOwnership() {
    final IndexManager manager = new IndexManager(10, 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(10, model.nodes());
    final long[] vector = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    final int cost = model.registerUnaryTransitVector(vector);
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(45, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_unaryTransitCallbackOwnership() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(5, model.nodes());
    final int cost = model.registerUnaryTransitCallback(createUnaryCostCallback(manager));
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(8, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_lambdaUnaryTransitCallbackOwnership() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(5, model.nodes());
    final int cost = model.registerUnaryTransitCallback((long fromIndex) -> {
      final int fromNode = manager.indexToNode(fromIndex);
      return (long) Math.abs(fromNode);
    });
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_routesToAssignment() {
    final int vehicles = coordinates.size() - 1;
    final IndexManager manager = new IndexManager(coordinates.size(), vehicles, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    model.closeModel();
    long[][] routes = new long[vehicles][];
    for (int i = 0; i < vehicles; ++i) {
      // Each route has a single node
      routes[i] = new long[1];
      routes[i][0] = manager.nodeToIndex(i + 1);
    }
    Assignment assignment = new Assignment(model.solver());
    assertTrue(model.routesToAssignment(routes, false, true, assignment));
    for (int i = 0; i < vehicles; ++i) {
      assertEquals(assignment.value(model.nextVar(model.start(i))), i + 1);
      assertEquals(assignment.value(model.nextVar(i + 1)), model.end(i));
    }
  }

  @Test
  public void testRoutingModel_addDisjunction() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator callback = createManhattanCostCallback(manager);
    final int cost = model.registerTransitCallback(callback);
    model.setArcCostEvaluatorOfAllVehicles(cost);

    int[] a = new int[2];
    a[0] = 2;
    a[1] = 3;
    int[] b = new int[1];
    b[0] = 1;
    int[] c = new int[1];
    c[0] = 4;
    int unused = model.addDisjunction(manager.nodesToIndices(a));
    unused = model.addDisjunction(manager.nodesToIndices(b));
    unused = model.addDisjunction(manager.nodesToIndices(c));

    Assignment solution = model.solve(null);
    assertEquals(8, solution.objectiveValue());
  }

  @Test
  public void testAllowedVehicles() {
    final IndexManager manager = new IndexManager(2, 2, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);

    // out of range vehicle index is allowed.
    model.setAllowedVehiclesForIndex(new int[] {13}, 1);
    assertFalse(model.isVehicleAllowedForIndex(0, 1));
    assertFalse(model.isVehicleAllowedForIndex(1, 1));
    assertTrue(model.isVehicleAllowedForIndex(13, 1));

    // empty array means any vehicles are allowed.
    model.setAllowedVehiclesForIndex(new int[] {}, 1);
    assertTrue(model.isVehicleAllowedForIndex(0, 1));
    assertTrue(model.isVehicleAllowedForIndex(1, 1));
    assertTrue(model.isVehicleAllowedForIndex(42, 1));

    // only allow first vehicle for node 1.
    model.setAllowedVehiclesForIndex(new int[] {0}, 1);
    assertTrue(model.isVehicleAllowedForIndex(0, 1));
    assertFalse(model.isVehicleAllowedForIndex(1, 1));
    assertFalse(model.isVehicleAllowedForIndex(2, 1));

    final Assignment solution = model.solve(null);
    assertNotNull(solution);
    assertEquals(1, solution.value(model.nextVar(model.start(0))));
    assertEquals(2, model.getVehicleClassesCount());
  }

  @Test
  public void testRoutingModel_addConstantDimension() {
    final IndexManager manager = new IndexManager(10, 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(10, model.nodes());
    final IntBoolPair pair = model.addConstantDimension(
        1, /* capacity= */ 100, /* fix_start_cumul_to_zero= */ true, "Dimension");
    assertEquals(1, pair.getFirst());
    assertTrue(pair.getSecond());
    Dimension dimension = model.getMutableDimension("Dimension");
    dimension.setSpanCostCoefficientForAllVehicles(2);

    RoutingSearchParameters searchParameters =
        Globals.defaultRoutingSearchParameters()
            .toBuilder()
            .setTimeLimit(Duration.newBuilder().setSeconds(10))
            .build();

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solveWithParameters(searchParameters);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(20, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_addVectorDimension() {
    final IndexManager manager = new IndexManager(10, 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(10, model.nodes());
    final long[] vector = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
    final IntBoolPair pair = model.addVectorDimension(
        vector, /* capacity= */ 100, /* fix_start_cumul_to_zero= */ true, "Dimension");
    assertEquals(1, pair.getFirst());
    assertTrue(pair.getSecond());
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(pair.getFirst());

    RoutingSearchParameters searchParameters =
        Globals.defaultRoutingSearchParameters()
            .toBuilder()
            .setTimeLimit(Duration.newBuilder().setSeconds(10))
            .build();

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solveWithParameters(searchParameters);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(45, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_addMatrixDimension() {
    final IndexManager manager = new IndexManager(5, 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    assertEquals(5, model.nodes());
    final long[][] matrix = {
        {0, 1, 3, 3, 1},
        {1, 0, 2, 4, 2},
        {3, 2, 0, 4, 4},
        {3, 4, 4, 0, 2},
        {1, 2, 4, 2, 0},
    };
    final IntBoolPair pair = model.addMatrixDimension(
        matrix, /* capacity= */ 100, /* fix_start_cumul_to_zero= */ true, "Dimension");
    assertEquals(1, pair.getFirst());
    assertTrue(pair.getSecond());
    System.gc(); // model should keep alive the callback
    model.setArcCostEvaluatorOfAllVehicles(pair.getFirst());

    final RoutingSearchParameters searchParameters =
        Globals.defaultRoutingSearchParameters()
            .toBuilder()
            .setTimeLimit(Duration.newBuilder().setSeconds(10))
            .build();

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solveWithParameters(searchParameters);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_addDimension() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator manhattanCostCallback = createManhattanCostCallback(manager);
    final int cost = model.registerTransitCallback(manhattanCostCallback);
    model.setArcCostEvaluatorOfAllVehicles(cost);

    final LongBinaryOperator transit = (long firstIndex, long secondIndex) -> {
      int firstNode = manager.indexToNode(firstIndex);
      int secondNode = manager.indexToNode(secondIndex);
      if (firstNode >= coordinates.size()) {
        firstNode = 0;
      }
      if (secondNode >= coordinates.size()) {
        secondNode = 0;
      }
      long distanceTime = manhattanCostCallback.applyAsLong(firstIndex, secondIndex) * 10;
      long visitingTime = 1;
      return distanceTime + visitingTime;
    };
    assertTrue(
        model.addDimension(model.registerTransitCallback(transit), 1000, 1000, true, "time"));
    Dimension dimension = model.getMutableDimension("time");

    for (int i = 1; i < coordinates.size(); i++) {
      int[] a = new int[1];
      a[0] = i;
      int unused = model.addDisjunction(manager.nodesToIndices(a), 10);

      dimension.cumulVar(i).setMin(0);
      dimension.cumulVar(i).setMax(40);
    }

    RoutingSearchParameters searchParameters =
        Globals.defaultRoutingSearchParameters()
            .toBuilder()
            .setTimeLimit(Duration.newBuilder().setSeconds(10))
            .build();

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    Assignment solution = model.solveWithParameters(searchParameters);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    solution = model.solve(solution);
    assertNotNull(solution);
    assertTrue(solution.objectiveValue() >= 24 && solution.objectiveValue() <= 30);
    for (long i = 1; i < coordinates.size(); i++) {
      assertTrue(
          solution.min(dimension.cumulVar(i)) >= 0 && solution.max(dimension.cumulVar(i)) <= 40);
    }
  }

  @Test
  public void testRoutingModel_dimensionVehicleSpanCost() {
    final IndexManager manager = new IndexManager(2, 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator callback = createReturnOneCallback();
    assertTrue(
        model.addDimension(model.registerTransitCallback(callback), 1000, 1000, true, "time"));
    Dimension dimension = model.getMutableDimension("time");
    dimension.cumulVar(1).setMin(10);
    dimension.setSpanCostCoefficientForAllVehicles(2);
    assertEquals(2, dimension.getSpanCostCoefficientForVehicle(0));

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_OPTIMAL, model.status());
    assertNotNull(solution);
    assertEquals(2 * (10 + 1), solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_dimensionGlobalSpanCost() {
    final IndexManager manager = new IndexManager(3, 2, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator callback = createReturnOneCallback();
    assertTrue(
        model.addDimension(model.registerTransitCallback(callback), 1000, 1000, false, "time"));
    Dimension timeDimension = model.getMutableDimension("time");
    timeDimension.cumulVar(1).setMin(10);
    model.vehicleVar(1).setValue(0);
    timeDimension.cumulVar(2).setMax(2);
    model.vehicleVar(2).setValue(1);
    timeDimension.setGlobalSpanCostCoefficient(2);
    assertEquals(2, timeDimension.getGlobalSpanCostCoefficient());

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_SUCCESS, model.status());
    assertNotNull(solution);
    assertEquals(2 * (11 - 1), solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_cumulVarSoftUpperBound() {
    final IndexManager manager = new IndexManager(2, 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator callback = createReturnOneCallback();
    assertTrue(
        model.addDimension(model.registerTransitCallback(callback), 1000, 1000, false, "time"));
    Dimension dimension = model.getMutableDimension("time");
    assertEquals(1000, dimension.getCumulVarSoftUpperBound(1));
    assertEquals(0, dimension.getCumulVarSoftUpperBoundCoefficient(1));
    dimension.setCumulVarSoftUpperBound(1, 5, 1);
    assertEquals(5, dimension.getCumulVarSoftUpperBound(1));
    assertEquals(1, dimension.getCumulVarSoftUpperBoundCoefficient(1));
  }

  @Test
  public void testRoutingModel_addDimensionWithVehicleCapacity() {
    final IndexManager manager = new IndexManager(1, 3, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator callback = createReturnOneCallback();
    final long[] capacity = {5, 6, 7};
    assertTrue(model.addDimensionWithVehicleCapacity(
        model.registerTransitCallback(callback), 1000, capacity, false, "dim"));
    Dimension dimension = model.getMutableDimension("dim");

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_OPTIMAL, model.status());
    assertNotNull(solution);
    for (int vehicle = 0; vehicle < 3; ++vehicle) {
      assertEquals(vehicle + 4, solution.max(dimension.cumulVar(model.start(vehicle))));
      assertEquals(vehicle + 5, solution.max(dimension.cumulVar(model.end(vehicle))));
    }
  }

  @Test
  public void testRoutingModel_addDimensionWithVehicleTransits() {
    final IndexManager manager = new IndexManager(1, 3, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator[] callbacks = new LongBinaryOperator[3];
    int[] transits = new int[3];
    for (int i = 0; i < 3; ++i) {
      final int value = i + 1;
      callbacks[i] = (long unusedFirstIndex, long unusedSecondIndex) -> value;
      transits[i] = model.registerTransitCallback(callbacks[i]);
    }
    long capacity = 5;
    assertTrue(model.addDimensionWithVehicleTransits(transits, 1000, capacity, false, "dim"));
    Dimension dimension = model.getMutableDimension("dim");

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_OPTIMAL, model.status());
    assertNotNull(solution);
    for (int vehicle = 0; vehicle < 3; ++vehicle) {
      assertEquals(
          capacity - (vehicle + 1), solution.max(dimension.cumulVar(model.start(vehicle))));
      assertEquals(capacity, solution.max(dimension.cumulVar(model.end(vehicle))));
    }
  }

  @Test
  public void testRoutingModel_addDimensionWithVehicleTransitAndCapacity() {
    final IndexManager manager = new IndexManager(1, 3, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator[] callbacks = new LongBinaryOperator[3];
    final int[] transits = new int[3];
    for (int i = 0; i < 3; ++i) {
      final int value = i + 1;
      callbacks[i] = (long unusedFirstIndex, long unusedSecondIndex) -> value;
      transits[i] = model.registerTransitCallback(callbacks[i]);
    }
    long[] capacity = new long[3];
    for (int i = 0; i < 3; ++i) {
      capacity[i] = i + 5L;
    }
    assertTrue(
        model.addDimensionWithVehicleTransitAndCapacity(transits, 1000, capacity, false, "dim"));
    final Dimension dimension = model.getMutableDimension("dim");

    assertEquals(RoutingSearchStatus.Value.ROUTING_NOT_SOLVED, model.status());
    final Assignment solution = model.solve(null);
    assertEquals(RoutingSearchStatus.Value.ROUTING_OPTIMAL, model.status());
    assertNotNull(solution);
    for (int vehicle = 0; vehicle < 3; ++vehicle) {
      assertEquals(4, solution.max(dimension.cumulVar(model.start(vehicle))));
      assertEquals(vehicle + 5, solution.max(dimension.cumulVar(model.end(vehicle))));
    }
  }

  @Test
  public void testRoutingModel_intVarVectorGetter() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final LongBinaryOperator manhattanCostCallback = createManhattanCostCallback(manager);
    final int cost = model.registerTransitCallback(manhattanCostCallback);
    model.setArcCostEvaluatorOfAllVehicles(cost);

    final LongBinaryOperator transit = (long firstIndex, long secondIndex) -> {
      int firstNode = manager.indexToNode(firstIndex);
      int secondNode = manager.indexToNode(secondIndex);
      if (firstNode >= coordinates.size()) {
        firstNode = 0;
      }
      if (secondNode >= coordinates.size()) {
        secondNode = 0;
      }
      long distanceTime = manhattanCostCallback.applyAsLong(firstIndex, secondIndex) * 10;
      long visitingTime = 1;
      return distanceTime + visitingTime;
    };
    assertTrue(
        model.addDimension(model.registerTransitCallback(transit), 1000, 1000, true, "time"));
    Dimension timeDimension = model.getMutableDimension("time");
    IntVar[] cumuls = timeDimension.cumuls();
    assertThat(cumuls).isNotEmpty();
    IntVar[] transits = timeDimension.transits();
    assertThat(transits).isNotEmpty();
    IntVar[] slacks = timeDimension.slacks();
    assertThat(slacks).isNotEmpty();
    IntVar[] nexts = model.nexts();
    assertThat(nexts).isNotEmpty();
    IntVar[] vehicleVars = model.vehicleVars();
    assertThat(vehicleVars).isNotEmpty();
  }

  @Test
  public void testRoutingModel_constantsAndEnums() {
    assertThat(Model.getKNoPenalty()).isLessThan(0);
    assertThat(Model.getKNoDisjunction()).isLessThan(0);
    assertThat(Model.getKNoDimension()).isLessThan(0);

    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int posEval = model.registerTransitCallback(
        createManhattanCostCallback(manager), Model.kTransitEvaluatorSignPositiveOrZero);
    final int negEval = model.registerUnaryTransitCallback(
        (long idx) -> - 1L, Model.kTransitEvaluatorSignNegativeOrZero);
    final int unkEval = model.registerTransitCallback(
        createReturnOneCallback(), Model.kTransitEvaluatorSignUnknown);
    assertThat(posEval).isAtLeast(0);
    assertThat(negEval).isAtLeast(0);
    assertThat(unkEval).isAtLeast(0);
    model.setArcCostEvaluatorOfAllVehicles(posEval);
    final Assignment solution = model.solve();
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_cancelSearch() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    model.setArcCostEvaluatorOfAllVehicles(cost);

    final AtomicInteger solutionCount = new AtomicInteger(0);
    model.addAtSolutionCallback(() -> {
      solutionCount.incrementAndGet();
      model.cancelSearch();
    });

    final RoutingSearchParameters parameters =
        Globals.defaultRoutingSearchParameters()
            .toBuilder()
            .setLocalSearchMetaheuristic(LocalSearchMetaheuristic.Value.GUIDED_LOCAL_SEARCH)
            .setTimeLimit(Duration.newBuilder().setSeconds(30))
            .build();
    final Assignment solution = model.solveWithParameters(parameters);
    assertNotNull(solution);
    assertEquals(1, solutionCount.get());
  }

  @Test
  public void testRoutingModel_vehicleUsedWhenEmpty() {
    final IndexManager manager = new IndexManager(3, 2, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback((long from, long to) -> 5);
    model.setArcCostEvaluatorOfAllVehicles(cost);
    // Force all customer nodes onto vehicle 1 so vehicle 0 stays empty.
    model.setAllowedVehiclesForIndex(new int[] {1}, 1);
    model.setAllowedVehiclesForIndex(new int[] {1}, 2);

    assertFalse(model.isVehicleUsedWhenEmpty(0));
    assertFalse(model.isVehicleUsedWhenEmpty(1));
    model.setVehicleUsedWhenEmpty(true, 0);
    assertTrue(model.isVehicleUsedWhenEmpty(0));
    assertFalse(model.isVehicleUsedWhenEmpty(1));
    assertNotNull(model.vehicleRouteConsideredVar(0));
    model.addToAssignment(model.vehicleRouteConsideredVar(0));
    model.addToAssignment(model.vehicleRouteConsideredVar(1));

    final Assignment solution = model.solve();
    assertNotNull(solution);
    assertFalse(model.isVehicleUsed(solution, 0));
    assertTrue(model.isVehicleUsed(solution, 1));
    assertEquals(1, solution.value(model.vehicleRouteConsideredVar(0)));
    assertEquals(1, solution.value(model.vehicleRouteConsideredVar(1)));
  }

  @Test
  public void testRoutingModel_parametersAndIteratedLocalSearch() {
    final RoutingSearchParameters defaultParams = Globals.defaultRoutingSearchParameters();
    assertThat(Globals.findErrorsInRoutingSearchParameters(defaultParams)).isEmpty();

    final RoutingSearchParameters invalidParams =
        defaultParams.toBuilder().setSolutionLimit(-1).build();
    assertThat(Globals.findErrorsInRoutingSearchParameters(invalidParams)).isNotEmpty();

    final IteratedLocalSearchParameters recommendedIls =
        Globals.recommendedIteratedLocalSearchParameters();
    assertNotNull(recommendedIls);
    assertThat(Globals.findErrorsInIteratedLocalSearchParameters(recommendedIls)).isEmpty();

    final IteratedLocalSearchParameters emptyIls =
        IteratedLocalSearchParameters.getDefaultInstance();
    assertThat(Globals.findErrorsInIteratedLocalSearchParameters(emptyIls)).isNotEmpty();

    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    model.setArcCostEvaluatorOfAllVehicles(cost);

    final RoutingSearchParameters ilsSearchParams =
        defaultParams.toBuilder()
            .setIteratedLocalSearchParameters(recommendedIls)
            .setSolutionLimit(5)
            .setTimeLimit(Duration.newBuilder().setSeconds(5))
            .build();
    final Assignment solution = model.solveWithIteratedLocalSearch(ilsSearchParams);
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
  }

  @Test
  public void testRoutingModel_callbacksHintsAndFinalizers() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    model.setArcCostEvaluatorOfAllVehicles(cost);
    assertTrue(model.addDimension(cost, 100, 100, false, "time"));
    final Dimension timeDim = model.getMutableDimension("time");

    final AtomicInteger enterCount = new AtomicInteger(0);
    final AtomicInteger resetCount = new AtomicInteger(0);
    model.addEnterSearchCallback(enterCount::incrementAndGet);
    model.addRestoreDimensionValuesResetCallback(resetCount::incrementAndGet);

    model.addWeightedVariableMinimizedByFinalizer(timeDim.cumulVar(model.end(0)), 2);
    model.addWeightedVariableMaximizedByFinalizer(timeDim.cumulVar(model.start(0)), 1);
    model.addWeightedVariableTargetToFinalizer(timeDim.cumulVar(1), 5, 3);

    assertNull(model.getFirstSolutionHint());
    final Assignment firstSolution = model.solve();
    assertNotNull(firstSolution);
    assertThat(enterCount.get()).isAtLeast(1);

    model.setFirstSolutionHint(firstSolution);
    assertNotNull(model.getFirstSolutionHint());
    final Assignment hintedSolution =
        model.solveWithParameters(Globals.defaultRoutingSearchParameters()
                .toBuilder()
                .setFirstSolutionStrategy(FirstSolutionStrategy.Value.LOCAL_CHEAPEST_INSERTION)
                .build());
    assertNotNull(hintedSolution);
    assertEquals(10, hintedSolution.objectiveValue());
    assertThat(resetCount.get()).isAtLeast(0);
  }

  @Test
  public void testRoutingModel_vehicleLimitsClassesAndMetadata() {
    final IndexManager manager = new IndexManager(5, 3, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    model.setArcCostEvaluatorOfAllVehicles(cost);

    model.setMaximumNumberOfActiveVehicles(2);
    assertEquals(2, model.getMaximumNumberOfActiveVehicles());

    for (int v = 0; v < 3; ++v) {
      assertEquals(v, model.vehicleIndex(model.start(v)));
      assertEquals(v, model.vehicleIndex(model.end(v)));
    }
    assertEquals(-1, model.vehicleIndex(1));

    final PathsMetadata fromManager = new PathsMetadata(manager);
    final PathsMetadata fromModel = model.getPathsMetadata();
    assertEquals(3, fromManager.numPaths());
    assertEquals(3, fromModel.numPaths());
    assertTrue(fromModel.isStart(fromModel.start(0)));
    assertTrue(fromModel.isEnd(fromModel.end(0)));
    assertEquals(0, fromModel.getPath(fromModel.start(0)));
    assertArrayEquals(fromManager.starts(), fromModel.starts());
    assertArrayEquals(fromManager.ends(), fromModel.ends());
    assertArrayEquals(fromManager.paths(), fromModel.paths());

    model.closeModel();
    final int vc = model.getVehicleClassIndexOfVehicle(0);
    assertThat(model.getVehicleOfClass(vc)).isAtLeast(0);
    final int[] sameClass = model.getVehiclesOfSameClass(model.start(0));
    assertThat(sameClass).hasLength(3);
    final long[][] sameClassArcs = model.getSameVehicleClassArcs(model.start(0), 1);
    assertThat(sameClassArcs).hasLength(3);
    for (long[] arc : sameClassArcs) {
      assertThat(arc).hasLength(2);
      assertEquals(1, arc[1]);
    }

    final Model.VehicleTypeContainer vtc = model.getVehicleTypeContainer();
    assertNotNull(vtc);
    assertEquals(1, vtc.numTypes());
    assertEquals(0, vtc.type(0));
    assertThat(vtc.getTypeIndexOfVehicle()).hasLength(3);
    assertThat(vtc.getVehiclesPerVehicleClass()).hasLength(1);
    assertThat(vtc.getVehiclesPerVehicleClass()[0]).hasLength(3);
  }

  @Test
  public void testRoutingModel_dimensionsAndOptimizers() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int binaryCost = model.registerTransitCallback(createManhattanCostCallback(manager));
    final int unaryDemand = model.registerUnaryTransitVector(new long[] {0, 1, 1, 1, 1});
    model.setArcCostEvaluatorOfAllVehicles(binaryCost);
    assertTrue(model.addDimension(binaryCost, 100, 100, false, "time"));
    assertTrue(model.addDimension(unaryDemand, 0, 10, true, "capacity"));

    final Dimension timeDim = model.getMutableDimension("time");
    timeDim.setSpanCostCoefficientForAllVehicles(1);
    timeDim.setCumulVarSoftUpperBound(1, 5, 2);

    assertThat(Arrays.asList(model.getAllDimensionNames())).containsExactly("time", "capacity");
    assertThat(model.getDimensions()).hasLength(2);
    assertThat(model.getDimensionsWithSoftOrSpanCosts()).hasLength(1);
    assertEquals("time", model.getDimensionsWithSoftOrSpanCosts()[0].name());
    assertThat(model.getUnaryDimensions()).hasLength(1);
    assertEquals("capacity", model.getUnaryDimensions()[0].name());

    final Assignment solution = model.solve();
    assertNotNull(solution);
    assertTrue(model.hasLocalCumulOptimizer(timeDim));
    assertFalse(model.hasGlobalCumulOptimizer(timeDim));
    assertThat(model.getDimensionsWithLocalCumulOptimizers()).hasLength(1);
    assertThat(model.getDimensionsWithGlobalCumulOptimizers()).isEmpty();

    final Assignment packed = model.packCumulsOfOptimizerDimensionsFromAssignment(
        solution, java.time.Duration.ofSeconds(5));
    assertNotNull(packed);

    final SubSolverStatistics stats = model.getSubSolverStatistics();
    assertNotNull(stats);
    assertThat(stats.getNumGlopCallsInLpScheduling()).isGreaterThan(0);
  }

  @Test
  public void testRoutingModel_disjunctionsPickupsDeliveriesAndSameVehicleActivity() {
    final IndexManager manager = new IndexManager(6, 2, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createReturnOneCallback());
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertFalse(model.hasHardDisjunctions());
    final int hardDisj = model.addDisjunction(new long[] {1, 2});
    assertTrue(model.hasHardDisjunctions());
    assertArrayEquals(new long[] {1, 2}, model.getDisjunctionNodeIndices(hardDisj));

    final long[][] perfectBinary = model.getPerfectBinaryDisjunctions();
    assertThat(perfectBinary).hasLength(1);
    assertArrayEquals(new long[] {1, 2}, perfectBinary[0]);

    model.addPickupAndDelivery(3, 4);
    assertTrue(model.isPickup(3));
    assertFalse(model.isDelivery(3));
    assertTrue(model.isDelivery(4));
    assertFalse(model.isPickup(4));

    final Model.PickupDeliveryPosition pickupPos = model.getPickupPosition(3);
    assertNotNull(pickupPos);
    assertEquals(0, pickupPos.getPdPairIndex());
    assertEquals(0, pickupPos.getAlternativeIndex());
    assertNull(model.getPickupPosition(4));

    final Model.PickupDeliveryPosition deliveryPos = model.getDeliveryPosition(4);
    assertNotNull(deliveryPos);
    assertEquals(0, deliveryPos.getPdPairIndex());
    assertEquals(0, deliveryPos.getAlternativeIndex());
    assertNull(model.getDeliveryPosition(3));

    assertEquals(
        Long.valueOf(4L), model.getFirstMatchingPickupDeliverySibling(3, (long idx) -> idx == 4));
    assertNull(model.getFirstMatchingPickupDeliverySibling(3, (long idx) -> idx == 5));

    model.addSoftSameVehicleConstraint(new long[] {3, 5}, 100);
    assertEquals(1, model.getNumberOfSoftSameVehicleConstraints());
    assertArrayEquals(new long[] {3, 5}, model.getSoftSameVehicleIndices(0));
    assertEquals(100, model.getSoftSameVehicleCost(0));

    model.solver().addConstraint(
        model.solver().makeEquality(model.vehicleVar(3), model.vehicleVar(4)));
    final int optDisj3 = model.addDisjunction(new long[] {3}, 1000);
    final int optDisj4 = model.addDisjunction(new long[] {4}, 1000);
    assertTrue(optDisj3 >= 0 && optDisj4 >= 0);
    model.addSameActivityGroup(new int[] {3, 4});

    model.closeModel();
    final int[] sameVeh = model.getSameVehicleIndicesOfIndex(3);
    assertThat(sameVeh.length).isAtLeast(2);

    assertThat(model.getSameActivityGroupsCount()).isGreaterThan(0);
    assertEquals(model.size(), model.getSameActivityGroups().length);
    final int group3 = model.getSameActivityGroupOfIndex(3);
    assertEquals(group3, model.getSameActivityGroupOfIndex(4));
    assertArrayEquals(
        model.getSameActivityIndicesOfGroup(group3), model.getSameActivityIndicesOfIndex(3));
    assertThat(model.getSameActivityIndicesOfGroup(group3)).hasLength(2);
  }

  @Test
  public void testRoutingModel_visitTypesAndRegulations() {
    final IndexManager manager = new IndexManager(6, 2, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createReturnOneCallback());
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertFalse(model.hasTypeRegulations());
    model.setVisitType(1, 0, Model.TYPE_ADDED_TO_VEHICLE);
    model.setVisitType(2, 1, Model.TYPE_ADDED_TO_VEHICLE);
    model.setVisitType(3, 2, Model.ADDED_TYPE_REMOVED_FROM_VEHICLE);
    model.setVisitType(4, 0, Model.TYPE_ADDED_TO_VEHICLE);
    model.setVisitType(5, 1, Model.ADDED_TYPE_REMOVED_FROM_VEHICLE);
    model.addPickupAndDelivery(4, 5);

    assertEquals(Model.TYPE_ADDED_TO_VEHICLE, model.getVisitTypePolicy(1));
    assertEquals(Model.ADDED_TYPE_REMOVED_FROM_VEHICLE, model.getVisitTypePolicy(3));

    model.addHardTypeIncompatibility(0, 1);
    model.addTemporalTypeIncompatibility(1, 2);
    model.addSameVehicleRequiredTypeAlternatives(2, new int[] {0});
    model.addRequiredTypeAlternativesWhenAddingType(1, new int[] {0});
    model.addRequiredTypeAlternativesWhenRemovingType(2, new int[] {0});

    assertTrue(model.hasTypeRegulations());
    model.closeModel();
    assertArrayEquals(new int[] {1}, model.getHardTypeIncompatibilitiesOfType(0));
    assertArrayEquals(new int[] {2}, model.getTemporalTypeIncompatibilitiesOfType(1));
    assertArrayEquals(new int[][] {{0}}, model.getSameVehicleRequiredTypeAlternativesOfType(2));
    assertArrayEquals(new int[][] {{0}}, model.getRequiredTypeAlternativesWhenAddingType(1));
    assertArrayEquals(new int[][] {{0}}, model.getRequiredTypeAlternativesWhenRemovingType(2));
    assertArrayEquals(new int[] {1}, model.getSingleNodesOfType(0));
    assertArrayEquals(new int[] {0}, model.getPairIndicesOfType(0));

    final TypeIncompatibilityChecker incompChecker = new TypeIncompatibilityChecker(model, true);
    final TypeRequirementChecker reqChecker = new TypeRequirementChecker(model);
    final TypeRegulationsConstraint constraint = new TypeRegulationsConstraint(model);
    assertNotNull(incompChecker);
    assertNotNull(reqChecker);
    assertNotNull(constraint);

    assertThat(ModelVisitor.getKLightElement()).isNotEmpty();
    assertThat(ModelVisitor.getKLightElement2()).isNotEmpty();
    assertThat(ModelVisitor.getKRemoveValues()).isNotEmpty();
  }

  @Test
  public void testRoutingModel_resourceGroups() {
    final IndexManager manager = new IndexManager(4, 2, 0);
    final Model model = new Model(manager);
    final int timeCb = model.registerTransitCallback((long from, long to) -> 5);
    model.setArcCostEvaluatorOfAllVehicles(timeCb);
    assertTrue(model.addDimension(timeCb, 100, 100, false, "time"));
    final Dimension timeDim = model.getMutableDimension("time");

    final Model.ResourceGroup rg = model.addResourceGroup();
    assertNotNull(rg);
    assertEquals(0, rg.index());

    final Model.ResourceGroup.Attributes attrs0 = new Model.ResourceGroup.Attributes(
        new Domain(0, 10), new Domain(0, 50), /* span_upper_bound= */ 40, /* fixed_cost= */ 5);
    assertEquals(0, attrs0.startDomain().min());
    assertEquals(10, attrs0.startDomain().max());
    assertEquals(50, attrs0.endDomain().max());
    assertEquals(40, attrs0.spanUpperBound());
    assertEquals(5, attrs0.fixedCost());

    final Model.ResourceGroup.Attributes attrs1 =
        new Model.ResourceGroup.Attributes(new Domain(0, 20), new Domain(0, 60));
    assertEquals(0, rg.addResource(attrs0, timeDim));
    assertEquals(1, rg.addResource(attrs1, timeDim));
    assertEquals(2, rg.size());

    rg.notifyVehicleRequiresAResource(0);
    rg.notifyVehicleRequiresAResource(1);
    assertTrue(rg.vehicleRequiresAResource(0));
    assertArrayEquals(new int[] {0, 1}, rg.getVehiclesRequiringAResource());

    rg.setAllowedResourcesForVehicle(0, new int[] {0});
    assertTrue(rg.isResourceAllowedForVehicle(0, 0));
    assertFalse(rg.isResourceAllowedForVehicle(1, 0));
    rg.clearAllowedResourcesForVehicle(0);
    assertTrue(rg.isResourceAllowedForVehicle(1, 0));

    assertThat(model.getResourceGroups()).hasLength(1);
    assertEquals(0, model.getResourceGroup(0).index());

    final Assignment solution = model.solve();
    assertNotNull(solution);
    assertEquals(0, model.getDimensionResourceGroupIndex(timeDim));
    assertArrayEquals(new int[] {0}, model.getDimensionResourceGroupIndices(timeDim));
    assertNotNull(model.resourceVar(0, 0));
    assertThat(model.resourceVars(0)).hasLength(2);
  }

  @Test
  public void testRoutingModel_pathEnergyAndRouteConstraints() {
    // Test SetPathEnergyCostOfVehicle and SetPathEnergyCostsOfVehicle.
    final IndexManager manager = new IndexManager(4, 2, 0);
    final Model model = new Model(manager);
    final int distCb = model.registerTransitCallback((long from, long to) -> 2);
    final int loadCb = model.registerUnaryTransitVector(new long[] {0, 3, 4, 5});
    assertTrue(model.addDimension(distCb, 0, 100, true, "distance"));
    assertTrue(model.addDimension(loadCb, 0, 100, true, "load"));
    model.setPathEnergyCostOfVehicle("load", "distance", 2, 0);
    model.setPathEnergyCostsOfVehicle("load", "distance", 5, 1, 3, 1);
    final Assignment energySolution = model.solve();
    assertNotNull(energySolution);

    // Test AddRouteConstraint and GetRouteCost.
    final IndexManager rcManager = new IndexManager(3, 1, 0);
    final Model rcModel = new Model(rcManager);
    final int rcCost = rcModel.registerTransitCallback((long from, long to) -> 1);
    rcModel.setArcCostEvaluatorOfAllVehicles(rcCost);
    rcModel.addRouteConstraint((long[] route) -> {
      // Forbid visiting node 2 before node 1.
      if (route.length >= 3 && route[1] == 2) {
        return null;
      }
      return 10L;
    });
    assertEquals(Long.valueOf(10L),
        rcModel.getRouteCost(new long[] {rcModel.start(0), 1, 2, rcModel.end(0)}));
    assertNull(rcModel.getRouteCost(new long[] {rcModel.start(0), 2, 1, rcModel.end(0)}));

    final Assignment rcSolution = rcModel.solve();
    assertNotNull(rcSolution);
    // Route must be start(0) -> 1 -> 2 -> end(0): 3 arcs * 1 + 10 route cost = 13.
    assertEquals(1, rcSolution.value(rcModel.nextVar(rcModel.start(0))));
    assertEquals(2, rcSolution.value(rcModel.nextVar(1)));
    assertEquals(13, rcSolution.objectiveValue());
  }

  @Test
  public void testRoutingModel_locksRoutesFeasibilityTimeLimitsNeighborsAndSat() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    model.setArcCostEvaluatorOfAllVehicles(cost);

    final RoutingSearchParameters params = Globals.defaultRoutingSearchParameters()
                                               .toBuilder()
                                               .setTimeLimit(Duration.newBuilder().setSeconds(10))
                                               .build();
    model.closeModelWithParameters(params);

    // Check locks, time limits, accessors, and node neighbors.
    final IntVar lockEnd = model.applyLocks(new long[] {model.start(0), 1});
    assertNotNull(lockEnd);
    assertFalse(model.checkLimit());
    assertFalse(model.checkLimit(java.time.Duration.ZERO));
    assertNotNull(model.remainingTime());
    model.updateTimeLimit(java.time.Duration.ofSeconds(15));
    assertNotNull(model.timeBuffer());
    assertTrue(model.enableDeepSerialization());
    assertFalse(model.areRoutesInterdependent(params));

    final Model.NodeNeighborsParameters nnParams = new Model.NodeNeighborsParameters(2);
    assertEquals(2, nnParams.getNumNeighbors());
    final Model.NodeNeighborsByCostClass cachedNeighbors =
        model.getOrCreateNodeNeighborsByCostClass(nnParams);
    assertNotNull(cachedNeighbors);
    assertThat(cachedNeighbors.getOutgoingNeighborsOfNodeForCostClass(1, 1)).isNotEmpty();
    assertThat(cachedNeighbors.getIncomingNeighborsOfNodeForCostClass(1, 1)).isNotEmpty();
    assertFalse(cachedNeighbors.isFullNeighborhood());

    final Model.NodeNeighborsByCostClass standaloneNeighbors =
        new Model.NodeNeighborsByCostClass(model);
    standaloneNeighbors.computeNeighbors(new Model.NodeNeighborsParameters(10));
    assertTrue(standaloneNeighbors.isFullNeighborhood());
    assertTrue(standaloneNeighbors.isNeighborhoodArcForCostClass(1, 0, 1));

    // Solve and test solution/route/feasibility/fast-solve/multi-assignment/insertion APIs.
    final Assignment solution = model.solveWithParameters(params);
    assertNotNull(solution);
    assertEquals(10, solution.objectiveValue());
    assertNotNull(model.getAutomaticFirstSolutionStrategy());
    assertNotNull(model.searchStats());
    assertThat(model.objectiveLowerBound()).isAtMost(solution.objectiveValue());
    assertTrue(model.checkIfAssignmentIsFeasible(solution, false));

    final long[][] routes = model.getRoutesFromAssignment(solution);
    assertThat(routes).hasLength(1);
    assertEquals(model.start(0), routes[0][0]);
    assertEquals(model.end(0), routes[0][routes[0].length - 1]);

    final Assignment fastSol = model.fastSolveFromAssignmentWithParameters(solution, params, true);
    assertNotNull(fastSol);
    assertEquals(10, fastSol.objectiveValue());

    final Assignment fromMany =
        model.solveFromAssignmentsWithParameters(new Assignment[] {solution}, params);
    assertNotNull(fromMany);
    assertEquals(10, fromMany.objectiveValue());

    // Partial route insertion via insertNodesInAssignmentWithParameters.
    final Assignment partial = new Assignment(model.solver());
    assertTrue(model.routesToAssignment(new long[][] {{1, 2}}, false, true, partial));
    final Assignment inserted = model.insertNodesInAssignmentWithParameters(partial, params);
    assertNotNull(inserted);
    assertEquals(10, inserted.objectiveValue());

    // Test Globals.solveModelWithSat on a fresh single-vehicle TSP.
    final IndexManager satManager = new IndexManager(coordinates.size(), 1, 0);
    final Model satModel = new Model(satManager);
    final int satCost = satModel.registerTransitCallback(createManhattanCostCallback(satManager));
    satModel.setArcCostEvaluatorOfAllVehicles(satCost);
    satModel.closeModelWithParameters(params);
    final SearchStats satStats = new SearchStats();
    final Assignment satSolution = new Assignment(satModel.solver());
    assertTrue(Globals.solveModelWithSat(satModel, satStats, params, null, satSolution));
    assertEquals(10, satSolution.objectiveValue());
    assertThat(satStats.getNumCpSatCallsInRouting()).isAtLeast(1);
  }

  @Test
  public void testRoutingModel_routeEvaluatorExceptionHandling() {
    final IndexManager manager = new IndexManager(3, 1, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback((long from, long to) -> 1);
    model.setArcCostEvaluatorOfAllVehicles(cost);

    assertThrows(NullPointerException.class, () -> model.addRouteConstraint(null));

    // Throwing from route_evaluator must not leave pending JNI exceptions across repeated
    // solver invocations or subsequent Java transit callback calls.
    model.addRouteConstraint((long[] route) -> {
      if (route.length >= 3 && route[1] == 2) {
        throw new IllegalStateException("simulated evaluator failure");
      }
      return 5L;
    });

    assertNull(model.getRouteCost(new long[] {model.start(0), 2, 1, model.end(0)}));
    assertEquals(
        Long.valueOf(5L), model.getRouteCost(new long[] {model.start(0), 1, 2, model.end(0)}));

    final Assignment solution = model.solve();
    assertNotNull(solution);
    assertEquals(1, solution.value(model.nextVar(model.start(0))));
    assertEquals(2, solution.value(model.nextVar(1)));
  }

  @Test
  public void testRoutingModel_nodeNeighborsValidation() {
    assertThrows(IllegalArgumentException.class, () -> new Model.NodeNeighborsParameters(-1));
    assertThrows(NullPointerException.class, () -> new Model.NodeNeighborsByCostClass(null));

    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    model.setArcCostEvaluatorOfAllVehicles(cost);

    final Model.NodeNeighborsByCostClass standalone = new Model.NodeNeighborsByCostClass(model);
    final Model.NodeNeighborsParameters twoNeighbors = new Model.NodeNeighborsParameters(2);
    assertThrows(IllegalStateException.class, () -> standalone.computeNeighbors(twoNeighbors));
    assertThrows(
        IllegalStateException.class, () -> standalone.getIncomingNeighborsOfNodeForCostClass(0, 0));
    assertThrows(
        IllegalStateException.class, () -> standalone.getOutgoingNeighborsOfNodeForCostClass(0, 0));
    assertThrows(
        IllegalStateException.class, () -> standalone.isNeighborhoodArcForCostClass(0, 0, 1));
    assertThrows(
        IllegalStateException.class, () -> model.getOrCreateNodeNeighborsByCostClass(twoNeighbors));

    model.closeModel();

    assertThrows(NullPointerException.class, () -> model.getOrCreateNodeNeighborsByCostClass(null));
    final Model.NodeNeighborsParameters mutatedInvalid = new Model.NodeNeighborsParameters();
    mutatedInvalid.setNumNeighbors(-1);
    assertThrows(IllegalArgumentException.class,
        () -> model.getOrCreateNodeNeighborsByCostClass(mutatedInvalid));
    assertThrows(NullPointerException.class, () -> standalone.computeNeighbors(null));
    assertThrows(IllegalArgumentException.class, () -> standalone.computeNeighbors(mutatedInvalid));

    final Model.NodeNeighborsByCostClass cached =
        model.getOrCreateNodeNeighborsByCostClass(twoNeighbors);
    assertThrows(IllegalStateException.class, () -> cached.computeNeighbors(twoNeighbors));

    standalone.computeNeighbors(twoNeighbors);
    final int costClasses = model.getCostClassesCount();
    final int numIndices = (int) model.size() + model.vehicles();

    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getIncomingNeighborsOfNodeForCostClass(-1, 0));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getIncomingNeighborsOfNodeForCostClass(costClasses, 0));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getIncomingNeighborsOfNodeForCostClass(1, -1));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getIncomingNeighborsOfNodeForCostClass(1, numIndices));

    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getOutgoingNeighborsOfNodeForCostClass(-1, 0));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getOutgoingNeighborsOfNodeForCostClass(costClasses, 0));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getOutgoingNeighborsOfNodeForCostClass(1, -1));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.getOutgoingNeighborsOfNodeForCostClass(1, numIndices));

    assertThrows(
        IndexOutOfBoundsException.class, () -> standalone.isNeighborhoodArcForCostClass(-1, 0, 1));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.isNeighborhoodArcForCostClass(costClasses, 0, 1));
    assertThrows(
        IndexOutOfBoundsException.class, () -> standalone.isNeighborhoodArcForCostClass(1, -1, 1));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.isNeighborhoodArcForCostClass(1, numIndices, 1));
    assertThrows(
        IndexOutOfBoundsException.class, () -> standalone.isNeighborhoodArcForCostClass(1, 0, -1));
    assertThrows(IndexOutOfBoundsException.class,
        () -> standalone.isNeighborhoodArcForCostClass(1, 0, numIndices));

    // Cost class 0 has no vehicles when all vehicles use a non-zero arc cost evaluator.
    assertFalse(model.hasVehicleWithCostClassIndex(0));
    assertFalse(standalone.isNeighborhoodArcForCostClass(0, 0, 1));
  }

  @Test
  public void testRoutingModel_dimensionResourceGroupValidation() {
    final IndexManager manager = new IndexManager(4, 2, 0);
    final Model model = new Model(manager);
    final int cb = model.registerTransitCallback((long from, long to) -> 1);
    assertTrue(model.addDimension(cb, 10, 100, true, "time"));
    final Dimension timeDim = model.getMutableDimension("time");

    final IndexManager otherManager = new IndexManager(4, 2, 0);
    final Model otherModel = new Model(otherManager);
    final int otherCb = otherModel.registerTransitCallback((long from, long to) -> 1);
    assertTrue(otherModel.addDimension(otherCb, 10, 100, true, "other_time"));
    final Dimension otherDim = otherModel.getMutableDimension("other_time");

    assertThrows(NullPointerException.class, () -> model.getDimensionResourceGroupIndices(null));
    assertThrows(NullPointerException.class, () -> model.getDimensionResourceGroupIndex(null));
    assertThrows(
        IllegalArgumentException.class, () -> model.getDimensionResourceGroupIndices(otherDim));
    assertThrows(
        IllegalArgumentException.class, () -> model.getDimensionResourceGroupIndex(otherDim));
    assertThrows(
        IllegalStateException.class, () -> model.getDimensionResourceGroupIndices(timeDim));
    assertThrows(IllegalStateException.class, () -> model.getDimensionResourceGroupIndex(timeDim));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getResourceGroup(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getResourceGroup(0));

    model.closeModel();
    assertThat(model.getDimensionResourceGroupIndices(timeDim)).isEmpty();
    assertThrows(IllegalStateException.class, () -> model.getDimensionResourceGroupIndex(timeDim));
  }

  @Test
  public void testRoutingModel_getRoutesFromAssignmentValidation() {
    final IndexManager manager = new IndexManager(4, 1, 0);
    final Model model = new Model(manager);
    final int cb = model.registerTransitCallback((long from, long to) -> 1);
    model.setArcCostEvaluatorOfAllVehicles(cb);

    final Assignment empty = new Assignment(model.solver());
    assertThrows(IllegalStateException.class, () -> model.getRoutesFromAssignment(empty));

    model.closeModel();
    assertThrows(NullPointerException.class, () -> model.getRoutesFromAssignment(null));
    assertThrows(IllegalArgumentException.class, () -> model.getRoutesFromAssignment(empty));

    // Build a cyclic assignment: start(0) -> 1 -> 2 -> 1.
    final Assignment cyclic = new Assignment(model.solver());
    assertNotNull(cyclic.add(model.nextVar(model.start(0))));
    cyclic.setValue(model.nextVar(model.start(0)), 1);
    assertNotNull(cyclic.add(model.nextVar(1)));
    cyclic.setValue(model.nextVar(1), 2);
    assertNotNull(cyclic.add(model.nextVar(2)));
    cyclic.setValue(model.nextVar(2), 1);
    assertThrows(IllegalArgumentException.class, () -> model.getRoutesFromAssignment(cyclic));
  }

  @Test
  public void testRoutingModel_closedStateAndArgumentValidation() {
    final IndexManager manager = new IndexManager(5, 2, 0);
    final Model model = new Model(manager);
    final int cb = model.registerTransitCallback((long from, long to) -> 1);
    model.setArcCostEvaluatorOfAllVehicles(cb);
    assertTrue(model.addDimension(cb, 10, 100, true, "distance"));
    assertTrue(model.addDimension(cb, 10, 100, true, "load"));
    final Dimension distDim = model.getMutableDimension("distance");

    final PathsMetadata meta = model.getPathsMetadata();
    final int numPathNodes = meta.paths().length;
    final int numPaths = meta.numPaths();
    assertThrows(IndexOutOfBoundsException.class, () -> meta.isStart(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.isStart(numPathNodes));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.isEnd(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.isEnd(numPathNodes));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.getPath(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.getPath(numPathNodes));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.start(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.start(numPaths));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.end(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> meta.end(numPaths));

    // Unclosed model checks.
    final long start0 = model.start(0);
    final java.time.Duration oneSecond = java.time.Duration.ofSeconds(1);
    assertThrows(IllegalStateException.class, model::checkLimit);
    assertThrows(IllegalStateException.class, () -> model.checkLimit(java.time.Duration.ZERO));
    assertThrows(IllegalStateException.class, model::remainingTime);
    assertThrows(IllegalStateException.class, model::getVehicleTypeContainer);
    assertThrows(IllegalStateException.class, () -> model.hasVehicleWithCostClassIndex(0));
    assertThrows(IllegalStateException.class, () -> model.getVehicleOfClass(0));
    assertThrows(IllegalStateException.class, () -> model.getSameVehicleIndicesOfIndex(0));
    assertThrows(IllegalStateException.class, () -> model.getSameActivityIndicesOfIndex(0));
    assertThrows(IllegalStateException.class, () -> model.getSameActivityGroupOfIndex(0));
    assertThrows(IllegalStateException.class, model::getSameActivityGroups);
    assertThrows(IllegalStateException.class, model::getSameActivityGroupsCount);
    assertThrows(IllegalStateException.class, () -> model.getSameActivityIndicesOfGroup(0));
    assertThrows(IllegalStateException.class, () -> model.getVehiclesOfSameClass(start0));
    assertThrows(IllegalStateException.class, () -> model.getSameVehicleClassArcs(0, 1));
    assertThrows(IllegalStateException.class, () -> model.getSingleNodesOfType(0));
    assertThrows(IllegalStateException.class, () -> model.getPairIndicesOfType(0));
    assertThrows(IllegalStateException.class,
        () -> model.packCumulsOfOptimizerDimensionsFromAssignment(null, oneSecond));

    // Vehicle / disjunction / soft same vehicle / path energy checks.
    assertThrows(IndexOutOfBoundsException.class, () -> model.setVehicleUsedWhenEmpty(true, -1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.setVehicleUsedWhenEmpty(true, 2));
    assertThrows(IndexOutOfBoundsException.class, () -> model.isVehicleUsedWhenEmpty(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.isVehicleUsedWhenEmpty(2));

    assertThrows(IndexOutOfBoundsException.class, () -> model.getSoftSameVehicleIndices(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSoftSameVehicleIndices(0));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSoftSameVehicleCost(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSoftSameVehicleCost(0));

    final int numIndices = (int) model.size() + model.vehicles();
    assertThrows(IndexOutOfBoundsException.class, () -> model.getDisjunctionIndices(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getDisjunctionIndices(numIndices));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getDisjunctionNodeIndices(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getDisjunctionNodeIndices(0));

    assertThrows(IndexOutOfBoundsException.class,
        () -> model.setPathEnergyCostOfVehicle("load", "distance", 1, -1));
    assertThrows(IndexOutOfBoundsException.class,
        () -> model.setPathEnergyCostOfVehicle("load", "distance", 1, 2));
    assertThrows(IllegalArgumentException.class,
        () -> model.setPathEnergyCostOfVehicle("load", "distance", -1, 0));
    assertThrows(IndexOutOfBoundsException.class,
        () -> model.setPathEnergyCostsOfVehicle("load", "distance", 5, 1, 2, -1));
    assertThrows(IllegalArgumentException.class,
        () -> model.setPathEnergyCostsOfVehicle("load", "distance", -1, 1, 2, 0));
    assertThrows(IllegalArgumentException.class,
        () -> model.setPathEnergyCostsOfVehicle("load", "distance", 5, -1, 2, 0));
    assertThrows(IllegalArgumentException.class,
        () -> model.setPathEnergyCostsOfVehicle("load", "distance", 5, 1, -2, 0));

    // Finalizer & callback null / cross-model validation.
    final IndexManager otherManager = new IndexManager(5, 2, 0);
    final Model otherModel = new Model(otherManager);
    final int otherCb = otherModel.registerTransitCallback((long from, long to) -> 1);
    assertTrue(otherModel.addDimension(otherCb, 10, 100, true, "other_dim"));
    final Dimension otherDim = otherModel.getMutableDimension("other_dim");

    assertThrows(
        NullPointerException.class, () -> model.makeGuidedSlackFinalizer(null, (long idx) -> 0));
    assertThrows(NullPointerException.class, () -> model.makeGuidedSlackFinalizer(distDim, null));
    assertThrows(IllegalArgumentException.class,
        () -> model.makeGuidedSlackFinalizer(otherDim, (long idx) -> 0));
    assertThrows(NullPointerException.class, () -> model.makeSelfDependentDimensionFinalizer(null));
    assertThrows(
        IllegalArgumentException.class, () -> model.makeSelfDependentDimensionFinalizer(otherDim));
    assertThrows(
        IllegalArgumentException.class, () -> model.makeSelfDependentDimensionFinalizer(distDim));
    assertThrows(
        NullPointerException.class, () -> model.getFirstMatchingPickupDeliverySibling(1, null));

    // ILS parameter validation.
    final RoutingSearchParameters defaultParams = Globals.defaultRoutingSearchParameters();
    assertThrows(
        IllegalArgumentException.class, () -> model.solveWithIteratedLocalSearch(defaultParams));
    final RoutingSearchParameters emptyIlsParams =
        defaultParams.toBuilder()
            .setIteratedLocalSearchParameters(IteratedLocalSearchParameters.getDefaultInstance())
            .build();
    assertThrows(
        IllegalArgumentException.class, () -> model.solveWithIteratedLocalSearch(emptyIlsParams));

    // Close model and verify bounds checks on closed accessors.
    model.closeModel();
    assertFalse(model.hasVehicleWithCostClassIndex(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getVehicleOfClass(-1));
    assertEquals(-1, model.getVehicleOfClass(model.getVehicleClassesCount() + 5));
    assertThrows(IllegalArgumentException.class, () -> model.getVehiclesOfSameClass(1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getVehiclesOfSameClass(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getVehiclesOfSameClass(numIndices));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSameVehicleClassArcs(-1, 0));
    assertThrows(
        IndexOutOfBoundsException.class, () -> model.getSameVehicleClassArcs(numIndices, 0));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSameVehicleClassArcs(0, -1));
    assertThrows(
        IndexOutOfBoundsException.class, () -> model.getSameVehicleClassArcs(0, numIndices));
    final int modelSize = (int) model.size();
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSameVehicleIndicesOfIndex(-1));
    assertThrows(
        IndexOutOfBoundsException.class, () -> model.getSameVehicleIndicesOfIndex(modelSize));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSameActivityIndicesOfIndex(-1));
    assertThrows(
        IndexOutOfBoundsException.class, () -> model.getSameActivityIndicesOfIndex(modelSize));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSameActivityGroupOfIndex(-1));
    assertThrows(
        IndexOutOfBoundsException.class, () -> model.getSameActivityGroupOfIndex(modelSize));
    final int sameActivityGroupsCount = model.getSameActivityGroupsCount();
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSameActivityIndicesOfGroup(-1));
    assertThrows(IndexOutOfBoundsException.class,
        () -> model.getSameActivityIndicesOfGroup(sameActivityGroupsCount));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getSingleNodesOfType(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> model.getPairIndicesOfType(-1));

    final Model.VehicleTypeContainer vtc = model.getVehicleTypeContainer();
    final int numVehicles = model.vehicles();
    assertThrows(IndexOutOfBoundsException.class, () -> vtc.type(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> vtc.type(numVehicles));

    // Cross-solver assignment validation.
    final Assignment targetAssignment = new Assignment(model.solver());
    final Assignment otherAssignment = new Assignment(otherModel.solver());
    assertThrows(IllegalArgumentException.class,
        () -> model.packCumulsOfOptimizerDimensionsFromAssignment(otherAssignment, oneSecond));
    assertThrows(NullPointerException.class,
        () -> model.setAssignmentFromOtherModelAssignment(null, otherModel, otherAssignment));
    assertThrows(NullPointerException.class,
        () -> model.setAssignmentFromOtherModelAssignment(targetAssignment, null, otherAssignment));
    assertThrows(NullPointerException.class,
        () -> model.setAssignmentFromOtherModelAssignment(targetAssignment, otherModel, null));
    assertThrows(IllegalArgumentException.class,
        ()
            -> model.setAssignmentFromOtherModelAssignment(
                otherAssignment, otherModel, otherAssignment));
    assertThrows(IllegalArgumentException.class,
        ()
            -> model.setAssignmentFromOtherModelAssignment(
                targetAssignment, otherModel, targetAssignment));
    assertThrows(IllegalArgumentException.class,
        ()
            -> model.setAssignmentFromOtherModelAssignment(
                targetAssignment, otherModel, otherAssignment));

    final IndexManager diffSizeManager = new IndexManager(3, 1, 0);
    final Model diffSizeModel = new Model(diffSizeManager);
    final Assignment diffSizeAssignment = new Assignment(diffSizeModel.solver());
    assertThrows(IllegalArgumentException.class,
        ()
            -> model.setAssignmentFromOtherModelAssignment(
                targetAssignment, diffSizeModel, diffSizeAssignment));
  }

  @Test
  public void testRoutingModel_solveModelWithSatValidation() {
    final IndexManager manager = new IndexManager(coordinates.size(), 1, 0);
    final Model model = new Model(manager);
    final int cost = model.registerTransitCallback(createManhattanCostCallback(manager));
    model.setArcCostEvaluatorOfAllVehicles(cost);

    final RoutingSearchParameters params = Globals.defaultRoutingSearchParameters();
    final SearchStats stats = new SearchStats();
    final Assignment solution = new Assignment(model.solver());

    assertThrows(NullPointerException.class,
        () -> Globals.solveModelWithSat(null, stats, params, null, solution));
    assertThrows(NullPointerException.class,
        () -> Globals.solveModelWithSat(model, stats, params, null, null));
    assertThrows(IllegalStateException.class,
        () -> Globals.solveModelWithSat(model, stats, params, null, solution));

    model.closeModelWithParameters(params);
    final IndexManager otherManager = new IndexManager(coordinates.size(), 1, 0);
    final Model otherModel = new Model(otherManager);
    final Assignment wrongSolverAssignment = new Assignment(otherModel.solver());

    assertThrows(IllegalArgumentException.class,
        () -> Globals.solveModelWithSat(model, stats, params, null, wrongSolverAssignment));
    assertThrows(IllegalArgumentException.class,
        () -> Globals.solveModelWithSat(model, stats, params, wrongSolverAssignment, solution));
  }
}
