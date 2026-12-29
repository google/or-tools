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

#ifndef ORTOOLS_SAT_PYTHON_LINEAR_EXPR_DOC_H_
#define ORTOOLS_SAT_PYTHON_LINEAR_EXPR_DOC_H_
// clang-format off
/*
  This file contains docstrings for use in the Python bindings.
  Do not edit! They were automatically extracted by pybind11_mkdoc.
 */

#define MKD_EXPAND(x)                                      x
#define MKD_COUNT(_1, _2, _3, _4, _5, _6, _7, COUNT, ...)  COUNT
#define MKD_VA_SIZE(...)                                   MKD_EXPAND(MKD_COUNT(__VA_ARGS__, 7, 6, 5, 4, 3, 2, 1, 0))
#define MKD_CAT1(a, b)                                     a ## b
#define MKD_CAT2(a, b)                                     MKD_CAT1(a, b)
#define MKD_DOC1(n1)                                       mkd_doc_##n1
#define MKD_DOC2(n1, n2)                                   mkd_doc_##n1##_##n2
#define MKD_DOC3(n1, n2, n3)                               mkd_doc_##n1##_##n2##_##n3
#define MKD_DOC4(n1, n2, n3, n4)                           mkd_doc_##n1##_##n2##_##n3##_##n4
#define MKD_DOC5(n1, n2, n3, n4, n5)                       mkd_doc_##n1##_##n2##_##n3##_##n4##_##n5
#define MKD_DOC6(n1, n2, n3, n4, n5, n6)                   mkd_doc_##n1##_##n2##_##n3##_##n4##_##n5##_##n6
#define MKD_DOC7(n1, n2, n3, n4, n5, n6, n7)               mkd_doc_##n1##_##n2##_##n3##_##n4##_##n5##_##n6##_##n7
#define DOC(...)                                           MKD_EXPAND(MKD_EXPAND(MKD_CAT2(MKD_DOC, MKD_VA_SIZE(__VA_ARGS__)))(__VA_ARGS__))

#if defined(__GNUG__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-variable"
#endif


