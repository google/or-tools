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

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import com.google.ortools.Loader;
import com.google.ortools.constraintsolver.Assignment;
import com.google.ortools.constraintsolver.IntervalVar;
import com.google.ortools.util.Domain;
import java.util.stream.IntStream;
import org.junit.jupiter.api.BeforeEach;
import org.junit.jupiter.api.Test;

public final class RoutingDimensionTest {
  @BeforeEach
  public void setUp() {
    Loader.loadNativeLibraries();
  }

  @Test
  public void testBoundCost_ctor() {
    // Create Routing Index Manager
    BoundCost boundCost = new BoundCost();
    assertNotNull(boundCost);
    assertEquals(0, boundCost.getBound());
    assertEquals(0, boundCost.getCost());

    boundCost = new BoundCost(/* bound= */ 97, /* cost= */ 101);
    assertNotNull(boundCost);
    assertEquals(97, boundCost.getBound());
    assertEquals(101, boundCost.getCost());
  }

  @Test
  public void testRoutingDimension_ctor() {
    final IndexManager manager = new IndexManager(31, 7, 3);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final int transitIndex = model.registerTransitCallback((long fromIndex, long toIndex) -> {
      final int fromNode = manager.indexToNode(fromIndex);
      final int toNode = manager.indexToNode(toIndex);
      return (long) Math.abs(toNode - fromNode);
    });
    assertTrue(model.addDimension(transitIndex, 100, 100, true, "Dimension"));
    final Dimension dimension = model.getMutableDimension("Dimension");
    assertNotNull(dimension);
  }

  @Test
  public void testRoutingDimension_softSpanUpperBound() {
    final IndexManager manager = new IndexManager(31, 7, 3);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final int transitIndex = model.registerTransitCallback((long fromIndex, long toIndex) -> {
      final int fromNode = manager.indexToNode(fromIndex);
      final int toNode = manager.indexToNode(toIndex);
      return (long) Math.abs(toNode - fromNode);
    });
    assertTrue(model.addDimension(transitIndex, 100, 100, true, "Dimension"));
    final Dimension dimension = model.getMutableDimension("Dimension");

    final BoundCost boundCost = new BoundCost(/* bound= */ 97, /* cost= */ 101);
    assertNotNull(boundCost);
    assertFalse(dimension.hasSoftSpanUpperBounds());
    for (int v : IntStream.range(0, manager.getNumberOfVehicles()).toArray()) {
      dimension.setSoftSpanUpperBoundForVehicle(boundCost, v);
      final BoundCost bc = dimension.getSoftSpanUpperBoundForVehicle(v);
      assertNotNull(bc);
      assertEquals(97, bc.getBound());
      assertEquals(101, bc.getCost());
    }
    assertTrue(dimension.hasSoftSpanUpperBounds());
  }

  @Test
  public void testRoutingDimension_quadraticCostSoftSpanUpperBound() {
    final IndexManager manager = new IndexManager(31, 7, 3);
    assertNotNull(manager);
    final Model model = new Model(manager);
    assertNotNull(model);
    final int transitIndex = model.registerTransitCallback((long fromIndex, long toIndex) -> {
      final int fromNode = manager.indexToNode(fromIndex);
      final int toNode = manager.indexToNode(toIndex);
      return (long) Math.abs(toNode - fromNode);
    });
    assertTrue(model.addDimension(transitIndex, 100, 100, true, "Dimension"));
    final Dimension dimension = model.getMutableDimension("Dimension");

    final BoundCost boundCost = new BoundCost(/* bound= */ 97, /* cost= */ 101);
    assertNotNull(boundCost);
    assertFalse(dimension.hasQuadraticCostSoftSpanUpperBounds());
    for (int v : IntStream.range(0, manager.getNumberOfVehicles()).toArray()) {
      dimension.setQuadraticCostSoftSpanUpperBoundForVehicle(boundCost, v);
      final BoundCost bc = dimension.getQuadraticCostSoftSpanUpperBoundForVehicle(v);
      assertNotNull(bc);
      assertEquals(97, bc.getBound());
      assertEquals(101, bc.getCost());
    }
    assertTrue(dimension.hasQuadraticCostSoftSpanUpperBounds());
  }

  @Test
  public void testRoutingDimension_breakIntervalsOrdering() {
    final IndexManager manager = new IndexManager(31, 7, 3);
    final Model model = new Model(manager);
    final int transitIndex = model.registerTransitCallback((long fromIndex, long toIndex) -> {
      final int fromNode = manager.indexToNode(fromIndex);
      final int toNode = manager.indexToNode(toIndex);
      return (long) Math.abs(toNode - fromNode);
    });
    assertTrue(model.addDimension(transitIndex, 100, 100, true, "Dimension"));
    final Dimension dimension = model.getMutableDimension("Dimension");
    for (int v : IntStream.range(0, manager.getNumberOfVehicles()).toArray()) {
      assertEquals(Dimension.kUnordered, dimension.getBreakIntervalsOrderingOfVehicle(v));
      dimension.setBreakIntervalsOrderingOfVehicle(v, Dimension.kOrdered);
      assertEquals(Dimension.kOrdered, dimension.getBreakIntervalsOrderingOfVehicle(v));
    }
  }

