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

#ifndef ORTOOLS_SAT_CP_MODEL_UTILS_H_
#define ORTOOLS_SAT_CP_MODEL_UTILS_H_

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_set.h"
#include "absl/flags/declare.h"
#include "absl/functional/function_ref.h"
#include "absl/log/check.h"
#include "absl/strings/match.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/message.h"
#include "google/protobuf/text_format.h"
#include "ortools/base/base_export.h"
#include "ortools/base/hash.h"
#include "ortools/base/macros/os_support.h"
#include "ortools/base/options.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/util/bitset.h"
#include "ortools/util/sorted_interval_list.h"

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_FILE)
static_assert(operations_research::kTargetOsSupportsFile);
#include "ortools/base/helpers.h"
#else
static_assert(!operations_research::kTargetOsSupportsFile);
#endif  // defined(ORTOOLS_TARGET_OS_SUPPORTS_FILE)

#ifndef SWIG
OR_DLL ABSL_DECLARE_FLAG(bool, cp_model_dump_models);
OR_DLL ABSL_DECLARE_FLAG(std::string, cp_model_dump_prefix);
OR_DLL ABSL_DECLARE_FLAG(bool, cp_model_dump_problematic_lns);
OR_DLL ABSL_DECLARE_FLAG(bool, cp_model_dump_submodels);
#endif

namespace operations_research {
namespace sat {

// Small utility functions to deal with negative literal references in
// CpModelProto. This should not be used for variables since all our variable
// references should just be positive.
inline int NegatedRef(int ref) { return -ref - 1; }
inline int PositiveRef(int ref) { return std::max(ref, NegatedRef(ref)); }
inline bool RefIsPositive(int ref) { return ref >= 0; }

// If `lits` (sorted in ascending signed-int order) contains both `~x` and `x`
// for some variable `x`, returns `x >= 0`; otherwise returns -1.
inline int FindComplementaryVarInSortedLiterals(absl::Span<const int> lits) {
  DCHECK(absl::c_is_sorted(lits));
  // Since `lits` is sorted ascending, negated literals (`-var - 1 < 0`) at the
  // front and positive literals (`var >= 0`) at the back both appear in
  // descending `var` order as `left` advances and `right` retreats.
  int left = 0;
  int right = static_cast<int>(lits.size()) - 1;
  while (left < right && !RefIsPositive(lits[left]) &&
         RefIsPositive(lits[right])) {
    const int neg_var = PositiveRef(lits[left]);
    const int pos_var = lits[right];
    if (neg_var == pos_var) return pos_var;
    if (neg_var > pos_var) {
      ++left;
    } else {
      --right;
    }
  }
  return -1;
}

inline bool SortedLiteralsHaveOppositePair(absl::Span<const int> lits) {
  return FindComplementaryVarInSortedLiterals(lits) != -1;
}

// Returns true iff sorted literal lists `a` and `b` contain complementary
// literals (`lit` in `a` and `NegatedRef(lit)` in `b`).
inline bool SortedLiteralsHaveOppositeAcross(absl::Span<const int> a,
                                             absl::Span<const int> b) {
  DCHECK(absl::c_is_sorted(a));
  DCHECK(absl::c_is_sorted(b));
  // Since `b` is sorted ascending, `NegatedRef(b[j])` is sorted ascending as
  // `j` decreases.
  int i = 0;
  int j = static_cast<int>(b.size()) - 1;
  while (i < a.size() && j >= 0) {
    const int neg_b = NegatedRef(b[j]);
    if (a[i] == neg_b) return true;
    if (a[i] < neg_b) {
      ++i;
    } else {
      --j;
    }
  }
  return false;
}

// Small utility functions to deal with half-reified constraints.
inline bool HasEnforcementLiteral(const ConstraintProto& ct) {
  return !ct.enforcement_literal().empty();
}
inline int EnforcementLiteral(const ConstraintProto& ct) {
  return ct.enforcement_literal(0);
}

struct AffineExpr {
  static constexpr AffineExpr Const(int64_t cst) {
    return {.var = -1, .coeff = 0, .offset = cst};
  }
  static constexpr AffineExpr Var(int var) {
    return {.var = var, .coeff = 1, .offset = 0};
  }
  constexpr bool is_constant() const { return var < 0 || coeff == 0; }
  int64_t constant_value() const {
    DCHECK(is_constant());
    return offset;
  }

