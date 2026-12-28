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

#include "ortools/sat/python/linear_expr.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <numeric>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "absl/hash/hash.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/util/fp_roundtrip_conv.h"
#include "ortools/util/sorted_interval_list.h"

namespace operations_research {
namespace sat {
namespace python {

namespace {

bool HasChildExprs(const LinearExpr& expr) {
  switch (expr.kind()) {
    case LinearExpr::ExprKind::kFloatWeightedSum:
    case LinearExpr::ExprKind::kIntWeightedSum:
    case LinearExpr::ExprKind::kFloatAffine:
    case LinearExpr::ExprKind::kIntAffine:
      return true;
    case LinearExpr::ExprKind::kIntVar:
    case LinearExpr::ExprKind::kNotBoolVar:
    case LinearExpr::ExprKind::kIntConstant:
    case LinearExpr::ExprKind::kFloatConstant:
      return false;
  }
  return false;
}

template <typename CoeffT, typename VisitorT, typename ProcessFn>
bool CanonicalizeWeightedSum(
    std::vector<std::shared_ptr<IntVar>>& vars, std::vector<CoeffT>& coeffs,
    std::vector<std::shared_ptr<LinearExpr>>& unflattened_exprs, CoeffT offset,
    std::vector<std::shared_ptr<LinearExpr>>* to_release,
    ProcessFn&& process_visitor) {
  if (unflattened_exprs.empty()) {
    const int n = vars.size();
    if (n > 1) {
      std::vector<int> order(n);
      std::iota(order.begin(), order.end(), 0);
      std::sort(order.begin(), order.end(), [&](int a, int b) {
        return vars[a]->index() < vars[b]->index();
      });
      std::vector<std::shared_ptr<IntVar>> new_vars;
      std::vector<CoeffT> new_coeffs;
      new_vars.reserve(n);
      new_coeffs.reserve(n);
      for (const int idx : order) {
        const CoeffT c = coeffs[idx];
        if (c == CoeffT{0}) continue;
        if (!new_vars.empty() &&
            new_vars.back()->index() == vars[idx]->index()) {
          new_coeffs.back() += c;
          if (new_coeffs.back() == CoeffT{0}) {
            new_vars.pop_back();
            new_coeffs.pop_back();
          }
        } else {
          new_vars.push_back(std::move(vars[idx]));
          new_coeffs.push_back(c);
        }
      }
      vars = std::move(new_vars);
      coeffs = std::move(new_coeffs);
    } else if (n == 1 && coeffs[0] == CoeffT{0}) {
      vars.clear();
      coeffs.clear();
    }
    return true;
  }
  VisitorT lin;
  for (int i = 0; i < vars.size(); ++i) {
    lin.AddVarCoeff(vars[i], coeffs[i]);
  }
  lin.AddConstant(offset);
  for (const auto& e : unflattened_exprs) {
    lin.AddToProcess(e, CoeffT{1});
  }
  if (!process_visitor(lin)) return false;
  unflattened_exprs.swap(*to_release);
  return true;
}

}  // namespace

void LinearExpr::ReleaseAffineChild(std::shared_ptr<LinearExpr>& child) {
  // Avoid allocating a work list for the common case of an affine variable.
  if (!child || child.use_count() != 1 || !HasChildExprs(*child)) return;
  std::vector<std::shared_ptr<LinearExpr>> pending;
  pending.push_back(std::move(child));
  ReleaseLinearExprs(pending);
}

void LinearExpr::ReleaseLinearExprs(
    std::vector<std::shared_ptr<LinearExpr>>& pending) {
  const auto enqueue_sum = [&pending](auto& sum) {
    if (pending.empty()) {
      pending.swap(sum.unflattened_exprs_);
      return;
    }
    for (auto& child : sum.unflattened_exprs_) {
      pending.push_back(std::move(child));
    }
    sum.unflattened_exprs_.clear();
  };
  while (!pending.empty()) {
    std::shared_ptr<LinearExpr> node = std::move(pending.back());
    pending.pop_back();
    // Only detach children from the last owner's node. Its destructor then
    // sees an empty expression, so destroying it cannot recurse down the chain.
    if (!node || node.use_count() != 1) continue;
    switch (node->kind()) {
      case ExprKind::kFloatWeightedSum:
        enqueue_sum(static_cast<FloatWeightedSum&>(*node));
        break;
      case ExprKind::kIntWeightedSum:
        enqueue_sum(static_cast<IntWeightedSum&>(*node));
        break;
      case ExprKind::kFloatAffine:
        pending.push_back(std::move(static_cast<FloatAffine&>(*node).expr_));
        break;
      case ExprKind::kIntAffine:
        pending.push_back(std::move(static_cast<IntAffine&>(*node).expr_));
        break;
      case ExprKind::kIntVar:
      case ExprKind::kNotBoolVar:
      case ExprKind::kIntConstant:
      case ExprKind::kFloatConstant:
        break;
    }
  }
}

bool LinearExpr::IsInteger() {
  if (IsFloatType()) return false;
  switch (kind()) {
    case ExprKind::kIntVar:
    case ExprKind::kNotBoolVar:
    case ExprKind::kIntConstant:
      return true;
    default:
      break;
  }
  IntExprVisitor lin;
  lin.AddToProcess(shared_from_this(), 1);
  return lin.ProcessAll();
}

std::shared_ptr<LinearExpr> LinearExpr::TermInt(
    std::shared_ptr<LinearExpr> expr, int64_t coeff) {
  if (expr->IsFloatType()) {
    return std::make_shared<FloatAffine>(std::move(expr),
                                         static_cast<double>(coeff), 0.0);
  }
  return std::make_shared<IntAffine>(std::move(expr), coeff, 0);
}

std::shared_ptr<LinearExpr> LinearExpr::TermFloat(
    std::shared_ptr<LinearExpr> expr, double coeff) {
  return std::make_shared<FloatAffine>(std::move(expr), coeff, 0.0);
}

std::shared_ptr<LinearExpr> LinearExpr::AffineInt(
    std::shared_ptr<LinearExpr> expr, int64_t coeff, int64_t offset) {
  if (coeff == 1 && offset == 0) return expr;
  if (expr->IsFloatType()) {
    return std::make_shared<FloatAffine>(std::move(expr),
                                         static_cast<double>(coeff),
                                         static_cast<double>(offset));
  }
  return std::make_shared<IntAffine>(std::move(expr), coeff, offset);
}

std::shared_ptr<LinearExpr> LinearExpr::AffineFloat(
    std::shared_ptr<LinearExpr> expr, double coeff, double offset) {
  if (coeff == 1.0 && offset == 0.0) return expr;
  return std::make_shared<FloatAffine>(std::move(expr), coeff, offset);
}

std::shared_ptr<LinearExpr> LinearExpr::ConstantInt(int64_t value) {
  return std::make_shared<IntConstant>(value);
}

std::shared_ptr<LinearExpr> LinearExpr::ConstantFloat(double value) {
  return std::make_shared<FloatConstant>(value);
}

std::shared_ptr<LinearExpr> LinearExpr::Add(std::shared_ptr<LinearExpr> other) {
  return IntWeightedSum::CreateSum(shared_from_this(), std::move(other));
}

std::shared_ptr<LinearExpr> LinearExpr::AddInt(int64_t cst) {
  if (cst == 0) return shared_from_this();
  if (IsFloatType()) {
    return std::make_shared<FloatAffine>(shared_from_this(), 1.0,
                                         static_cast<double>(cst));
  }
  return std::make_shared<IntAffine>(shared_from_this(), 1, cst);
}

std::shared_ptr<LinearExpr> LinearExpr::AddFloat(double cst) {
  if (cst == 0.0) return shared_from_this();
  return std::make_shared<FloatAffine>(shared_from_this(), 1.0, cst);
}

std::shared_ptr<LinearExpr> LinearExpr::Sub(
    const std::shared_ptr<LinearExpr>& other) {
  return IntWeightedSum::CreateSub(shared_from_this(), other);
}

std::shared_ptr<LinearExpr> LinearExpr::SubInt(int64_t cst) {
  if (cst == 0) return shared_from_this();
  if (IsFloatType()) {
    return std::make_shared<FloatAffine>(shared_from_this(), 1.0,
                                         static_cast<double>(-cst));
  }
  return std::make_shared<IntAffine>(shared_from_this(), 1, -cst);
}

std::shared_ptr<LinearExpr> LinearExpr::SubFloat(double cst) {
  if (cst == 0.0) return shared_from_this();
  return std::make_shared<FloatAffine>(shared_from_this(), 1.0, -cst);
}

std::shared_ptr<LinearExpr> LinearExpr::RSub(
    std::shared_ptr<LinearExpr> other) {
  return IntWeightedSum::CreateSub(std::move(other), shared_from_this());
}

std::shared_ptr<LinearExpr> LinearExpr::RSubInt(int64_t cst) {
  if (IsFloatType()) {
    return std::make_shared<FloatAffine>(shared_from_this(), -1.0,
                                         static_cast<double>(cst));
  }
  return std::make_shared<IntAffine>(shared_from_this(), -1, cst);
}

std::shared_ptr<LinearExpr> LinearExpr::RSubFloat(double cst) {
  return std::make_shared<FloatAffine>(shared_from_this(), -1.0, cst);
}

std::shared_ptr<LinearExpr> LinearExpr::MulInt(int64_t cst) {
  if (cst == 0) return std::make_shared<IntConstant>(0);
  if (cst == 1) return shared_from_this();
  if (IsFloatType()) {
    return std::make_shared<FloatAffine>(shared_from_this(),
                                         static_cast<double>(cst), 0.0);
  }
  return std::make_shared<IntAffine>(shared_from_this(), cst, 0);
}

std::shared_ptr<LinearExpr> LinearExpr::MulFloat(double cst) {
  if (cst == 0.0) return std::make_shared<IntConstant>(0);
  if (cst == 1.0) return shared_from_this();
  return std::make_shared<FloatAffine>(shared_from_this(), cst, 0.0);
}

std::shared_ptr<LinearExpr> LinearExpr::Neg() {
  if (IsFloatType()) {
    return std::make_shared<FloatAffine>(shared_from_this(), -1.0, 0.0);
  }
  return std::make_shared<IntAffine>(shared_from_this(), -1, 0);
}

void FloatExprVisitor::AddToProcess(const std::shared_ptr<LinearExpr>& expr,
                                    double coeff) {
  to_process_.push_back(std::make_pair(expr, coeff));
}

void FloatExprVisitor::AddConstant(double constant) { offset_ += constant; }

void FloatExprVisitor::AddVarCoeff(const std::shared_ptr<IntVar>& var,
                                   double coeff) {
  canonical_terms_[var] += coeff;
}

void FloatExprVisitor::ProcessAll() {
  while (!to_process_.empty()) {
    const auto [expr, coeff] = to_process_.back();
    to_process_.pop_back();
    expr->VisitAsFloat(*this, coeff);
  }
}

double FloatExprVisitor::Process(std::vector<std::shared_ptr<IntVar>>* vars,
                                 std::vector<double>* coeffs) {
  ProcessAll();

  vars->clear();
  coeffs->clear();
  for (const auto& [var, coeff] : canonical_terms_) {
    if (coeff == 0.0) continue;
    vars->push_back(var);
    coeffs->push_back(coeff);
  }

  return offset_;
}

double FloatExprVisitor::Evaluate(const CpSolverResponse& solution) {
  ProcessAll();

  for (const auto& [var, coeff] : canonical_terms_) {
    if (coeff == 0) continue;
    offset_ += coeff * solution.solution(var->index());
  }
  return offset_;
}

FloatWeightedSum::FloatWeightedSum(const std::shared_ptr<LinearExpr>& expr) {
  if (expr->kind() == ExprKind::kFloatWeightedSum) {
    const auto* flat = static_cast<const FloatWeightedSum*>(expr.get());
    flat->Canonicalize();
    vars_ = flat->vars_;
    coeffs_ = flat->coeffs_;
    offset_ = flat->offset_;
    is_canonical_ = true;
    return;
  }
  FloatExprVisitor lin;
  lin.AddToProcess(expr, 1.0);
  offset_ = lin.Process(&vars_, &coeffs_);
  is_canonical_ = true;
}

FloatWeightedSum::FloatWeightedSum(
    std::vector<std::shared_ptr<IntVar>> vars, std::vector<double> coeffs,
    std::vector<std::shared_ptr<LinearExpr>> unflattened_exprs, double offset,
    bool is_canonical)
    : is_canonical_(is_canonical),
      vars_(std::move(vars)),
      coeffs_(std::move(coeffs)),
      unflattened_exprs_(std::move(unflattened_exprs)),
      offset_(offset) {}

FloatWeightedSum::~FloatWeightedSum() {
  ReleaseLinearExprs(unflattened_exprs_);
}

void FloatWeightedSum::Canonicalize() const {
  std::vector<std::shared_ptr<LinearExpr>> to_release;
  {
    absl::MutexLock lock(canonicalize_mutex_);
    if (is_canonical_) return;
    is_canonical_ = CanonicalizeWeightedSum<double, FloatExprVisitor>(
        vars_, coeffs_, unflattened_exprs_, offset_, &to_release,
        [&](FloatExprVisitor& lin) {
          offset_ = lin.Process(&vars_, &coeffs_);
          return true;
        });
  }
  ReleaseLinearExprs(to_release);
}

void FloatWeightedSum::AddVarCoeffInPlace(std::shared_ptr<IntVar> var,
                                          double coeff) {
  DCHECK_NE(coeff, 0.0);
  if (is_canonical_ && !vars_.empty()) {
    const int prev_index = vars_.back()->index();
    const int cur_index = var->index();
    if (cur_index == prev_index) {
      coeffs_.back() += coeff;
      if (coeffs_.back() == 0.0) {
        vars_.pop_back();
        coeffs_.pop_back();
      }
      return;
    }
    if (cur_index < prev_index) {
      is_canonical_ = false;
    }
  }
  vars_.push_back(std::move(var));
  coeffs_.push_back(coeff);
}

void FloatWeightedSum::AddScaledExprInPlace(std::shared_ptr<LinearExpr> expr,
                                            double scale) {
  switch (expr->kind()) {
    case ExprKind::kIntVar:
      AddVarCoeffInPlace(std::static_pointer_cast<IntVar>(std::move(expr)),
                         scale);
      return;
    case ExprKind::kNotBoolVar: {
      const auto* not_var = static_cast<const NotBooleanVariable*>(expr.get());
      AddVarCoeffInPlace(std::make_shared<IntVar>(not_var->model_proto(),
                                                  not_var->var_index()),
                         -scale);
      offset_ += scale;
      return;
    }
    case ExprKind::kIntConstant:
      offset_ += static_cast<double>(
                     static_cast<const IntConstant*>(expr.get())->value()) *
                 scale;
      return;
    case ExprKind::kFloatConstant:
      offset_ += static_cast<const FloatConstant*>(expr.get())->value() * scale;
      return;
    case ExprKind::kIntAffine: {
      const auto* aff = static_cast<const IntAffine*>(expr.get());
      const double c = static_cast<double>(aff->coefficient()) * scale;
      if (c == 0.0) {
        offset_ += static_cast<double>(aff->offset()) * scale;
        return;
      }
      std::shared_ptr<LinearExpr> inner = aff->expression();
      if (inner->kind() == ExprKind::kIntVar) {
        AddVarCoeffInPlace(std::static_pointer_cast<IntVar>(std::move(inner)),
                           c);
        offset_ += static_cast<double>(aff->offset()) * scale;
        return;
      }
      if (inner->kind() == ExprKind::kNotBoolVar) {
        const auto* not_var =
            static_cast<const NotBooleanVariable*>(inner.get());
        AddVarCoeffInPlace(std::make_shared<IntVar>(not_var->model_proto(),
                                                    not_var->var_index()),
                           -c);
        offset_ += c + static_cast<double>(aff->offset()) * scale;
        return;
      }
      unflattened_exprs_.push_back(scale == 1.0 ? std::move(expr)
                                                : expr->MulFloat(scale));
      is_canonical_ = false;
      return;
    }
    case ExprKind::kFloatAffine: {
      const auto* aff = static_cast<const FloatAffine*>(expr.get());
      const double c = aff->coefficient() * scale;
      if (c == 0.0) {
        offset_ += aff->offset() * scale;
        return;
      }
      std::shared_ptr<LinearExpr> inner = aff->expression();
      if (inner->kind() == ExprKind::kIntVar) {
        AddVarCoeffInPlace(std::static_pointer_cast<IntVar>(std::move(inner)),
                           c);
        offset_ += aff->offset() * scale;
        return;
      }
      if (inner->kind() == ExprKind::kNotBoolVar) {
        const auto* not_var =
            static_cast<const NotBooleanVariable*>(inner.get());
        AddVarCoeffInPlace(std::make_shared<IntVar>(not_var->model_proto(),
                                                    not_var->var_index()),
                           -c);
        offset_ += c + aff->offset() * scale;
        return;
      }
      unflattened_exprs_.push_back(scale == 1.0 ? std::move(expr)
                                                : expr->MulFloat(scale));
      is_canonical_ = false;
      return;
    }
    default:
      unflattened_exprs_.push_back(scale == 1.0 ? std::move(expr)
                                                : expr->MulFloat(scale));
      is_canonical_ = false;
      return;
  }
}

std::shared_ptr<LinearExpr> FloatWeightedSum::AddInPlace(
    std::shared_ptr<LinearExpr> expr) {
  AddScaledExprInPlace(std::move(expr), 1.0);
  return shared_from_this();
}

std::shared_ptr<LinearExpr> FloatWeightedSum::SubInPlace(
    std::shared_ptr<LinearExpr> expr) {
  AddScaledExprInPlace(std::move(expr), -1.0);
  return shared_from_this();
}

std::shared_ptr<LinearExpr> FloatWeightedSum::AddIntInPlace(int64_t cst) {
  offset_ += static_cast<double>(cst);
  return shared_from_this();
}

std::shared_ptr<LinearExpr> FloatWeightedSum::AddFloatInPlace(double cst) {
  offset_ += cst;
  return shared_from_this();
}

void FloatWeightedSum::VisitAsFloat(FloatExprVisitor& lin, double c) {
  absl::MutexLock lock(canonicalize_mutex_);
  for (int i = 0; i < vars_.size(); ++i) {
    lin.AddVarCoeff(vars_[i], coeffs_[i] * c);
  }
  for (const auto& e : unflattened_exprs_) {
    lin.AddToProcess(e, c);
  }
  lin.AddConstant(offset_ * c);
}

std::string FloatWeightedSum::ToString() const {
  Canonicalize();
  if (vars_.empty()) {
    return absl::StrCat(RoundTripDoubleFormat(offset_));
  }

  std::string s = "(";
  bool first_printed = true;
  for (int i = 0; i < vars_.size(); ++i) {
    if (coeffs_[i] == 0.0) continue;
    if (first_printed) {
      first_printed = false;
      if (coeffs_[i] == 1.0) {
        absl::StrAppend(&s, vars_[i]->ToString());
      } else if (coeffs_[i] == -1.0) {
        absl::StrAppend(&s, "-", vars_[i]->ToString());
      } else {
        absl::StrAppend(&s, RoundTripDoubleFormat(coeffs_[i]), " * ",
                        vars_[i]->ToString());
      }
    } else {
      if (coeffs_[i] == 1.0) {
        absl::StrAppend(&s, " + ", vars_[i]->ToString());
      } else if (coeffs_[i] == -1.0) {
        absl::StrAppend(&s, " - ", vars_[i]->ToString());
      } else if (coeffs_[i] > 0.0) {
        absl::StrAppend(&s, " + ", RoundTripDoubleFormat(coeffs_[i]), " * ",
                        vars_[i]->ToString());
      } else {
        absl::StrAppend(&s, " - ", RoundTripDoubleFormat(-coeffs_[i]), " * ",
                        vars_[i]->ToString());
      }
    }
  }
  // If there are no terms, just print the offset.
  if (first_printed) {
    return absl::StrCat(RoundTripDoubleFormat(offset_));
  }

  // If there is an offset, print it.
  if (offset_ != 0.0) {
    if (offset_ > 0.0) {
      absl::StrAppend(&s, " + ", RoundTripDoubleFormat(offset_));
    } else {
      absl::StrAppend(&s, " - ", RoundTripDoubleFormat(-offset_));
    }
  }
  absl::StrAppend(&s, ")");
  return s;
}

std::string FloatWeightedSum::DebugString() const {
  Canonicalize();
  return absl::StrCat(
      "FloatWeightedSum([",
      absl::StrJoin(vars_, ", ",
                    [](std::string* out, const std::shared_ptr<LinearExpr>& e) {
                      absl::StrAppend(out, e->DebugString());
                    }),
      "], [",
      absl::StrJoin(coeffs_, ", ",
                    [](std::string* out, double coeff) {
                      absl::StrAppend(out, RoundTripDoubleFormat(coeff));
                    }),
      "], ", RoundTripDoubleFormat(offset_), ")");
}

IntWeightedSum::IntWeightedSum(const std::shared_ptr<LinearExpr>& expr) {
  if (expr->kind() == ExprKind::kIntWeightedSum) {
    const auto* flat = static_cast<const IntWeightedSum*>(expr.get());
    flat->Canonicalize();
    ok_ = flat->ok_;
    vars_ = flat->vars_;
    coeffs_ = flat->coeffs_;
    offset_ = flat->offset_;
    is_canonical_ = true;
    return;
  }
  IntExprVisitor lin;
  lin.AddToProcess(expr, 1);
  ok_ = lin.Process(&vars_, &coeffs_, &offset_);
  is_canonical_ = true;
}

std::shared_ptr<LinearExpr> IntWeightedSum::CreateSum(
    std::shared_ptr<LinearExpr> lhs, std::shared_ptr<LinearExpr> rhs) {
  if (lhs->IsFloatType() || rhs->IsFloatType()) {
    auto res = std::make_shared<FloatWeightedSum>();
    res->AddInPlace(std::move(lhs));
    res->AddInPlace(std::move(rhs));
    return res;
  }
  auto res = std::make_shared<IntWeightedSum>();
  res->AddInPlace(std::move(lhs));
  return res->AddInPlace(std::move(rhs));
}

std::shared_ptr<LinearExpr> IntWeightedSum::CreateSub(
    std::shared_ptr<LinearExpr> lhs, std::shared_ptr<LinearExpr> rhs) {
  if (lhs->IsFloatType() || rhs->IsFloatType()) {
    auto res = std::make_shared<FloatWeightedSum>();
    res->AddInPlace(std::move(lhs));
    res->SubInPlace(std::move(rhs));
    return res;
  }
  auto res = std::make_shared<IntWeightedSum>();
  res->AddInPlace(std::move(lhs));
  return res->SubInPlace(std::move(rhs));
}

IntWeightedSum::~IntWeightedSum() {
  ReleaseLinearExprs(unflattened_exprs_);
}

bool IntWeightedSum::Canonicalize() const {
  std::vector<std::shared_ptr<LinearExpr>> to_release;
  bool ok;
  {
    absl::MutexLock lock(canonicalize_mutex_);
    if (!ok_) return false;
    if (is_canonical_) return true;
    ok_ = CanonicalizeWeightedSum<int64_t, IntExprVisitor>(
        vars_, coeffs_, unflattened_exprs_, offset_, &to_release,
        [&](IntExprVisitor& lin) {
          return lin.Process(&vars_, &coeffs_, &offset_);
        });
    is_canonical_ = ok_;
    ok = ok_;
  }
  ReleaseLinearExprs(to_release);
  return ok;
}

void IntWeightedSum::AddVarCoeffInPlace(std::shared_ptr<IntVar> var,
                                        int64_t coeff) {
  if (coeff == 0) return;
  if (is_canonical_ && !vars_.empty()) {
    const int prev_index = vars_.back()->index();
    const int cur_index = var->index();
    if (cur_index == prev_index) {
      coeffs_.back() += coeff;
      if (coeffs_.back() == 0) {
        vars_.pop_back();
        coeffs_.pop_back();
      }
      return;
    }
    if (cur_index < prev_index) {
      is_canonical_ = false;
    }
  }
  vars_.push_back(std::move(var));
  coeffs_.push_back(coeff);
}

void IntWeightedSum::AddScaledExprInPlace(std::shared_ptr<LinearExpr> expr,
                                          int64_t scale) {
  switch (expr->kind()) {
    case ExprKind::kIntVar:
      AddVarCoeffInPlace(std::static_pointer_cast<IntVar>(std::move(expr)),
                         scale);
      return;
    case ExprKind::kNotBoolVar: {
      const auto* not_var = static_cast<const NotBooleanVariable*>(expr.get());
      AddVarCoeffInPlace(std::make_shared<IntVar>(not_var->model_proto(),
                                                  not_var->var_index()),
                         -scale);
      offset_ += scale;
      return;
    }
    case ExprKind::kIntConstant:
      offset_ += static_cast<const IntConstant*>(expr.get())->value() * scale;
      return;
    case ExprKind::kIntAffine: {
      const auto* aff = static_cast<const IntAffine*>(expr.get());
      const int64_t c = aff->coefficient() * scale;
      std::shared_ptr<LinearExpr> inner = aff->expression();
      if (c == 0) {
        if (inner->kind() == ExprKind::kIntVar ||
            inner->kind() == ExprKind::kNotBoolVar ||
            inner->kind() == ExprKind::kIntConstant) {
          offset_ += aff->offset() * scale;
          return;
        }
        unflattened_exprs_.push_back(scale == 1 ? std::move(expr)
                                                : expr->MulInt(scale));
        is_canonical_ = false;
        return;
      }
      if (inner->kind() == ExprKind::kIntVar) {
        AddVarCoeffInPlace(std::static_pointer_cast<IntVar>(std::move(inner)),
                           c);
        offset_ += aff->offset() * scale;
        return;
      }
      if (inner->kind() == ExprKind::kNotBoolVar) {
        const auto* not_var =
            static_cast<const NotBooleanVariable*>(inner.get());
        AddVarCoeffInPlace(std::make_shared<IntVar>(not_var->model_proto(),
                                                    not_var->var_index()),
                           -c);
        offset_ += c + aff->offset() * scale;
        return;
      }
      unflattened_exprs_.push_back(scale == 1 ? std::move(expr)
                                              : expr->MulInt(scale));
      is_canonical_ = false;
      return;
    }
    default:
      unflattened_exprs_.push_back(scale == 1 ? std::move(expr)
                                              : expr->MulInt(scale));
      is_canonical_ = false;
      return;
  }
}

std::shared_ptr<FloatWeightedSum> IntWeightedSum::PromoteToFloatInPlace(
    double extra_offset) {
  std::vector<double> float_coeffs;
  float_coeffs.reserve(coeffs_.size());
  for (const int64_t c : coeffs_) {
    float_coeffs.push_back(static_cast<double>(c));
  }
  const double total_offset = static_cast<double>(offset_) + extra_offset;
  const bool canonical = is_canonical_;
  coeffs_.clear();
  offset_ = 0;
  return std::make_shared<FloatWeightedSum>(
      std::move(vars_), std::move(float_coeffs), std::move(unflattened_exprs_),
      total_offset, canonical);
}

std::shared_ptr<LinearExpr> IntWeightedSum::AddInPlace(
    std::shared_ptr<LinearExpr> expr) {
  if (expr->IsFloatType()) {
    return PromoteToFloatInPlace(0.0)->AddInPlace(std::move(expr));
  }
  AddScaledExprInPlace(std::move(expr), 1);
  return shared_from_this();
}

std::shared_ptr<LinearExpr> IntWeightedSum::SubInPlace(
    std::shared_ptr<LinearExpr> expr) {
  if (expr->IsFloatType()) {
    return PromoteToFloatInPlace(0.0)->SubInPlace(std::move(expr));
  }
  AddScaledExprInPlace(std::move(expr), -1);
  return shared_from_this();
}

std::shared_ptr<LinearExpr> IntWeightedSum::AddIntInPlace(int64_t cst) {
  offset_ += cst;
  return shared_from_this();
}

std::shared_ptr<LinearExpr> IntWeightedSum::AddFloatInPlace(double cst) {
  if (cst == 0.0) return shared_from_this();
  return PromoteToFloatInPlace(cst);
}

void IntWeightedSum::VisitAsFloat(FloatExprVisitor& lin, double c) {
  absl::MutexLock lock(canonicalize_mutex_);
  for (int i = 0; i < vars_.size(); ++i) {
    lin.AddVarCoeff(vars_[i], coeffs_[i] * c);
  }
  for (const auto& e : unflattened_exprs_) {
    lin.AddToProcess(e, c);
  }
  lin.AddConstant(offset_ * c);
}

bool IntWeightedSum::VisitAsInt(IntExprVisitor& lin, int64_t c) {
  absl::MutexLock lock(canonicalize_mutex_);
  if (!ok_) return false;
  for (int i = 0; i < vars_.size(); ++i) {
    lin.AddVarCoeff(vars_[i], coeffs_[i] * c);
  }
  for (const auto& e : unflattened_exprs_) {
    lin.AddToProcess(e, c);
  }
  lin.AddConstant(offset_ * c);
  return true;
}

std::string IntWeightedSum::ToString() const {
  Canonicalize();
  if (vars_.empty() && unflattened_exprs_.empty()) {
    return absl::StrCat(offset_);
  }

  std::string s = "(";
  bool first_printed = true;
  for (int i = 0; i < vars_.size(); ++i) {
    if (coeffs_[i] == 0) continue;
    if (first_printed) {
      first_printed = false;
      if (coeffs_[i] == 1) {
        absl::StrAppend(&s, vars_[i]->ToString());
      } else if (coeffs_[i] == -1) {
        absl::StrAppend(&s, "-", vars_[i]->ToString());
      } else {
        absl::StrAppend(&s, coeffs_[i], " * ", vars_[i]->ToString());
      }
    } else {
      if (coeffs_[i] == 1) {
        absl::StrAppend(&s, " + ", vars_[i]->ToString());
      } else if (coeffs_[i] == -1) {
        absl::StrAppend(&s, " - ", vars_[i]->ToString());
      } else if (coeffs_[i] > 1) {
        absl::StrAppend(&s, " + ", coeffs_[i], " * ", vars_[i]->ToString());
      } else {
        absl::StrAppend(&s, " - ", -coeffs_[i], " * ", vars_[i]->ToString());
      }
    }
  }
  for (const auto& e : unflattened_exprs_) {
    if (first_printed) {
      first_printed = false;
      absl::StrAppend(&s, e->ToString());
    } else {
      absl::StrAppend(&s, " + ", e->ToString());
    }
  }
  // If there are no terms, just print the offset.
  if (first_printed) {
    return absl::StrCat(offset_);
  }

  // If there is an offset, print it.
  if (offset_ != 0) {
    if (offset_ > 0) {
      absl::StrAppend(&s, " + ", offset_);
    } else {
      absl::StrAppend(&s, " - ", -offset_);
    }
  }
  absl::StrAppend(&s, ")");
  return s;
}

std::string IntWeightedSum::DebugString() const {
  if (Canonicalize()) {
    return absl::StrCat(
        "IntWeightedSum([",
        absl::StrJoin(vars_, ", ",
                      [](std::string* out, const std::shared_ptr<IntVar>& var) {
                        absl::StrAppend(out, var->DebugString());
                      }),
        "], [", absl::StrJoin(coeffs_, ", "), "], ", offset_, ")");
  }
  return absl::StrCat(
      "IntWeightedSum([",
      absl::StrJoin(vars_, ", ",
                    [](std::string* out, const std::shared_ptr<IntVar>& var) {
                      absl::StrAppend(out, var->DebugString());
                    }),
      "], [", absl::StrJoin(coeffs_, ", "), "], unflattened=[",
      absl::StrJoin(
          unflattened_exprs_, ", ",
          [](std::string* out, const std::shared_ptr<LinearExpr>& expr) {
            absl::StrAppend(out, expr->DebugString());
          }),
      "], ", offset_, ")");
}

void FloatConstant::VisitAsFloat(FloatExprVisitor& lin, double c) {
  lin.AddConstant(value_ * c);
}

std::string FloatConstant::ToString() const { return absl::StrCat(value_); }

std::string FloatConstant::DebugString() const {
  return absl::StrCat("FloatConstant(", RoundTripDoubleFormat(value_), ")");
}

namespace {

// Write nested affine expressions into one string. The root owns the entire
// chain, so we can revisit the nodes in reverse order to close each term.
std::string FormatAffine(const LinearExpr& root, bool debug) {
  using Kind = LinearExpr::ExprKind;
  std::string result;
  std::vector<const LinearExpr*> chain;
  const auto append_prefix = [&](const auto& affine, absl::string_view name) {
    const auto coeff = affine.coefficient();
    if (debug) {
      absl::StrAppend(&result, name, "(expr=");
    } else {
      result.push_back('(');
      if (coeff == -1) {
        result.push_back('-');
      } else if (coeff != 1) {
        absl::StrAppend(&result, coeff, " * ");
      }
    }
    return affine.expression().get();
  };
  const LinearExpr* expr = &root;
  while (expr->kind() == Kind::kIntAffine ||
         expr->kind() == Kind::kFloatAffine) {
    chain.push_back(expr);
    if (expr->kind() == Kind::kIntAffine) {
      expr = append_prefix(static_cast<const IntAffine&>(*expr), "IntAffine");
    } else {
      expr =
          append_prefix(static_cast<const FloatAffine&>(*expr), "FloatAffine");
    }
  }
  result += debug ? expr->DebugString() : expr->ToString();

  const auto append_suffix = [&](const auto& affine) {
    const auto offset = affine.offset();
    if (debug) {
      absl::StrAppend(&result, ", coeff=", affine.coefficient(),
                      ", offset=", offset);
    } else if (offset > 0) {
      absl::StrAppend(&result, " + ", offset);
    } else if (offset < 0) {
      if constexpr (std::is_integral_v<decltype(offset)>) {
        // The magnitude of INT64_MIN only fits in an unsigned integer.
        absl::StrAppend(&result, " - ",
                        uint64_t{0} - static_cast<uint64_t>(offset));
      } else {
        absl::StrAppend(&result, " - ", -offset);
      }
    }
    result.push_back(')');
  };
  for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
    if ((*it)->kind() == Kind::kIntAffine) {
      append_suffix(static_cast<const IntAffine&>(**it));
    } else {
      append_suffix(static_cast<const FloatAffine&>(**it));
    }
  }
  return result;
}

}  // namespace

FloatAffine::FloatAffine(std::shared_ptr<LinearExpr> expr, double coeff,
                         double offset)
    : expr_(std::move(expr)), coeff_(coeff), offset_(offset) {}

FloatAffine::~FloatAffine() { ReleaseAffineChild(expr_); }

void FloatAffine::VisitAsFloat(FloatExprVisitor& lin, double c) {
  lin.AddToProcess(expr_, c * coeff_);
  lin.AddConstant(offset_ * c);
}

std::string FloatAffine::ToString() const {
  return FormatAffine(*this, /*debug=*/false);
}

std::string FloatAffine::DebugString() const {
  return FormatAffine(*this, /*debug=*/true);
}

std::shared_ptr<LinearExpr> FloatAffine::AddInt(int64_t cst) {
  if (cst == 0) return shared_from_this();
  return LinearExpr::AffineFloat(expr_, coeff_,
                                 offset_ + static_cast<double>(cst));
}

std::shared_ptr<LinearExpr> FloatAffine::SubInt(int64_t cst) {
  if (cst == 0) return shared_from_this();
  return LinearExpr::AffineFloat(expr_, coeff_,
                                 offset_ - static_cast<double>(cst));
}

std::shared_ptr<LinearExpr> FloatAffine::RSubInt(int64_t cst) {
  return LinearExpr::AffineFloat(expr_, -coeff_,
                                 static_cast<double>(cst) - offset_);
}

std::shared_ptr<LinearExpr> FloatAffine::MulInt(int64_t cst) {
  if (cst == 0) return std::make_shared<IntConstant>(0);
  if (cst == 1) return shared_from_this();
  const double d = static_cast<double>(cst);
  return LinearExpr::AffineFloat(expr_, coeff_ * d, offset_ * d);
}

std::shared_ptr<LinearExpr> FloatAffine::Neg() {
  return LinearExpr::AffineFloat(expr_, -coeff_, -offset_);
}

IntAffine::IntAffine(std::shared_ptr<LinearExpr> expr, int64_t coeff,
                     int64_t offset)
    : expr_(std::move(expr)), coeff_(coeff), offset_(offset) {}

IntAffine::~IntAffine() { ReleaseAffineChild(expr_); }

bool IntAffine::VisitAsInt(IntExprVisitor& lin, int64_t c) {
  lin.AddToProcess(expr_, c * coeff_);
  lin.AddConstant(offset_ * c);
  return true;
}

void IntAffine::VisitAsFloat(FloatExprVisitor& lin, double c) {
  lin.AddToProcess(expr_, c * coeff_);
  lin.AddConstant(offset_ * c);
}

std::string IntAffine::ToString() const {
  return FormatAffine(*this, /*debug=*/false);
}

std::string IntAffine::DebugString() const {
  return FormatAffine(*this, /*debug=*/true);
}

std::shared_ptr<LinearExpr> IntAffine::AddInt(int64_t cst) {
  if (cst == 0) return shared_from_this();
  return LinearExpr::AffineInt(expr_, coeff_, offset_ + cst);
}

std::shared_ptr<LinearExpr> IntAffine::SubInt(int64_t cst) {
  if (cst == 0) return shared_from_this();
  return LinearExpr::AffineInt(expr_, coeff_, offset_ - cst);
}

std::shared_ptr<LinearExpr> IntAffine::RSubInt(int64_t cst) {
  return LinearExpr::AffineInt(expr_, -coeff_, cst - offset_);
}

std::shared_ptr<LinearExpr> IntAffine::MulInt(int64_t cst) {
  if (cst == 0) return std::make_shared<IntConstant>(0);
  if (cst == 1) return shared_from_this();
  return LinearExpr::AffineInt(expr_, coeff_ * cst, offset_ * cst);
}

std::shared_ptr<LinearExpr> IntAffine::Neg() {
  return LinearExpr::AffineInt(expr_, -coeff_, -offset_);
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::Eq(
    const std::shared_ptr<LinearExpr>& rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(), rhs,
                                                   Domain(0));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::EqCst(int64_t rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(),
                                                   Domain(rhs));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::Ne(
    const std::shared_ptr<LinearExpr>& rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(), rhs,
                                                   Domain(0).Complement());
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::NeCst(int64_t rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(),
                                                   Domain(rhs).Complement());
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::Le(
    const std::shared_ptr<LinearExpr>& rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(), rhs,
                                                   Domain(kint64min, 0));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::LeCst(int64_t rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(),
                                                   Domain(kint64min, rhs));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::Lt(
    const std::shared_ptr<LinearExpr>& rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(), rhs,
                                                   Domain(kint64min, -1));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::LtCst(int64_t rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(),
                                                   Domain(kint64min, rhs - 1));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::Ge(
    const std::shared_ptr<LinearExpr>& rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(), rhs,
                                                   Domain(0, kint64max));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::GeCst(int64_t rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(),
                                                   Domain(rhs, kint64max));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::Gt(
    const std::shared_ptr<LinearExpr>& rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(), rhs,
                                                   Domain(1, kint64max));
}

std::shared_ptr<BoundedLinearExpression> LinearExpr::GtCst(int64_t rhs) {
  return std::make_shared<BoundedLinearExpression>(shared_from_this(),
                                                   Domain(rhs + 1, kint64max));
}

void IntExprVisitor::AddToProcess(const std::shared_ptr<LinearExpr>& expr,
                                  int64_t coeff) {
  to_process_.push_back(std::make_pair(expr, coeff));
}

void IntExprVisitor::AddConstant(int64_t constant) { offset_ += constant; }

void IntExprVisitor::AddVarCoeff(const std::shared_ptr<IntVar>& var,
                                 int64_t coeff) {
  canonical_terms_[var] += coeff;
}

bool IntExprVisitor::ProcessAll() {
  while (!to_process_.empty()) {
    const auto [expr, coeff] = to_process_.back();
    to_process_.pop_back();
    if (!expr->VisitAsInt(*this, coeff)) return false;
  }
  return true;
}

bool IntExprVisitor::Process(std::vector<std::shared_ptr<IntVar>>* vars,
                             std::vector<int64_t>* coeffs, int64_t* offset) {
  if (!ProcessAll()) return false;
  vars->clear();
  coeffs->clear();
  for (const auto& [var, coeff] : canonical_terms_) {
    if (coeff == 0) continue;
    vars->push_back(var);
    coeffs->push_back(coeff);
  }
  *offset = offset_;
  return true;
}

bool IntExprVisitor::Evaluate(const CpSolverResponse& solution,
                              int64_t* value) {
  if (!ProcessAll()) return false;

  *value = offset_;
  for (const auto& [var, coeff] : canonical_terms_) {
    if (coeff == 0) continue;
    *value += coeff * solution.solution(var->index());
  }
  return true;
}

// TODO(user): This hash method does not distinguish between variables with
// the same index and different models.
int64_t Literal::Hash() const { return absl::HashOf(index()); }

bool IntVarComparator::operator()(const std::shared_ptr<IntVar>& lhs,
                                  const std::shared_ptr<IntVar>& rhs) const {
  return lhs->index() < rhs->index();
}

std::string IntVar::name() const {
  if (model_proto_ == nullptr || index_ >= model_proto_->variables_size()) {
    return "";
  }
  return model_proto_->variables(index_).name();
}

void IntVar::SetName(absl::string_view name) {
  if (model_proto_ == nullptr || index_ >= model_proto_->variables_size()) {
    return;
  }
  if (name.empty()) {
    model_proto_->mutable_variables(index_)->clear_name();
  } else {
    model_proto_->mutable_variables(index_)->set_name(name);
  }
}

Domain IntVar::domain() const {
  if (model_proto_ == nullptr || index_ >= model_proto_->variables_size()) {
    return Domain();
  }
  return ReadDomainFromProto(model_proto_->variables(index_));
}

void IntVar::SetDomain(const Domain& domain) {
  if (model_proto_ == nullptr || index_ >= model_proto_->variables_size()) {
    return;
  }
  FillDomainInProto(domain, model_proto_->mutable_variables(index_));
}

std::shared_ptr<CpModelProto> IntVar::model_proto() const {
  return model_proto_;
}

IntegerVariableProto* IntVar::proto() const {
  if (model_proto_ == nullptr || index_ >= model_proto_->variables_size()) {
    return nullptr;
  }
  return model_proto_->mutable_variables(index_);
}

bool IntVar::is_boolean() const {
  IntegerVariableProto* var_proto = proto();
  if (var_proto == nullptr) return false;
  return var_proto->domain_size() == 2 && var_proto->domain(0) >= 0 &&
         var_proto->domain(1) <= 1;
}

bool IntVar::is_fixed() const {
  IntegerVariableProto* var_proto = proto();
  if (var_proto == nullptr) return false;
  return var_proto->domain_size() == 2 &&
         var_proto->domain(0) == var_proto->domain(1);
}

std::shared_ptr<Literal> IntVar::negated() const {
  return std::make_shared<NotBooleanVariable>(model_proto_, index_);
}

namespace {
std::string VarDomainToString(IntegerVariableProto* var_proto) {
  std::string domain_str;
  for (int i = 0; i < var_proto->domain_size(); i += 2) {
    const int64_t lb = var_proto->domain(i);
    const int64_t ub = var_proto->domain(i + 1);
    if (i > 0) absl::StrAppend(&domain_str, ", ");
    if (lb == ub) {
      absl::StrAppend(&domain_str, lb);
    } else {
      absl::StrAppend(&domain_str, lb, "..", ub);
    }
  }
  return domain_str;
}

}  // namespace

std::string IntVar::ToString() const {
  std::string var_name = name();
  IntegerVariableProto* var_proto = proto();
  if (var_name.empty()) {
    if (is_fixed() && var_proto != nullptr && var_proto->domain_size() >= 2) {
      return absl::StrCat(var_proto->domain(0));
    } else if (is_boolean()) {
      return absl::StrCat("b", index_);
    } else {
      return absl::StrCat("x", index_);
    }
  }
  return var_name;
}

std::string IntVar::DebugString() const {
  std::string var_name = name();
  if (var_name.empty()) {
    if (is_boolean()) {
      var_name = absl::StrCat("b", index_);
    } else {
      var_name = absl::StrCat("x", index_);
    }
  }
  IntegerVariableProto* var_proto = proto();
  if (var_proto == nullptr) return var_name;
  return absl::StrCat(var_name, "(", VarDomainToString(var_proto), ")");
}

int NotBooleanVariable::index() const { return NegatedRef(var_index_); }

/**
 * Returns the negation of the current literal, that is the original Boolean
 * variable.
 */
std::shared_ptr<Literal> NotBooleanVariable::negated() const {
  return std::make_shared<IntVar>(model_proto_, var_index_);
}

bool NotBooleanVariable::VisitAsInt(IntExprVisitor& lin, int64_t c) {
  lin.AddVarCoeff(std::make_shared<IntVar>(model_proto_, var_index_), -c);
  lin.AddConstant(c);
  return true;
}

void NotBooleanVariable::VisitAsFloat(FloatExprVisitor& lin, double c) {
  lin.AddVarCoeff(std::make_shared<IntVar>(model_proto_, var_index_), -c);
  lin.AddConstant(c);
}

std::string NotBooleanVariable::ToString() const {
  return absl::StrCat("not(", negated()->ToString(), ")");
}

std::string NotBooleanVariable::DebugString() const {
  return absl::StrCat("NotBooleanVariable(var_index=", var_index_, ")");
}

BoundedLinearExpression::BoundedLinearExpression(
    const std::shared_ptr<LinearExpr>& expr, const Domain& bounds)
    : bounds_(bounds) {
  if (expr->kind() == LinearExpr::ExprKind::kIntWeightedSum) {
    const auto* flat = static_cast<const IntWeightedSum*>(expr.get());
    flat->Canonicalize();
    ok_ = flat->ok();
    if (ok_) {
      vars_ = flat->vars();
      coeffs_ = flat->coeffs();
      offset_ = flat->offset();
    }
    return;
  }
  IntExprVisitor lin;
  lin.AddToProcess(expr, 1);
  ok_ = lin.Process(&vars_, &coeffs_, &offset_);
}

BoundedLinearExpression::BoundedLinearExpression(
    const std::shared_ptr<LinearExpr>& pos,
    const std::shared_ptr<LinearExpr>& neg, const Domain& bounds)
    : bounds_(bounds) {
  IntExprVisitor lin;
  lin.AddToProcess(pos, 1);
  lin.AddToProcess(neg, -1);
  ok_ = lin.Process(&vars_, &coeffs_, &offset_);
}

const Domain& BoundedLinearExpression::bounds() const { return bounds_; }
const std::vector<std::shared_ptr<IntVar>>& BoundedLinearExpression::vars()
    const {
  return vars_;
}
const std::vector<int64_t>& BoundedLinearExpression::coeffs() const {
  return coeffs_;
}
int64_t BoundedLinearExpression::offset() const { return offset_; }

bool BoundedLinearExpression::ok() const { return ok_; }

std::string BoundedLinearExpression::ToString() const {
  if (!ok_) return "Invalid BoundedLinearExpression";
  std::string s;
  if (vars_.empty()) {
    s = absl::StrCat(offset_);
  } else if (vars_.size() == 1) {
    const std::string var_name = vars_[0]->ToString();
    if (coeffs_[0] == 1) {
      s = var_name;
    } else if (coeffs_[0] == -1) {
      s = absl::StrCat("-", var_name);
    } else {
      s = absl::StrCat(coeffs_[0], " * ", var_name);
    }
    if (offset_ > 0) {
      absl::StrAppend(&s, " + ", offset_);
    } else if (offset_ < 0) {
      absl::StrAppend(&s, " - ", -offset_);
    }
  } else {
    s = "(";
    for (int i = 0; i < vars_.size(); ++i) {
      const std::string var_name = vars_[i]->ToString();
      if (i == 0) {
        if (coeffs_[i] == 1) {
          absl::StrAppend(&s, var_name);
        } else if (coeffs_[i] == -1) {
          absl::StrAppend(&s, "-", var_name);
        } else {
          absl::StrAppend(&s, coeffs_[i], " * ", var_name);
        }
      } else {
        if (coeffs_[i] == 1) {
          absl::StrAppend(&s, " + ", var_name);
        } else if (coeffs_[i] == -1) {
          absl::StrAppend(&s, " - ", var_name);
        } else if (coeffs_[i] > 1) {
          absl::StrAppend(&s, " + ", coeffs_[i], " * ", var_name);
        } else {
          absl::StrAppend(&s, " - ", -coeffs_[i], " * ", var_name);
        }
      }
    }
    if (offset_ > 0) {
      absl::StrAppend(&s, " + ", offset_);
    } else if (offset_ < 0) {
      absl::StrAppend(&s, " - ", -offset_);
    }
    absl::StrAppend(&s, ")");
  }
  if (bounds_.IsFixed()) {
    absl::StrAppend(&s, " == ", bounds_.Min());
  } else if (bounds_.NumIntervals() == 1) {
    if (bounds_.Min() == kint64min) {
      if (bounds_.Max() == kint64max) {
        return absl::StrCat("True (unbounded expr ", s, ")");
      } else {
        absl::StrAppend(&s, " <= ", bounds_.Max());
      }
    } else if (bounds_.Max() == kint64max) {
      absl::StrAppend(&s, " >= ", bounds_.Min());
    } else {
      return absl::StrCat(bounds_.Min(), " <= ", s, " <= ", bounds_.Max());
    }
  } else if (bounds_.Complement().IsFixed()) {
    absl::StrAppend(&s, " != ", bounds_.Complement().Min());
  } else {
    absl::StrAppend(&s, " in ", bounds_.ToString());
  }
  return s;
}

std::string BoundedLinearExpression::DebugString() const {
  if (!ok_) return "Invalid BoundedLinearExpression";
  return absl::StrCat(
      "BoundedLinearExpression(vars=[",
      absl::StrJoin(vars_, ", ",
                    [](std::string* out, const std::shared_ptr<IntVar>& var) {
                      absl::StrAppend(out, var->DebugString());
                    }),
      "], coeffs=[", absl::StrJoin(coeffs_, ", "), "], offset=", offset_,
      ", bounds=", bounds_.ToString(), ")");
}

bool BoundedLinearExpression::CastToBool(bool* result) const {
  if (!ok_) return false;
  const bool is_zero = bounds_.IsFixed() && bounds_.FixedValue() == 0;
  const Domain complement = bounds_.Complement();
  const bool is_all_but_zero =
      complement.IsFixed() && complement.FixedValue() == 0;
  if (is_zero || is_all_but_zero) {
    if (vars_.empty()) {
      *result = is_zero;
      return true;
    } else if (vars_.size() == 2 && coeffs_[0] + coeffs_[1] == 0 &&
               std::abs(coeffs_[0]) == 1) {
      *result = is_all_but_zero;
      return true;
    }
  }
  return false;
}

}  // namespace python
}  // namespace sat
}  // namespace operations_research