static const char *mkd_doc_operations_research_sat_python_AbslHashValue = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression = R"doc(A class to hold a linear expression with bounds.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_2 = R"doc(A class to hold a linear expression with bounds.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_BoundedLinearExpression = R"doc(Creates a BoundedLinearExpression representing `expr in domain`.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_BoundedLinearExpression_2 = R"doc(Creates a BoundedLinearExpression representing `pos - neg in domain`.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_CastToBool = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_bounds =
R"doc(Returns the bounds constraining the expression passed to the
constructor.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_bounds_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_coeffs = R"doc(Returns the array of coefficients of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_coeffs_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_offset = R"doc(Returns the offset of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_offset_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_ok = R"doc(Returns true if the bounded linear expression is valid.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_ok_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_vars = R"doc(Returns the array of variables of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_BoundedLinearExpression_vars_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine =
R"doc(A class to hold linear_expr * a = b (a and b are floating point
numbers).)doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_AddInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_FloatAffine = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_IsFloatType = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_MulInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_Neg = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_RSubInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_SubInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_coeff = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_coefficient = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_expr = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_expression = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_offset = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatAffine_offset_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant = R"doc(A class to hold a floating point constant as a linear expression.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_FloatConstant = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_IsFloatType = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_value = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatConstant_value_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor = R"doc(A visitor class to process a floating point linear expression.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_2 = R"doc(A visitor class to process a floating point linear expression.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_AddConstant = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_AddToProcess = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_AddVarCoeff = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_Evaluate = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_Process = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_ProcessAll = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_canonical_terms = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_offset = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatExprVisitor_to_process = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum =
R"doc(A flattened and optimized floating point linear expression.

It flattens the linear expression passed to the constructor to a sum
of products of variables and coefficients plus an offset. It can be
used to cache complex expressions as parsing them is only done once.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_2 =
R"doc(A flattened and optimized floating point linear expression.

It flattens the linear expression passed to the constructor to a sum
of products of variables and coefficients plus an offset. It can be
used to cache complex expressions as parsing them is only done once.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_AddFloatInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_AddInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_AddIntInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_AddScaledExprInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_AddVarCoeffInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_Canonicalize =
R"doc(Ensures vars_, coeffs_, and offset_ are in canonical form (sorted by
var index, deduplicated, no zero coefficients, and no unflattened sub-
exprs).)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_FloatWeightedSum = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_FloatWeightedSum_2 =
R"doc(Builds a flattened floating point linear expression from the given
expression.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_FloatWeightedSum_3 =
R"doc(Builds a FloatWeightedSum directly from components (used when
promoting a IntWeightedSum or building from LinearExpr.sum()).)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_IsFloatType = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_Reserve = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_SubInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_canonicalize_mutex = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_coeffs = R"doc(Returns the array of coefficients of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_coeffs_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_is_canonical = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_offset = R"doc(Returns the offset of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_offset_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_unflattened_exprs = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_vars = R"doc(Returns the array of variables of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_FloatWeightedSum_vars_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine = R"doc(A class to hold linear_expr * a = b (a and b are integers).)doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_AddInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_IntAffine = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_MulInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_Neg = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_RSubInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_SubInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_coeff = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_coefficient = R"doc(Returns the coefficient.)doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_expr = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_expression = R"doc(Returns the linear expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_offset = R"doc(Returns the offset.)doc";

static const char *mkd_doc_operations_research_sat_python_IntAffine_offset_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant = R"doc(A class to hold an integer constant as a linear expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_IntConstant = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_value = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntConstant_value_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor = R"doc(A visitor class to process an integer linear expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_2 = R"doc(A visitor class to process an integer linear expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_AddConstant = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_AddToProcess = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_AddVarCoeff = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_EvalStatus = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_EvalStatus_kIndexOutOfRange = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_EvalStatus_kNotAnIntegerExpr = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_EvalStatus_kOk = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_Evaluate = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_Process = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_ProcessAll = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_canonical_terms = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_offset = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntExprVisitor_to_process = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar =
R"doc(An integer variable.

An IntVar is an object that can take on any integer value within
defined ranges. Variables appear in constraint like:

    x + y >= 5 AllDifferent([x, y, z])

Solving a model is equivalent to finding, for each variable, a single
value from the set of initial values (called the initial domain), such
that the model is feasible, or optimal if you provided an objective
function.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_2 =
R"doc(An integer variable.

An IntVar is an object that can take on any integer value within
defined ranges. Variables appear in constraint like:

    x + y >= 5 AllDifferent([x, y, z])

Solving a model is equivalent to finding, for each variable, a single
value from the set of initial values (called the initial domain), such
that the model is feasible, or optimal if you provided an objective
function.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVarComparator = R"doc(Compare the indices of variables.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVarComparator_operator_call = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_IntVar = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_IntVar_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_SetDomain = R"doc(Overwrite the domain of the variable.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_SetName =
R"doc(Overwrite the name of the variable. If name is empty, this method
clears the name of the variable.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_domain = R"doc(Returns a copy of the domain of the variable.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_index = R"doc(Returns the index of the variable in the model.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_index_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_is_boolean = R"doc(Returns true if the variable has a Boolean domain (0 or 1).)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_is_fixed = R"doc(Returns true if the variable is fixed.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_model_proto = R"doc(Returns the model proto.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_model_proto_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_name = R"doc(Returns the name of the variable.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_negated = R"doc(Returns the negation of the current variable.)doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_operator_lt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntVar_proto = R"doc(Returns the proto of the variable.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum =
R"doc(A flattened and optimized integer linear expression.

It flattens the linear expression passed to the constructor to a sum
of products of variables and coefficients plus an offset. It can be
used to cache complex expressions as parsing them is only done once.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_AddFloatInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_AddInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_AddIntInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_AddScaledExprInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_AddVarCoeffInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_Canonicalize =
R"doc(Ensures vars_, coeffs_, and offset_ are in canonical form (sorted by
var index, deduplicated, no zero coefficients, and no unflattened sub-
exprs). Returns true if the expression is a valid integer linear
expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_CreateSub =
R"doc(Creates a difference `lhs - rhs` (returns FloatWeightedSum if either
operand is a float expression, otherwise IntWeightedSum) in O(1).)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_CreateSum =
R"doc(Creates a sum `lhs + rhs` (returns FloatWeightedSum if either operand
is a float expression, otherwise IntWeightedSum) in O(1).)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_IntWeightedSum = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_IntWeightedSum_2 =
R"doc(Builds a flattened integer linear expression from the given
expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_PromoteToFloatInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_Reserve = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_SubInPlace = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_canonicalize_mutex = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_coeffs = R"doc(Returns the array of coefficients of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_coeffs_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_is_canonical = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_offset = R"doc(Returns the offset of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_offset_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_ok = R"doc(Returns true if the expression is integer.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_ok_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_unflattened_exprs = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_vars = R"doc(Returns the array of variables of the flattened expression.)doc";

static const char *mkd_doc_operations_research_sat_python_IntWeightedSum_vars_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr =
R"doc(A class to hold an integer or floating point linear expression.

A linear expression is built from (integer or floating point)
constants and variables. For example, `x + 2 * (y - z + 1)`.

Linear expressions are used in CP-SAT models in constraints and in the
objective.

Note that constraints only accept linear expressions with integral
coefficients and constants. On the other hand, The objective can be a
linear expression with floating point coefficients and constants.

You can define linear constraints as in:
```
model.add(x + 2 * y <= 5)
model.add(sum(array_of_vars) == 5)
```



- In CP-SAT, the objective is a linear expression:
```
model.minimize(x + 2 * y + z)
```



- For large arrays, using the LinearExpr class is faster that using
  the
python `sum()` function. You can create constraints and the objective
from lists of linear expressions or coefficients as follows:
```
model.minimize(cp_model.LinearExpr.sum(expressions))
model.add(cp_model.LinearExpr.weighted_sum(expressions, coefficients) >= 0)
```)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_2 =
R"doc(A class to hold an integer or floating point linear expression.

A linear expression is built from (integer or floating point)
constants and variables. For example, `x + 2 * (y - z + 1)`.

Linear expressions are used in CP-SAT models in constraints and in the
objective.

Note that constraints only accept linear expressions with integral
coefficients and constants. On the other hand, The objective can be a
linear expression with floating point coefficients and constants.

You can define linear constraints as in:
```
model.add(x + 2 * y <= 5)
model.add(sum(array_of_vars) == 5)
```



- In CP-SAT, the objective is a linear expression:
```
model.minimize(x + 2 * y + z)
```



- For large arrays, using the LinearExpr class is faster that using
  the
python `sum()` function. You can create constraints and the objective
from lists of linear expressions or coefficients as follows:
```
model.minimize(cp_model.LinearExpr.sum(expressions))
model.add(cp_model.LinearExpr.weighted_sum(expressions, coefficients) >= 0)
```)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_3 =
R"doc(A class to hold an integer or floating point linear expression.

A linear expression is built from (integer or floating point)
constants and variables. For example, `x + 2 * (y - z + 1)`.

Linear expressions are used in CP-SAT models in constraints and in the
objective.

Note that constraints only accept linear expressions with integral
coefficients and constants. On the other hand, The objective can be a
linear expression with floating point coefficients and constants.

You can define linear constraints as in:
```
model.add(x + 2 * y <= 5)
model.add(sum(array_of_vars) == 5)
```



- In CP-SAT, the objective is a linear expression:
```
model.minimize(x + 2 * y + z)
```



- For large arrays, using the LinearExpr class is faster that using
  the
python `sum()` function. You can create constraints and the objective
from lists of linear expressions or coefficients as follows:
```
model.minimize(cp_model.LinearExpr.sum(expressions))
model.add(cp_model.LinearExpr.weighted_sum(expressions, coefficients) >= 0)
```)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Add = R"doc(Returns (this) + (expr).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_AddFloat = R"doc(Returns (this) + (cst).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_AddInt = R"doc(Returns (this) + (cst).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_AffineFloat = R"doc(Returns expr * coeff + offset.)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_AffineInt = R"doc(Returns expr * coeff + offset.)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ConstantFloat = R"doc(Returns a new LinearExpr that holds the given constant.)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ConstantInt = R"doc(Returns a new LinearExpr that holds the given constant.)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Eq = R"doc(Returns (this) == (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_EqCst = R"doc(Returns (this) == (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kFloatAffine = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kFloatConstant = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kFloatWeightedSum = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kIntAffine = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kIntConstant = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kIntVar = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kIntWeightedSum = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ExprKind_kNotBoolVar = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Ge = R"doc(Returns (this) >= (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_GeCst = R"doc(Returns (this) >= (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Gt = R"doc(Returns (this) > (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_GtCst = R"doc(Returns (this) > (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_IsFloatType = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_IsInteger = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Le = R"doc(Returns (this) <= (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_LeCst = R"doc(Returns (this) <= (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Lt = R"doc(Returns (this) < (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_LtCst = R"doc(Returns (this) < (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_MulFloat = R"doc(Returns (this) * (cst).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_MulInt = R"doc(Returns (this) * (cst).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Ne = R"doc(Returns (this) != (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_NeCst = R"doc(Returns (this) != (rhs).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Neg = R"doc(Returns -(this).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_RSub = R"doc(Returns (expr) - (this).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_RSubFloat = R"doc(Returns (cst) - (this).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_RSubInt = R"doc(Returns (cst) - (this).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_Sub = R"doc(Returns (this) - (expr).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_SubFloat = R"doc(Returns (this) - (cst).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_SubInt = R"doc(Returns (this) - (cst).)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_TermFloat = R"doc(Returns expr * coeff.)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_TermInt = R"doc(Returns expr * coeff.)doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_LinearExpr_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_Literal =
R"doc(A class to hold a Boolean literal.

A literal is a Boolean variable or its negation.

Literals are used in CP-SAT models in constraints and in the
objective.

- You can define literal as in:
```
b1 = model.new_bool_var()
b2 = model.new_bool_var()
# Simple Boolean constraint.
model.add_bool_or(b1, b2.negated())
# We can use the ~ operator to negate a literal.
model.add_bool_or(b1, ~b2)
# Enforcement literals must be literals.
x = model.new_int_var(0, 10, 'x')
model.add(x == 5).only_enforced_if(~b1)
```

y

- Literals can be used directly in linear constraints or in the
  objective:
```
model.minimize(b1  + 2 * ~b2)
```)doc";

static const char *mkd_doc_operations_research_sat_python_Literal_Hash = R"doc(Returns the hash of the current literal.)doc";

static const char *mkd_doc_operations_research_sat_python_Literal_index = R"doc(Returns the index of the current literal.)doc";

static const char *mkd_doc_operations_research_sat_python_Literal_negated =
R"doc(Returns the negation of a literal (a Boolean variable or its
negation).

This method implements the logical negation of a Boolean variable. It
is only valid if the variable has a Boolean domain (0 or 1).

Note that this method is nilpotent: `x.negated().negated() == x`.

Returns:
  The negation of the current literal.)doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable = R"doc(A class to hold a negated variable index.)doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_2 = R"doc(A class to hold a negated variable index.)doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_DebugString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_NotBooleanVariable = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_ToString = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_VisitAsFloat = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_VisitAsInt = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_index = R"doc(Returns the index of the current literal.)doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_kind = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_model_proto = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_model_proto_2 = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_negated =
R"doc(Returns the negation of the current literal, that is the original
Boolean variable.)doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_var_index = R"doc()doc";

static const char *mkd_doc_operations_research_sat_python_NotBooleanVariable_var_index_2 = R"doc()doc";

#if defined(__GNUG__)
#pragma GCC diagnostic pop
#endif

// clang-format on
#endif  // ORTOOLS_SAT_PYTHON_LINEAR_EXPR_DOC_H_