  // The variable in the CpModelProto (-1 if constant).
  int var = -1;
  // Coefficient of the variable.
  int64_t coeff = 0;
  // Constant offset.
  int64_t offset = 0;

  bool operator==(const AffineExpr& o) const {
    return var == o.var && coeff == o.coeff && offset == o.offset;
  }
  template <typename H>
  friend H AbslHashValue(H h, const AffineExpr& expr) {
    return H::combine(std::move(h), expr.var, expr.coeff, expr.offset);
  }

  // Evaluates `var * coeff + offset` against `solution`.
  int64_t ValueAt(absl::Span<const int64_t> solution) const {
    if (is_constant()) return offset;
    DCHECK_LT(var, solution.size());
    return solution[var] * coeff + offset;
  }

  std::string ToString() const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const AffineExpr& expr) {
    sink.Append(expr.ToString());
  }
};

AffineExpr GetAffineExpr(const LinearExpressionProto& expr);

// Evaluates the minimum and maximum possible values of an affine expression
// given the variable domains in the CpModelProto.
int64_t GetAffineExprMin(const AffineExpr& expr,
                         const CpModelProto& model_proto);
int64_t GetAffineExprMax(const AffineExpr& expr,
                         const CpModelProto& model_proto);

// Returns the gcd of the given LinearExpressionProto.
// Specifying the second argument will take the gcd with it.
int64_t LinearExpressionGcd(const LinearExpressionProto& expr, int64_t gcd = 0);

// Divide the expression in place by 'divisor'.
// It will DCHECK that 'divisor' divides all constants.
void DivideLinearExpression(int64_t divisor, LinearExpressionProto* expr);

// Fills the target as negated ref.
void SetToNegatedLinearExpression(const LinearExpressionProto& input_expr,
                                  LinearExpressionProto* output_negated_expr);

// Collects all the references used by a constraint. This function is used in a
// few places to have a "generic" code dealing with constraints. Note that the
// enforcement_literal is NOT counted here and that the vectors can have
// duplicates.
struct IndexReferences {
  std::vector<int> variables;
  std::vector<int> literals;
};
IndexReferences GetReferencesUsedByConstraint(const ConstraintProto& ct);
void GetReferencesUsedByConstraint(const ConstraintProto& ct,
                                   std::vector<int>* variables,
                                   std::vector<int>* literals);

// Applies the given function to all variables/literals/intervals indices of the
// constraint. This function is used in a few places to have a "generic" code
// dealing with constraints.
void ApplyToAllVariableIndices(absl::FunctionRef<void(int*)> function,
                               ConstraintProto* ct);
void ApplyToAllLiteralIndices(absl::FunctionRef<void(int*)> function,
                              ConstraintProto* ct);
// If `filter` is true, entries mapped to -1 are removed (along with their
// paired interval in `no_overlap_2d` or demand in `cumulative`).
void ApplyToAllIntervalIndices(absl::FunctionRef<void(int*)> function,
                               ConstraintProto* ct, bool filter = false);

// Applies the given function to all LinearExpressionProto fields of the
// constraint.
void ApplyToAllLinearExpressions(
    absl::FunctionRef<void(LinearExpressionProto* expr)> function,
    ConstraintProto* ct);
void ApplyToAllLinearExpressions(
    absl::FunctionRef<void(const LinearExpressionProto& expr)> function,
    const ConstraintProto& ct);

// Applies the given function to all the indices of CpModelProto.int64_arrays
// referenced by the constraint.
void ApplyToAllSharedArrayIndices(absl::FunctionRef<void(int*)> function,
                                  ConstraintProto* ct);

// Returns the flattened tuples of a table constraint, or one of the transition
// lists of an automaton constraint, whether they are stored inline or in
// `model.int64_arrays()`. The indices must be valid (see ValidateCpModel()).
absl::Span<const int64_t> GetTableValues(const CpModelProto& model,
                                         const TableConstraintProto& table);
absl::Span<const int64_t> GetAutomatonTransitionTails(
    const CpModelProto& model, const AutomatonConstraintProto& automaton);
absl::Span<const int64_t> GetAutomatonTransitionHeads(
    const CpModelProto& model, const AutomatonConstraintProto& automaton);
absl::Span<const int64_t> GetAutomatonTransitionLabels(
    const CpModelProto& model, const AutomatonConstraintProto& automaton);

// Removes the entries of `model->int64_arrays()` that no constraint references
// and remaps the indices of the remaining ones.
void RemoveUnusedSharedArrays(CpModelProto* model);

// Moves every non-empty inline table tuple list or automaton transition list
// whose exact content appears in at least two constraints to a new entry of
// `model->int64_arrays()` referenced by all these constraints. This is meant
// for model writers that do not deduplicate these lists themselves.
void ShareDuplicateArrays(CpModelProto* model);

// Returns the name of the ConstraintProto::ConstraintCase oneof enum.
// NOTE(user): There is no such function in the proto API as of 16/01/2017.
constexpr absl::string_view ConstraintCaseName(
    ConstraintProto::ConstraintCase constraint_case);

// Returns the sorted list of variables used by a constraint.
// Note that this includes variables used as literals.
std::vector<int> UsedVariables(const ConstraintProto& ct);

// Returns the sorted list of intervals used by a constraint.
std::vector<int> UsedIntervals(const ConstraintProto& ct);

// Insert/Remove variables from an interval constraint into a bitset.
inline void InsertVariablesFromInterval(const CpModelProto& model_proto,
                                        int index, Bitset64<int>& output) {
  const ConstraintProto& ct = model_proto.constraints(index);
  for (const int ref : ct.enforcement_literal()) output.Set(PositiveRef(ref));
  for (const int var : ct.interval().start().vars()) output.Set(var);
  for (const int var : ct.interval().size().vars()) output.Set(var);
  for (const int var : ct.interval().end().vars()) output.Set(var);
}
inline void RemoveVariablesFromInterval(const CpModelProto& model_proto,
                                        int index, Bitset64<int>& output) {
  const ConstraintProto& ct = model_proto.constraints(index);
  for (const int ref : ct.enforcement_literal()) output.Clear(PositiveRef(ref));
  for (const int var : ct.interval().start().vars()) output.Clear(var);
  for (const int var : ct.interval().size().vars()) output.Clear(var);
  for (const int var : ct.interval().end().vars()) output.Clear(var);
}

// Returns true if a proto.domain() contains the given value.
// The domain is expected to be encoded as a sorted disjoint interval list.
template <typename ProtoWithDomain>
bool DomainInProtoContains(const ProtoWithDomain& proto, int64_t value) {
  for (int i = 0; i < proto.domain_size(); i += 2) {
    if (value >= proto.domain(i) && value <= proto.domain(i + 1)) return true;
  }
  return false;
}

// Serializes a Domain into the domain field of a proto.
template <typename ProtoWithDomain>
void FillDomainInProto(const Domain& domain, ProtoWithDomain* proto) {
  proto->clear_domain();
  proto->mutable_domain()->Reserve(2 * domain.NumIntervals());
  for (const ClosedInterval& interval : domain) {
    proto->add_domain(interval.start);
    proto->add_domain(interval.end);
  }
}

template <typename ProtoWithDomain>
void FillDomainInProto(int64_t lb, int64_t ub, ProtoWithDomain* proto) {
  proto->clear_domain();
  proto->mutable_domain()->Reserve(2);
  proto->add_domain(lb);
  proto->add_domain(ub);
}

template <typename ProtoWithDomain>
void FillDomainInProto(int64_t value, ProtoWithDomain* proto) {
  proto->clear_domain();
  proto->mutable_domain()->Reserve(2);
  proto->add_domain(value);
  proto->add_domain(value);
}

// Reads a Domain from the domain field of a proto.
template <typename ProtoWithDomain>
Domain ReadDomainFromProto(const ProtoWithDomain& proto) {
  return Domain::FromFlatSpanOfIntervals(proto.domain());
}

// Returns the list of values in a given domain.
// This will fail if the domain contains more than one million values.
//
// TODO(user): work directly on the Domain class instead.
template <typename ProtoWithDomain>
std::vector<int64_t> AllValuesInDomain(const ProtoWithDomain& proto) {
  std::vector<int64_t> result;
  for (int i = 0; i < proto.domain_size(); i += 2) {
    for (int64_t v = proto.domain(i); v <= proto.domain(i + 1); ++v) {
      CHECK_LE(result.size(), 1e6);
      result.push_back(v);
    }
  }
  return result;
}

// Scales back an objective value to a double value from the original model.
inline double ScaleObjectiveValue(const CpObjectiveProto& proto,
                                  int64_t value) {
  double result = static_cast<double>(value);
  if (value == kint64min) result = -std::numeric_limits<double>::infinity();
  if (value == kint64max) result = std::numeric_limits<double>::infinity();
  result += proto.offset();
  if (proto.scaling_factor() == 0) return result;
  return proto.scaling_factor() * result;
}

// Removes the objective scaling and offset from the given value.
inline double UnscaleObjectiveValue(const CpObjectiveProto& proto,
                                    double value) {
  double result = value;
  if (proto.scaling_factor() != 0) {
    result /= proto.scaling_factor();
  }
  return result - proto.offset();
}

// Transforms an inner objective value to an "outer" one (original value before
// presolve). Note that the "outer" objective here refers to the integer
// expression of the objective before presolve, but not counting the objective
// offset and/or scaling. So this is not completely in the user-domain.
inline int64_t PostsolveInnerObjectiveValue(const CpObjectiveProto& proto,
                                            int64_t value) {
  if (value == kint64min || value == kint64max) return value;
  if (proto.integer_scaling_factor() == 0) {
    return value + proto.integer_before_offset();
  }
  return (value + proto.integer_before_offset()) *
             proto.integer_scaling_factor() +
         proto.integer_after_offset();
}

// Inverse of PostsolveInnerObjectiveValue(). See the comments above.
inline int64_t PresolveInnerObjectiveValue(const CpObjectiveProto& proto,
                                           int64_t value) {
  if (proto.integer_scaling_factor() == 0) {
    return value - proto.integer_before_offset();
  }
  return (value - proto.integer_after_offset()) /
             proto.integer_scaling_factor() -
         proto.integer_before_offset();
}

// Computes the "inner" objective of a response that contains a solution.
// This is the objective without offset and scaling. Call ScaleObjectiveValue()
// to get the user-facing objective.
int64_t ComputeInnerObjective(const CpObjectiveProto& objective,
                              absl::Span<const int64_t> solution);

double ComputeFloatObjectiveValue(const FloatObjectiveProto& proto,
                                  absl::Span<const int64_t> solution);

// Returns true if a linear expression can be reduced to a single ref.
// That is -var or +var.
bool ExpressionContainsSingleRef(const LinearExpressionProto& expr);

// Checks if the expression is affine or constant.
bool ExpressionIsAffine(const LinearExpressionProto& expr);

// Returns the reference the expression can be reduced to. It will DCHECK that
// ExpressionContainsSingleRef(expr) is true.
int GetSingleRefFromExpression(const LinearExpressionProto& expr);

// Evaluates an affine expression at the given value.
inline int64_t AffineExpressionValueAt(const LinearExpressionProto& expr,
                                       int64_t value) {
  CHECK_EQ(1, expr.vars_size());
  return expr.offset() + value * expr.coeffs(0);
}

// Returns the value of the inner variable of an affine expression from the
// value of the expression. It will DCHECK that the result is valid.
inline int64_t GetInnerVarValue(const LinearExpressionProto& expr,
                                int64_t value) {
  DCHECK_EQ(expr.vars_size(), 1);
  const int64_t var_value = (value - expr.offset()) / expr.coeffs(0);
  DCHECK_EQ(value, var_value * expr.coeffs(0) + expr.offset());
  return var_value;
}

// Returns true if the expression is a * var + b.
inline bool AffineExpressionContainsVar(const LinearExpressionProto& expr,
                                        int var) {
  return expr.vars_size() == 1 && expr.vars(0) == var;
}

// Adds a linear expression proto to a linear constraint in place.
//
// Important: The domain must already be set, otherwise the offset will be lost.
// We also do not do any duplicate detection, so the constraint might need
// presolving afterwards.
void AddLinearExpressionToLinearConstraint(const LinearExpressionProto& expr,
                                           int64_t coefficient,
                                           LinearConstraintProto* linear);

// Same as above, but with a single term (lit, coeff). Note that lit can be
// negative. The offset is relative to the linear expression (and should be
// negated when added to the rhs of the linear constraint proto).
void AddWeightedLiteralToLinearConstraint(int lit, int64_t coeff,
                                          LinearConstraintProto* linear,
                                          int64_t* offset);

// Sets `linear` to the constraint "lb <= sum(`literals`) <= ub".
void LiteralsToLinear(absl::Span<const int> literals, int64_t lb, int64_t ub,
                      LinearConstraintProto* linear);

// Computes `*out = lhs.AdditionWith(rhs)` when:
// - `lhs` and `rhs` are non-empty,
// - `rhs` has finite bounds strictly inside `(kint64min, kint64max)`,
// - shifting every finite endpoint of `lhs` by `[rhs.Min(), rhs.Max()]` does
//   not saturate to `kint64min` or `kint64max`,
// - the sum is non-empty.
// Returns false without modifying `*out` (which may be nullptr) otherwise.
bool SafeAddDomains(const Domain& lhs, const Domain& rhs, Domain* out);

// Same method, but returns if the addition was possible without overflowing.
bool SafeAddLinearExpressionToLinearConstraint(
    const LinearExpressionProto& expr, int64_t coefficient,
    LinearConstraintProto* linear);

// Returns if a constraint is of the form y = lin_max(x, -x).
bool IsAffineIntAbs(const ConstraintProto& ct);

// Returns true iff a == b * b_scaling. Note that this relies on a hash-map and
// does not care about the order of the terms.
bool LinearExpressionProtosAreEqual(const LinearExpressionProto& a,
                                    const LinearExpressionProto& b,
                                    int64_t b_scaling = 1);

// Contrary to LinearExpressionProtosAreEqual(), this does not use hash_map.
inline bool LinearExpressionProtosAreExactlyEqual(
    const LinearExpressionProto& a, const LinearExpressionProto& b) {
  return absl::MakeSpan(a.vars()) == absl::MakeSpan(b.vars()) &&
         absl::MakeSpan(a.coeffs()) == absl::MakeSpan(b.coeffs()) &&
         a.offset() == b.offset();
}

// Returns true if there is exactly one variable appearing in all the
// expressions.
template <class ExpressionList>
bool ExpressionsContainsOnlyOneVar(const ExpressionList& exprs) {
  int unique_var = -1;
  for (const LinearExpressionProto& expr : exprs) {
    for (const int var : expr.vars()) {
      CHECK_GE(var, 0);
      if (unique_var == -1) {
        unique_var = var;
      } else if (var != unique_var) {
        return false;
      }
    }
  }
  return unique_var != -1;
}

// Default seed for fingerprints.
constexpr uint64_t kDefaultFingerprintSeed = 0xa5b85c5e198ed849;

template <class T>
inline uint64_t FingerprintRepeatedField(
    const google::protobuf::RepeatedField<T>& sequence, uint64_t seed) {
  if (sequence.empty()) return seed;
  return fasthash64(reinterpret_cast<const char*>(sequence.data()),
                    sequence.size() * sizeof(T), seed);
}

template <class T>
inline uint64_t FingerprintSingleField(const T& field, uint64_t seed) {
  return fasthash64(reinterpret_cast<const char*>(&field), sizeof(T), seed);
}

// Returns a stable fingerprint of a linear expression.
uint64_t FingerprintExpression(const LinearExpressionProto& lin, uint64_t seed);

// Returns a stable fingerprint of a model.
uint64_t FingerprintModel(const CpModelProto& model,
                          uint64_t seed = kDefaultFingerprintSeed);

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR)
static_assert(kTargetOsSupportsProtoDescriptor);