  @Test
  public void testSimpleBoundCosts() {
    final SimpleBoundCosts boundCosts =
        new SimpleBoundCosts(/* num_bounds= */ 3, new BoundCost(/* bound= */ 50, /* cost= */ 7));
    assertEquals(3, boundCosts.getSize());
    for (int i = 0; i < 3; ++i) {
      final BoundCost bc = boundCosts.getBoundCost(i);
      assertEquals(50, bc.getBound());
      assertEquals(7, bc.getCost());
    }
  }

  @Test
  public void testRoutingDimension_slackCostCoefficient() {
    final IndexManager manager = new IndexManager(3, 2, 0);
    final Model model = new Model(manager);
    final int transitIndex = model.registerTransitCallback((long from, long to) -> 1);
    assertTrue(model.addDimension(transitIndex, 100, 100, true, "time"));
    final Dimension dimension = model.getMutableDimension("time");

    assertEquals(0, dimension.getSlackCostCoefficientForVehicle(0));
    assertEquals(0, dimension.getSlackCostCoefficientForVehicle(1));

    dimension.setSlackCostCoefficientForVehicle(5, 0);
    assertEquals(5, dimension.getSlackCostCoefficientForVehicle(0));
    assertEquals(0, dimension.getSlackCostCoefficientForVehicle(1));

    dimension.setSlackCostCoefficientForAllVehicles(3);
    assertEquals(3, dimension.getSlackCostCoefficientForVehicle(0));
    assertEquals(3, dimension.getSlackCostCoefficientForVehicle(1));

    // Force waiting (slack) before visiting node 1 on vehicle 0 and verify slack cost is charged.
    model.setAllowedVehiclesForIndex(new int[] {0}, 1);
    model.setAllowedVehiclesForIndex(new int[] {1}, 2);
    dimension.setCumulVarRange(1, 10, 10);
    final Assignment solution = model.solve();
    assertNotNull(solution);
    // Vehicle 0 visits node 1 at cumul 10 after transit 1 -> slack 9, cost = 3 * 9 = 27.
    assertEquals(27, solution.objectiveValue());
  }

  @Test
  public void testRoutingDimension_cumulVarRangeDomainAndSoftBounds() {
    final IndexManager manager = new IndexManager(4, 1, 0);
    final Model model = new Model(manager);
    final int transitIndex = model.registerTransitCallback((long from, long to) -> 5);
    assertTrue(model.addDimension(transitIndex, 100, 100, true, "time"));
    final Dimension dimension = model.getMutableDimension("time");

    dimension.setCumulVarRange(1, 10, 50);
    assertEquals(10, dimension.getCumulVarMin(1));
    assertEquals(50, dimension.getCumulVarMax(1));

    final Domain domain = Domain.fromIntervals(new long[][] {{15, 20}, {30, 40}});
    dimension.setCumulVarDomain(2, domain);
    assertEquals(15, dimension.getCumulVarMin(2));
    assertEquals(40, dimension.getCumulVarMax(2));

    assertFalse(dimension.hasCumulVarSoftUpperBounds());
    assertFalse(dimension.hasCumulVarSoftLowerBounds());
    dimension.setCumulVarSoftUpperBound(1, 30, 2);
    dimension.setCumulVarSoftLowerBound(2, 20, 4);
    assertTrue(dimension.hasCumulVarSoftUpperBounds());
    assertTrue(dimension.hasCumulVarSoftLowerBounds());
    assertTrue(dimension.hasCumulVarSoftUpperBound(1));
    assertTrue(dimension.hasCumulVarSoftLowerBound(2));
    assertEquals(30, dimension.getCumulVarSoftUpperBound(1));
    assertEquals(2, dimension.getCumulVarSoftUpperBoundCoefficient(1));
    assertEquals(20, dimension.getCumulVarSoftLowerBound(2));
    assertEquals(4, dimension.getCumulVarSoftLowerBoundCoefficient(2));

    // Verify the cumul domain hole (21..29) is respected when solving.
    final Assignment solution = model.solve();
    assertNotNull(solution);
    final long cumul2 = solution.value(dimension.cumulVar(2));
    assertTrue((cumul2 >= 15 && cumul2 <= 20) || (cumul2 >= 30 && cumul2 <= 40));
  }

