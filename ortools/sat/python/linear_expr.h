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

#ifndef ORTOOLS_SAT_PYTHON_LINEAR_EXPR_H_
#define ORTOOLS_SAT_PYTHON_LINEAR_EXPR_H_

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/btree_map.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research::sat::python {

class BoundedLinearExpression;
class FloatWeightedSum;
class FloatExprVisitor;
class LinearExpr;
class IntExprVisitor;
class LinearExpr;
class IntVar;
class NotBooleanVariable;

/**
 * A class to hold an integer or floating point linear expression.
 *
 * A linear expression is built from (integer or floating point) constants and
 * variables. For example, `x + 2 * (y - z + 1)`.
 *
 * Linear expressions are used in CP-SAT models in constraints and in the
 * objective.
 *
 * Note that constraints only accept linear expressions with integral
 * coefficients and constants. On the other hand, The objective can be a linear
 * expression with floating point coefficients and constants.
 *
 * You can define linear constraints as in:
 *
 * ```
 * model.add(x + 2 * y <= 5)
 * model.add(sum(array_of_vars) == 5)
 * ```
 *
 * - In CP-SAT, the objective is a linear expression:
 *
 * ```
 * model.minimize(x + 2 * y + z)
 * ```
 *
 * - For large arrays, using the LinearExpr class is faster that using the
 * python `sum()` function. You can create constraints and the objective from
 * lists of linear expressions or coefficients as follows:
 *
 * ```
 * model.minimize(cp_model.LinearExpr.sum(expressions))
 * model.add(cp_model.LinearExpr.weighted_sum(expressions, coefficients) >= 0)
 * ```
 */
class LinearExpr : public std::enable_shared_from_this<LinearExpr> {
 public:
  enum class ExprKind : uint8_t {
    kIntVar,
    kNotBoolVar,
    kIntConstant,
    kFloatConstant,
    kIntAffine,
    kFloatAffine,
    kIntWeightedSum,
    kFloatWeightedSum,
  };

  virtual ~LinearExpr() = default;
  virtual ExprKind kind() const = 0;
  virtual bool IsFloatType() const { return false; }
  virtual void VisitAsFloat(FloatExprVisitor& /*lin*/, double /*c*/) = 0;
  virtual bool VisitAsInt(IntExprVisitor& /*lin*/, int64_t /*c*/) = 0;
  bool IsInteger();
  virtual std::string ToString() const = 0;
  virtual std::string DebugString() const = 0;

  /// Returns expr * coeff.
  static std::shared_ptr<LinearExpr> TermInt(std::shared_ptr<LinearExpr> expr,
                                             int64_t coeff);
  /// Returns expr * coeff.
  static std::shared_ptr<LinearExpr> TermFloat(std::shared_ptr<LinearExpr> expr,
                                               double coeff);
  /// Returns expr * coeff + offset.
  static std::shared_ptr<LinearExpr> AffineInt(std::shared_ptr<LinearExpr> expr,
                                               int64_t coeff, int64_t offset);
  /// Returns expr * coeff + offset.
  static std::shared_ptr<LinearExpr> AffineFloat(
      std::shared_ptr<LinearExpr> expr, double coeff, double offset);
  /// Returns a new LinearExpr that holds the given constant.
  static std::shared_ptr<LinearExpr> ConstantInt(int64_t value);
  /// Returns a new LinearExpr that holds the given constant.
  static std::shared_ptr<LinearExpr> ConstantFloat(double value);

  /// Returns (this) + (expr).
  std::shared_ptr<LinearExpr> Add(std::shared_ptr<LinearExpr> other);
  /// Returns (this) + (cst).
  virtual std::shared_ptr<LinearExpr> AddInt(int64_t cst);
  /// Returns (this) + (cst).
  std::shared_ptr<LinearExpr> AddFloat(double cst);
  /// Returns (this) - (expr).
  std::shared_ptr<LinearExpr> Sub(const std::shared_ptr<LinearExpr>& other);
  /// Returns (this) - (cst).
  virtual std::shared_ptr<LinearExpr> SubInt(int64_t cst);
  /// Returns (this) - (cst).
  std::shared_ptr<LinearExpr> SubFloat(double cst);
  /// Returns (expr) - (this).
  std::shared_ptr<LinearExpr> RSub(std::shared_ptr<LinearExpr> other);
  /// Returns (cst) - (this).
  virtual std::shared_ptr<LinearExpr> RSubInt(int64_t cst);
  /// Returns (cst) - (this).
  std::shared_ptr<LinearExpr> RSubFloat(double cst);
  /// Returns (this) * (cst).
  virtual std::shared_ptr<LinearExpr> MulInt(int64_t cst);
  /// Returns (this) * (cst).
  std::shared_ptr<LinearExpr> MulFloat(double cst);
  /// Returns -(this).
  virtual std::shared_ptr<LinearExpr> Neg();

  /// Returns (this) == (rhs).
  std::shared_ptr<BoundedLinearExpression> Eq(
      const std::shared_ptr<LinearExpr>& rhs);
  /// Returns (this) == (rhs).
  std::shared_ptr<BoundedLinearExpression> EqCst(int64_t rhs);
  /// Returns (this) != (rhs).
  std::shared_ptr<BoundedLinearExpression> Ne(
      const std::shared_ptr<LinearExpr>& rhs);
  /// Returns (this) != (rhs).
  std::shared_ptr<BoundedLinearExpression> NeCst(int64_t rhs);
  /// Returns (this) >= (rhs).
  std::shared_ptr<BoundedLinearExpression> Ge(
      const std::shared_ptr<LinearExpr>& rhs);
  /// Returns (this) >= (rhs).
  std::shared_ptr<BoundedLinearExpression> GeCst(int64_t rhs);
  /// Returns (this) <= (rhs).
  std::shared_ptr<BoundedLinearExpression> Le(
      const std::shared_ptr<LinearExpr>& rhs);
  /// Returns (this) <= (rhs).
  std::shared_ptr<BoundedLinearExpression> LeCst(int64_t rhs);
  /// Returns (this) < (rhs).
  std::shared_ptr<BoundedLinearExpression> Lt(
      const std::shared_ptr<LinearExpr>& rhs);
  /// Returns (this) < (rhs).
  std::shared_ptr<BoundedLinearExpression> LtCst(int64_t rhs);
  /// Returns (this) > (rhs).
  std::shared_ptr<BoundedLinearExpression> Gt(
      const std::shared_ptr<LinearExpr>& rhs);
  /// Returns (this) > (rhs).
  std::shared_ptr<BoundedLinearExpression> GtCst(int64_t rhs);

 protected:
  // Releases linear expressions iteratively to avoid stack overflow when
  // destroying deeply nested expression chains.
  static void ReleaseLinearExprs(
      std::vector<std::shared_ptr<LinearExpr>>& pending);
  static void ReleaseAffineChild(std::shared_ptr<LinearExpr>& child);
};

/// Compare the indices of variables.
struct IntVarComparator {
  bool operator()(const std::shared_ptr<IntVar>& lhs,
                  const std::shared_ptr<IntVar>& rhs) const;
};

/// A visitor class to process a floating point linear expression.
class FloatExprVisitor {
 public:
  void AddToProcess(const std::shared_ptr<LinearExpr>& expr, double coeff);
  void AddConstant(double constant);
  void AddVarCoeff(const std::shared_ptr<IntVar>& var, double coeff);
  void ProcessAll();
  double Process(std::vector<std::shared_ptr<IntVar>>* vars,
                 std::vector<double>* coeffs);
  double Evaluate(const CpSolverResponse& solution);

 private:
  std::vector<std::pair<std::shared_ptr<LinearExpr>, double>> to_process_;
  absl::btree_map<std::shared_ptr<IntVar>, double, IntVarComparator>
      canonical_terms_;
  double offset_ = 0;
};

/**
 * A flattened and optimized floating point linear expression.
 *
 * It flattens the linear expression passed to the constructor to a sum of
 * products of variables and coefficients plus an offset. It can be used to
 * cache complex expressions as parsing them is only done once.
 */
class FloatWeightedSum : public LinearExpr {
 public:
  FloatWeightedSum() = default;
  /// Builds a flattened floating point linear expression from the given
  /// expression.
  explicit FloatWeightedSum(const std::shared_ptr<LinearExpr>& expr);
  /// Builds a FloatWeightedSum directly from components (used when promoting a
  /// IntWeightedSum or building from LinearExpr.sum()).
  FloatWeightedSum(std::vector<std::shared_ptr<IntVar>> vars,
                   std::vector<double> coeffs,
                   std::vector<std::shared_ptr<LinearExpr>> unflattened_exprs,
                   double offset, bool is_canonical);
  ~FloatWeightedSum() override;

  ExprKind kind() const override { return ExprKind::kFloatWeightedSum; }
  bool IsFloatType() const override { return true; }

  /// Returns the array of variables of the flattened expression.
  const std::vector<std::shared_ptr<IntVar>>& vars() const {
    Canonicalize();
    return vars_;
  }
  /// Returns the array of coefficients of the flattened expression.
  const std::vector<double>& coeffs() const {
    Canonicalize();
    return coeffs_;
  }
  /// Returns the offset of the flattened expression.
  double offset() const {
    Canonicalize();
    return offset_;
  }

  /// Ensures vars_, coeffs_, and offset_ are in canonical form (sorted by var
  /// index, deduplicated, no zero coefficients, and no unflattened sub-exprs).
  void Canonicalize() const;

  void Reserve(int capacity) {
    vars_.reserve(capacity);
    coeffs_.reserve(capacity);
  }

  // In-place modifications. Precondition: caller verified exclusive ownership
  // (both C++ shared_ptr use_count == 1 and Python refcount).
  std::shared_ptr<LinearExpr> AddInPlace(std::shared_ptr<LinearExpr> expr);
  std::shared_ptr<LinearExpr> SubInPlace(std::shared_ptr<LinearExpr> expr);
  std::shared_ptr<LinearExpr> AddIntInPlace(int64_t cst);
  std::shared_ptr<LinearExpr> AddFloatInPlace(double cst);
  void AddVarCoeffInPlace(std::shared_ptr<IntVar> var, double coeff);
  void AddScaledExprInPlace(std::shared_ptr<LinearExpr> expr, double scale);

  void VisitAsFloat(FloatExprVisitor& lin, double c) override;
  std::string ToString() const override;
  std::string DebugString() const override;
  bool VisitAsInt(IntExprVisitor& /*lin*/, int64_t /*c*/) override {
    return false;
  }

 private:
  friend class LinearExpr;
  mutable absl::Mutex canonicalize_mutex_;
  mutable bool is_canonical_ = true;
  mutable std::vector<std::shared_ptr<IntVar>> vars_;
  mutable std::vector<double> coeffs_;
  mutable std::vector<std::shared_ptr<LinearExpr>> unflattened_exprs_;
  mutable double offset_ = 0.0;
};

/// A visitor class to process an integer linear expression.
class IntExprVisitor {
 public:
  void AddToProcess(const std::shared_ptr<LinearExpr>& expr, int64_t coeff);
  void AddConstant(int64_t constant);
  void AddVarCoeff(const std::shared_ptr<IntVar>& var, int64_t coeff);
  bool ProcessAll();
  bool Process(std::vector<std::shared_ptr<IntVar>>* vars,
               std::vector<int64_t>* coeffs, int64_t* offset);
  bool Evaluate(const CpSolverResponse& solution, int64_t* value);

 private:
  std::vector<std::pair<std::shared_ptr<LinearExpr>, int64_t>> to_process_;
  absl::btree_map<std::shared_ptr<IntVar>, int64_t, IntVarComparator>
      canonical_terms_;
  int64_t offset_ = 0;
};

/**
 * A flattened and optimized integer linear expression.
 *
 * It flattens the linear expression passed to the constructor to a sum of
 * products of variables and coefficients plus an offset. It can be used to
 * cache complex expressions as parsing them is only done once.
 */
class IntWeightedSum : public LinearExpr {
 public:
  IntWeightedSum() = default;
  /// Builds a flattened integer linear expression from the given
  /// expression.
  explicit IntWeightedSum(const std::shared_ptr<LinearExpr>& expr);
  /// Creates a sum `lhs + rhs` (returns FloatWeightedSum if either operand is a
  /// float expression, otherwise IntWeightedSum) in O(1).
  static std::shared_ptr<LinearExpr> CreateSum(std::shared_ptr<LinearExpr> lhs,
                                               std::shared_ptr<LinearExpr> rhs);
  /// Creates a difference `lhs - rhs` (returns FloatWeightedSum if either
  /// operand is a float expression, otherwise IntWeightedSum) in O(1).
  static std::shared_ptr<LinearExpr> CreateSub(std::shared_ptr<LinearExpr> lhs,
                                               std::shared_ptr<LinearExpr> rhs);
  ~IntWeightedSum() override;

  ExprKind kind() const override { return ExprKind::kIntWeightedSum; }

  /// Returns the array of variables of the flattened expression.
  const std::vector<std::shared_ptr<IntVar>>& vars() const {
    Canonicalize();
    return vars_;
  }
  /// Returns the array of coefficients of the flattened expression.
  const std::vector<int64_t>& coeffs() const {
    Canonicalize();
    return coeffs_;
  }
  /// Returns the offset of the flattened expression.
  int64_t offset() const {
    Canonicalize();
    return offset_;
  }
  /// Returns true if the expression is integer.
  bool ok() const { return Canonicalize(); }

  /// Ensures vars_, coeffs_, and offset_ are in canonical form (sorted by var
  /// index, deduplicated, no zero coefficients, and no unflattened sub-exprs).
  /// Returns true if the expression is a valid integer linear expression.
  bool Canonicalize() const;

  void Reserve(int capacity) {
    vars_.reserve(capacity);
    coeffs_.reserve(capacity);
  }

  // In-place modifications. Precondition: caller verified exclusive ownership
  // (both C++ shared_ptr use_count == 1 and Python refcount).
  std::shared_ptr<LinearExpr> AddInPlace(std::shared_ptr<LinearExpr> expr);
  std::shared_ptr<LinearExpr> SubInPlace(std::shared_ptr<LinearExpr> expr);
  std::shared_ptr<LinearExpr> AddIntInPlace(int64_t cst);
  std::shared_ptr<LinearExpr> AddFloatInPlace(double cst);
  void AddVarCoeffInPlace(std::shared_ptr<IntVar> var, int64_t coeff);
  void AddScaledExprInPlace(std::shared_ptr<LinearExpr> expr, int64_t scale);

  void VisitAsFloat(FloatExprVisitor& lin, double c) override;
  bool VisitAsInt(IntExprVisitor& lin, int64_t c) override;

  std::string ToString() const override;
  std::string DebugString() const override;

 private:
  friend class LinearExpr;
  std::shared_ptr<FloatWeightedSum> PromoteToFloatInPlace(double extra_offset);

  mutable absl::Mutex canonicalize_mutex_;
  mutable bool is_canonical_ = true;
  mutable std::vector<std::shared_ptr<IntVar>> vars_;
  mutable std::vector<int64_t> coeffs_;
  mutable std::vector<std::shared_ptr<LinearExpr>> unflattened_exprs_;
  mutable int64_t offset_ = 0;
  mutable bool ok_ = true;
};

/// A class to hold linear_expr * a = b (a and b are floating point numbers).
class FloatAffine : public LinearExpr {
 public:
  FloatAffine(std::shared_ptr<LinearExpr> expr, double coeff, double offset);
  ~FloatAffine() override;

  ExprKind kind() const override { return ExprKind::kFloatAffine; }
  bool IsFloatType() const override { return true; }
  void VisitAsFloat(FloatExprVisitor& lin, double c) override;
  bool VisitAsInt(IntExprVisitor& /*lin*/, int64_t /*c*/) override {
    return false;
  }
  std::string ToString() const override;
  std::string DebugString() const override;

  std::shared_ptr<LinearExpr> expression() const { return expr_; }
  double coefficient() const { return coeff_; }
  double offset() const { return offset_; }

  std::shared_ptr<LinearExpr> AddInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> SubInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> RSubInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> MulInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> Neg() override;

 private:
  friend class LinearExpr;
  std::shared_ptr<LinearExpr> expr_;
  double coeff_;
  double offset_;
};

/// A class to hold linear_expr * a = b (a and b are integers).
class IntAffine : public LinearExpr {
 public:
  IntAffine(std::shared_ptr<LinearExpr> expr, int64_t coeff, int64_t offset);
  ~IntAffine() override;

  ExprKind kind() const override { return ExprKind::kIntAffine; }
  bool VisitAsInt(IntExprVisitor& lin, int64_t c) override;
  void VisitAsFloat(FloatExprVisitor& lin, double c) override;

  std::string ToString() const override;
  std::string DebugString() const override;

  /// Returns the linear expression.
  std::shared_ptr<LinearExpr> expression() const { return expr_; }
  /// Returns the coefficient.
  int64_t coefficient() const { return coeff_; }
  /// Returns the offset.
  int64_t offset() const { return offset_; }

  std::shared_ptr<LinearExpr> AddInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> SubInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> RSubInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> MulInt(int64_t cst) override;
  std::shared_ptr<LinearExpr> Neg() override;

 private:
  friend class LinearExpr;
  std::shared_ptr<LinearExpr> expr_;
  int64_t coeff_;
  int64_t offset_;
};

/// A class to hold a floating point constant as a linear expression.
class FloatConstant : public LinearExpr {
 public:
  explicit FloatConstant(double value) : value_(value) {}
  ~FloatConstant() override = default;

  ExprKind kind() const override { return ExprKind::kFloatConstant; }
  bool IsFloatType() const override { return true; }
  double value() const { return value_; }

  void VisitAsFloat(FloatExprVisitor& lin, double c) override;
  bool VisitAsInt(IntExprVisitor& /*lin*/, int64_t /*c*/) override {
    return false;
  }
  std::string ToString() const override;
  std::string DebugString() const override;

 private:
  double value_;
};

/// A class to hold an integer constant as a linear expression.
class IntConstant : public LinearExpr {
 public:
  explicit IntConstant(int64_t value) : value_(value) {}
  ~IntConstant() override = default;

  ExprKind kind() const override { return ExprKind::kIntConstant; }
  int64_t value() const { return value_; }

  void VisitAsFloat(FloatExprVisitor& lin, double c) override {
    lin.AddConstant(value_ * c);
  }

  bool VisitAsInt(IntExprVisitor& lin, int64_t c) override {
    lin.AddConstant(value_ * c);
    return true;
  }

  std::string ToString() const override { return absl::StrCat(value_); }

  std::string DebugString() const override {
    return absl::StrCat("IntConstant(", value_, ")");
  }

 private:
  int64_t value_;
};

/**
 * A class to hold a Boolean literal.
 *
 * A literal is a Boolean variable or its negation.
 *
 * Literals are used in CP-SAT models in constraints and in the objective.
 *
 * - You can define literal as in:
 *
 * ```
 * b1 = model.new_bool_var()
 * b2 = model.new_bool_var()
 * # Simple Boolean constraint.
 * model.add_bool_or(b1, b2.negated())
 * # We can use the ~ operator to negate a literal.
 * model.add_bool_or(b1, ~b2)
 * # Enforcement literals must be literals.
 * x = model.new_int_var(0, 10, 'x')
 * model.add(x == 5).only_enforced_if(~b1)
 * ```y
 *
 * - Literals can be used directly in linear constraints or in the objective:
 *
 * ```
 *     model.minimize(b1  + 2 * ~b2)
 * ```
 */
class Literal : public LinearExpr {
 public:
  ~Literal() override = default;
  /// Returns the index of the current literal.
  virtual int index() const = 0;

  /**
   * Returns the negation of a literal (a Boolean variable or its negation).
   *
   * This method implements the logical negation of a Boolean variable.
   * It is only valid if the variable has a Boolean domain (0 or 1).
   *
   * Note that this method is nilpotent: `x.negated().negated() == x`.
   *
   * Returns:
   *   The negation of the current literal.
   */
  virtual std::shared_ptr<Literal> negated() const = 0;

  /// Returns the hash of the current literal.
  int64_t Hash() const;
};

/**
 * An integer variable.
 *
 * An IntVar is an object that can take on any integer value within defined
 * ranges. Variables appear in constraint like:
 *
 *     x + y >= 5
 *     AllDifferent([x, y, z])
 *
 * Solving a model is equivalent to finding, for each variable, a single value
 * from the set of initial values (called the initial domain), such that the
 * model is feasible, or optimal if you provided an objective function.
 */
class IntVar : public Literal {
 public:
  IntVar(std::shared_ptr<CpModelProto> model, int index)
      : model_proto_(model), index_(index) {
    DCHECK_GE(index, 0);
  }

  explicit IntVar(std::shared_ptr<CpModelProto> model)
      : model_proto_(model), index_(model->variables_size()) {
    model->add_variables();
  }

  ~IntVar() override = default;

  ExprKind kind() const override { return ExprKind::kIntVar; }

  /// Returns the index of the variable in the model.
  int index() const override { return index_; }

  /// Returns the name of the variable.
  std::string name() const;

  /// Overwrite the name of the variable. If name is empty, this method clears
  /// the name of the variable.
  void SetName(absl::string_view name);

  /// Returns a copy of the domain of the variable.
  Domain domain() const;

  /// Overwrite the domain of the variable.
  void SetDomain(const Domain& domain);

  /// Returns the model proto.
  std::shared_ptr<CpModelProto> model_proto() const;

  /// Returns the proto of the variable.
  IntegerVariableProto* proto() const;

  /// Returns the negation of the current variable.
  std::shared_ptr<Literal> negated() const override;

  /// Returns true if the variable has a Boolean domain (0 or 1).
  bool is_boolean() const;

  /// Returns true if the variable is fixed.
  bool is_fixed() const;

  bool VisitAsInt(IntExprVisitor& lin, int64_t c) override {
    std::shared_ptr<IntVar> var =
        std::static_pointer_cast<IntVar>(shared_from_this());
    lin.AddVarCoeff(var, c);
    return true;
  }

  void VisitAsFloat(FloatExprVisitor& lin, double c) override {
    std::shared_ptr<IntVar> var =
        std::static_pointer_cast<IntVar>(shared_from_this());
    lin.AddVarCoeff(var, c);
  }

  std::string ToString() const override;

  std::string DebugString() const override;

  bool operator<(const IntVar& other) const { return index_ < other.index_; }

 private:
  std::shared_ptr<CpModelProto> model_proto_;
  const int index_;
};

template <typename H>
H AbslHashValue(H h, std::shared_ptr<IntVar> i) {
  return H::combine(std::move(h), i->index());
}

/// A class to hold a negated variable index.
class NotBooleanVariable : public Literal {
 public:
  explicit NotBooleanVariable(std::shared_ptr<CpModelProto> model_proto,
                              int var_index)
      : model_proto_(model_proto), var_index_(var_index) {}
  ~NotBooleanVariable() override = default;

  ExprKind kind() const override { return ExprKind::kNotBoolVar; }
  int var_index() const { return var_index_; }
  std::shared_ptr<CpModelProto> model_proto() const { return model_proto_; }

  /// Returns the index of the current literal.
  int index() const override;

  /**
   * Returns the negation of the current literal, that is the original Boolean
   * variable.
   */
  std::shared_ptr<Literal> negated() const override;

  bool VisitAsInt(IntExprVisitor& lin, int64_t c) override;

  void VisitAsFloat(FloatExprVisitor& lin, double c) override;

  std::string ToString() const override;

  std::string DebugString() const override;

 private:
  std::shared_ptr<CpModelProto> model_proto_;
  const int var_index_;
};

/// A class to hold a linear expression with bounds.
class BoundedLinearExpression {
 public:
  /// Creates a BoundedLinearExpression representing `expr in domain`.
  BoundedLinearExpression(const std::shared_ptr<LinearExpr>& expr,
                          const Domain& bounds);

  /// Creates a BoundedLinearExpression representing `pos - neg in domain`.
  BoundedLinearExpression(const std::shared_ptr<LinearExpr>& pos,
                          const std::shared_ptr<LinearExpr>& neg,
                          const Domain& bounds);

  ~BoundedLinearExpression() = default;

  /// Returns the bounds constraining the expression passed to the constructor.
  const Domain& bounds() const;
  /// Returns the array of variables of the flattened expression.
  const std::vector<std::shared_ptr<IntVar>>& vars() const;
  /// Returns the array of coefficients of the flattened expression.
  const std::vector<int64_t>& coeffs() const;
  /// Returns the offset of the flattened expression.
  int64_t offset() const;
  /// Returns true if the bounded linear expression is valid.
  bool ok() const;
  std::string ToString() const;
  std::string DebugString() const;
  bool CastToBool(bool* result) const;

 private:
  std::vector<std::shared_ptr<IntVar>> vars_;
  std::vector<int64_t> coeffs_;
  int64_t offset_;
  const Domain bounds_;
  bool ok_ = true;
};

}  // namespace operations_research::sat::python

#endif  // ORTOOLS_SAT_PYTHON_LINEAR_EXPR_H_