// We register a few custom printers to display variables and linear
// expressions on one line. This is especially nice for variables where it is
// easy to recover their indices from the line number now.
//
// ex:
//
// variables { domain: [0, 1] }
// variables { domain: [0, 1] }
// variables { domain: [0, 1] }
//
// constraints {
//   linear {
//     vars: [0, 1, 2]
//     coeffs: [2, 4, 5 ]
//     domain: [11, 11]
//   }
// }
void SetupTextFormatPrinter(google::protobuf::TextFormat::Printer* printer);
#else
static_assert(!kTargetOsSupportsProtoDescriptor);
#endif  // ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR)
template <class M>
std::string PrettyPrintModelProto([[maybe_unused]] const M& proto) {
  std::string proto_string;
  google::protobuf::TextFormat::Printer printer;
  SetupTextFormatPrinter(&printer);
  CHECK(printer.PrintToString(proto, &proto_string));
  return proto_string;
}
#endif  // ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR

template <class M>
bool WriteModelProtoToFile([[maybe_unused]] const M& proto,
                           [[maybe_unused]] absl::string_view filename) {
#if defined(ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR)
  static_assert(kTargetOsSupportsProtoDescriptor);
  if (absl::EndsWith(filename, "txt") ||
      absl::EndsWith(filename, "textproto")) {
    return file::SetContents(filename, PrettyPrintModelProto(proto),
                             file::Defaults())
        .ok();
  } else {
    return file::SetBinaryProto(filename, proto, file::Defaults()).ok();
  }
#else   // defined(ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR)
  static_assert(!kTargetOsSupportsProtoDescriptor);
  return false;
#endif  // ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR
}