  @Test
  public void testRoutingDimension_breaks() {
    final IndexManager manager = new IndexManager(4, 2, 0);
    final Model model = new Model(manager);
    final int transitIndex = model.registerTransitCallback((long from, long to) -> 10);
    final int preTravel = model.registerTransitCallback((long from, long to) -> 2);
    final int postTravel = model.registerTransitCallback((long from, long to) -> 3);
    assertTrue(model.addDimension(transitIndex, 100, 200, true, "time"));
    final Dimension dimension = model.getMutableDimension("time");

    assertFalse(dimension.hasBreakConstraints());
    dimension.initializeBreaks();
    assertTrue(dimension.hasBreakConstraints());
    final IntervalVar breakVar =
        model.solver().makeFixedDurationIntervalVar(10, 30, 5, false, "break_0");
    dimension.setBreakIntervalsOfVehicle(new IntervalVar[] {breakVar}, 0, preTravel, postTravel);
    dimension.setBreakDistanceDurationOfVehicle(25, 5, 0);

    assertEquals(preTravel, dimension.getPreTravelEvaluatorOfVehicle(0));
    assertEquals(postTravel, dimension.getPostTravelEvaluatorOfVehicle(0));
    assertEquals(1, dimension.getBreakIntervalsOfVehicle(0).length);
    final long[][] distanceDurations = dimension.getBreakDistanceDurationOfVehicle(0);
    assertEquals(1, distanceDurations.length);
    assertArrayEquals(new long[] {25, 5}, distanceDurations[0]);
  }

  @Test
  public void testRoutingDimension_accessorsAndVariableTransits() {
    final IndexManager manager = new IndexManager(4, 2, 0);
    final Model model = new Model(manager);
    final int transitIndex = model.registerTransitCallback((long from, long to) -> 1);
    assertTrue(model.addDimension(transitIndex,
        /* slack_max= */ 10,
        /* capacity= */ 100,
        /* fix_start_cumul_to_zero= */ true, "time",
        /* has_variable_transits= */ true));
    final Dimension dimension = model.getMutableDimension("time");

    assertNotNull(dimension.model());
    assertEquals(model.nodes(), dimension.model().nodes());
    assertEquals("time", dimension.name());
    assertEquals(0, dimension.index());
    assertNull(dimension.baseDimension());
    assertTrue(dimension.fixedTransits().length > 0);
    assertTrue(dimension.variableTransits().length > 0);
    assertNotNull(dimension.variableTransitVar(0));

    dimension.setGlobalSpanCostCoefficient(1);
    model.closeModel();
    assertTrue(dimension.getGlobalOptimizerOffset() >= 0);
  }

  @Test
  public void testSimpleBoundCosts_invalidArguments() {
    final BoundCost defaultBoundCost = new BoundCost(/* bound= */ 10, /* cost= */ 1);
    assertThrows(IllegalArgumentException.class, () -> new SimpleBoundCosts(-1, defaultBoundCost));
    final SimpleBoundCosts boundCosts = new SimpleBoundCosts(/* num_bounds= */ 2, defaultBoundCost);
    assertThrows(IndexOutOfBoundsException.class, () -> boundCosts.getBoundCost(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> boundCosts.getBoundCost(2));
  }

  @Test
  public void testRoutingDimension_argumentValidation() {
    final IndexManager manager = new IndexManager(4, 2, 0);
    final Model model = new Model(manager);
    final int transitIndex = model.registerTransitCallback((long from, long to) -> 1);
    assertTrue(model.addDimension(transitIndex, 10, 100, true, "no_var_transits"));
    assertTrue(model.addDimension(
        transitIndex, 10, 100, true, "with_var_transits", /* has_variable_transits= */ true));
    final Dimension dim = model.getMutableDimension("no_var_transits");
    final Dimension varDim = model.getMutableDimension("with_var_transits");

    final int fixedTransitsLength = dim.fixedTransits().length;
    assertThrows(IndexOutOfBoundsException.class, () -> dim.fixedTransitVar(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.fixedTransitVar(fixedTransitsLength));

    final int varTransitsLength = varDim.variableTransits().length;
    assertThrows(IllegalStateException.class, () -> dim.variableTransitVar(0));
    assertThrows(IndexOutOfBoundsException.class, () -> varDim.variableTransitVar(-1));
    assertThrows(
        IndexOutOfBoundsException.class, () -> varDim.variableTransitVar(varTransitsLength));

    assertThrows(IllegalStateException.class, () -> dim.getBreakIntervalsOfVehicle(0));
    assertThrows(IllegalStateException.class, () -> dim.getBreakDistanceDurationOfVehicle(0));
    assertThrows(IllegalStateException.class, () -> dim.getPreTravelEvaluatorOfVehicle(0));
    assertThrows(IllegalStateException.class, () -> dim.getPostTravelEvaluatorOfVehicle(0));

    dim.initializeBreaks();
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getBreakIntervalsOfVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getBreakIntervalsOfVehicle(2));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getBreakDistanceDurationOfVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getBreakDistanceDurationOfVehicle(2));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getPreTravelEvaluatorOfVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getPreTravelEvaluatorOfVehicle(2));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getPostTravelEvaluatorOfVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getPostTravelEvaluatorOfVehicle(2));

    assertThrows(IndexOutOfBoundsException.class, () -> dim.getSpanUpperBoundForVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getSpanUpperBoundForVehicle(2));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getSpanCostCoefficientForVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getSpanCostCoefficientForVehicle(2));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getSlackCostCoefficientForVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getSlackCostCoefficientForVehicle(2));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getLocalOptimizerOffsetForVehicle(-1));
    assertThrows(IndexOutOfBoundsException.class, () -> dim.getLocalOptimizerOffsetForVehicle(2));
  }
}