// Hashing support.
//
// Currently limited to a few inner types of ConstraintProto.
inline bool operator==(const BoolArgumentProto& lhs,
                       const BoolArgumentProto& rhs) {
  if (absl::MakeConstSpan(lhs.literals()) !=
      absl::MakeConstSpan(rhs.literals())) {
    return false;
  }
  if (lhs.literals_size() != rhs.literals_size()) return false;
  for (int i = 0; i < lhs.literals_size(); ++i) {
    if (lhs.literals(i) != rhs.literals(i)) return false;
  }
  return true;
}

template <typename H>
H AbslHashValue(H h, const BoolArgumentProto& m) {
  for (const int lit : m.literals()) {
    h = H::combine(std::move(h), lit);
  }
  return h;
}

inline bool operator==(const LinearConstraintProto& lhs,
                       const LinearConstraintProto& rhs) {
  if (absl::MakeConstSpan(lhs.vars()) != absl::MakeConstSpan(rhs.vars())) {
    return false;
  }
  if (absl::MakeConstSpan(lhs.coeffs()) != absl::MakeConstSpan(rhs.coeffs())) {
    return false;
  }
  if (absl::MakeConstSpan(lhs.domain()) != absl::MakeConstSpan(rhs.domain())) {
    return false;
  }
  return true;
}

template <typename H>
H AbslHashValue(H h, const LinearConstraintProto& m) {
  for (const int var : m.vars()) {
    h = H::combine(std::move(h), var);
  }
  for (const int64_t coeff : m.coeffs()) {
    h = H::combine(std::move(h), coeff);
  }
  for (const int64_t bound : m.domain()) {
    h = H::combine(std::move(h), bound);
  }
  return h;
}

bool ConvertCpModelProtoToCnf(const CpModelProto& cp_model, std::string* out);

// This returns a wcnf model in the 2022 (new) format:
//     https://maxsat-evaluations.github.io/2022/rules.html
bool ConvertCpModelProtoToWCnf(const CpModelProto& cp_model, std::string* out);

// We assume delta >= 0 and we only use the low bits of delta.
int CombineSeed(int base_seed, int64_t delta);

// The largest possible value of ConstraintProto::constraint_case.
constexpr ConstraintProto::ConstraintCase kLargestConstraintType =
    ConstraintProto::ConstraintCase::kDummyConstraint;

// kLargestConstraintType should be less than 2^kConstraintTypeBitSize.
constexpr int kConstraintTypeBitSize = 5;
static_assert(kLargestConstraintType < (1 << kConstraintTypeBitSize));

constexpr absl::string_view ConstraintCaseName(
    ConstraintProto::ConstraintCase constraint_case) {
  switch (constraint_case) {
    case ConstraintProto::ConstraintCase::kBoolOr:
      return "kBoolOr";
    case ConstraintProto::ConstraintCase::kBoolAnd:
      return "kBoolAnd";
    case ConstraintProto::ConstraintCase::kAtMostOne:
      return "kAtMostOne";
    case ConstraintProto::ConstraintCase::kExactlyOne:
      return "kExactlyOne";
    case ConstraintProto::ConstraintCase::kBoolXor:
      return "kBoolXor";
    case ConstraintProto::ConstraintCase::kIntDiv:
      return "kIntDiv";
    case ConstraintProto::ConstraintCase::kIntMod:
      return "kIntMod";
    case ConstraintProto::ConstraintCase::kLinMax:
      return "kLinMax";
    case ConstraintProto::ConstraintCase::kIntProd:
      return "kIntProd";
    case ConstraintProto::ConstraintCase::kLinear:
      return "kLinear";
    case ConstraintProto::ConstraintCase::kAllDiff:
      return "kAllDiff";
    case ConstraintProto::ConstraintCase::kDummyConstraint:
      return "kDummyConstraint";
    case ConstraintProto::ConstraintCase::kElement:
      return "kElement";
    case ConstraintProto::ConstraintCase::kCircuit:
      return "kCircuit";
    case ConstraintProto::ConstraintCase::kRoutes:
      return "kRoutes";
    case ConstraintProto::ConstraintCase::kInverse:
      return "kInverse";
    case ConstraintProto::ConstraintCase::kReservoir:
      return "kReservoir";
    case ConstraintProto::ConstraintCase::kTable:
      return "kTable";
    case ConstraintProto::ConstraintCase::kAutomaton:
      return "kAutomaton";
    case ConstraintProto::ConstraintCase::kInterval:
      return "kInterval";
    case ConstraintProto::ConstraintCase::kNoOverlap:
      return "kNoOverlap";
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
      return "kNoOverlap2D";
    case ConstraintProto::ConstraintCase::kCumulative:
      return "kCumulative";
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      return "kEmpty";
  }
  return "kUnknown";
}

// Canonicalizes the arc order and node numbering of a circuit or routes arc
// list `(tails, heads, literals)`. Arcs are sorted by `(literal, tail, head)`.
// Nodes are renumbered in order of first appearance (starting from arcs with
// unique non-`true_lit` literals, then wave-by-wave across duplicate or
// `true_lit` arcs). When `keep_node_zero_index` is true (for routes), node 0
// is kept fixed at 0. Returns true if the arc list was modified. When
// `old_node_index_to_new` is non-null, it is populated with the node mapping.
bool CanonicalizeGraphArcsAndNodes(
    google::protobuf::RepeatedField<int32_t>* tails,
    google::protobuf::RepeatedField<int32_t>* heads,
    google::protobuf::RepeatedField<int32_t>* literals,
    bool keep_node_zero_index, int true_lit = std::numeric_limits<int>::max(),
    absl::flat_hash_map<int, int>* old_node_index_to_new = nullptr);

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_CP_MODEL_UTILS_H_
