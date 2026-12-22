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

#include "ortools/sat/cp_model_utils.h"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <numeric>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/algorithm/container.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/flags/flag.h"
#include "absl/functional/function_ref.h"
#include "absl/log/check.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "google/protobuf/descriptor.h"
#include "google/protobuf/message.h"
#include "google/protobuf/text_format.h"
#include "ortools/base/macros/os_support.h"
#include "ortools/base/stl_util.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/sat_literal.h"
#include "ortools/util/full_precision_inequalities.h"
#include "ortools/util/saturated_arithmetic.h"
#include "ortools/util/sorted_interval_list.h"

ABSL_FLAG(bool, cp_model_dump_models, false,
          "DEBUG ONLY. When set to true, SolveCpModel() will dump its model "
          "protos (original model, presolved model, mapping model) in text "
          "format to 'FLAGS_cp_model_dump_prefix'{model|presolved_model|"
          "mapping_model}.pb.txt.");

#if defined(_MSC_VER)
ABSL_FLAG(std::string, cp_model_dump_prefix, ".\\",
          "Prefix filename for all dumped files");
#else
ABSL_FLAG(std::string, cp_model_dump_prefix, "/tmp/",
          "Prefix filename for all dumped files");
#endif

ABSL_FLAG(bool, cp_model_dump_submodels, false,
          "DEBUG ONLY. When set to true, solve will dump all "
          "lns or objective_shaving submodel protos in text format to "
          "'FLAGS_cp_model_dump_prefix'xxx.pb.txt.");

namespace operations_research {
namespace sat {

namespace {

template <typename IntList>
void AddIndices(const IntList& indices, std::vector<int>* output) {
  output->insert(output->end(), indices.begin(), indices.end());
}

}  // namespace

int64_t LinearExpressionGcd(const LinearExpressionProto& expr, int64_t gcd) {
  gcd = std::gcd(gcd, std::abs(expr.offset()));
  for (const int64_t coeff : expr.coeffs()) {
    gcd = std::gcd(gcd, std::abs(coeff));
  }
  return gcd;
}

void DivideLinearExpression(int64_t divisor, LinearExpressionProto* expr) {
  CHECK_NE(divisor, 0);
  if (divisor == 1) return;

  DCHECK_EQ(expr->offset() % divisor, 0);
  expr->set_offset(expr->offset() / divisor);
  for (int i = 0; i < expr->vars_size(); ++i) {
    DCHECK_EQ(expr->coeffs(i) % divisor, 0);
    expr->set_coeffs(i, expr->coeffs(i) / divisor);
  }
}

void SetToNegatedLinearExpression(const LinearExpressionProto& input_expr,
                                  LinearExpressionProto* output_negated_expr) {
  output_negated_expr->Clear();
  for (int i = 0; i < input_expr.vars_size(); ++i) {
    output_negated_expr->add_vars(NegatedRef(input_expr.vars(i)));
    output_negated_expr->add_coeffs(input_expr.coeffs(i));
  }
  output_negated_expr->set_offset(-input_expr.offset());
}

IndexReferences GetReferencesUsedByConstraint(const ConstraintProto& ct) {
  IndexReferences output;
  GetReferencesUsedByConstraint(ct, &output.variables, &output.literals);
  return output;
}

void GetReferencesUsedByConstraint(const ConstraintProto& ct,
                                   std::vector<int>* variables,
                                   std::vector<int>* literals) {
  variables->clear();
  literals->clear();
  switch (ct.constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr:
      AddIndices(ct.bool_or().literals(), literals);
      break;
    case ConstraintProto::ConstraintCase::kBoolAnd:
      AddIndices(ct.bool_and().literals(), literals);
      break;
    case ConstraintProto::ConstraintCase::kAtMostOne:
      AddIndices(ct.at_most_one().literals(), literals);
      break;
    case ConstraintProto::ConstraintCase::kExactlyOne:
      AddIndices(ct.exactly_one().literals(), literals);
      break;
    case ConstraintProto::ConstraintCase::kBoolXor:
      AddIndices(ct.bool_xor().literals(), literals);
      break;
    case ConstraintProto::ConstraintCase::kIntDiv:
      AddIndices(ct.int_div().target().vars(), variables);
      for (const LinearExpressionProto& expr : ct.int_div().exprs()) {
        AddIndices(expr.vars(), variables);
      }
      break;
    case ConstraintProto::ConstraintCase::kIntMod:
      AddIndices(ct.int_mod().target().vars(), variables);
      for (const LinearExpressionProto& expr : ct.int_mod().exprs()) {
        AddIndices(expr.vars(), variables);
      }
      break;
    case ConstraintProto::ConstraintCase::kLinMax: {
      AddIndices(ct.lin_max().target().vars(), variables);
      for (const LinearExpressionProto& expr : ct.lin_max().exprs()) {
        AddIndices(expr.vars(), variables);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kIntProd:
      AddIndices(ct.int_prod().target().vars(), variables);
      for (const LinearExpressionProto& expr : ct.int_prod().exprs()) {
        AddIndices(expr.vars(), variables);
      }
      break;
    case ConstraintProto::ConstraintCase::kLinear:
      AddIndices(ct.linear().vars(), variables);
      break;
    case ConstraintProto::ConstraintCase::kAllDiff:
      for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
        AddIndices(expr.vars(), variables);
      }
      break;
    case ConstraintProto::ConstraintCase::kDummyConstraint:
      AddIndices(ct.dummy_constraint().vars(), variables);
      break;
    case ConstraintProto::ConstraintCase::kElement:
      if (ct.element().index() != 0 || ct.element().target() != 0 ||
          !ct.element().vars().empty()) {
        variables->push_back(ct.element().index());
        variables->push_back(ct.element().target());
        AddIndices(ct.element().vars(), variables);
      } else if (ct.element().has_linear_index() ||
                 ct.element().has_linear_target() ||
                 !ct.element().exprs().empty()) {
        AddIndices(ct.element().linear_index().vars(), variables);
        AddIndices(ct.element().linear_target().vars(), variables);
        for (const LinearExpressionProto& expr : ct.element().exprs()) {
          AddIndices(expr.vars(), variables);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kCircuit:
      AddIndices(ct.circuit().literals(), literals);
      break;
    case ConstraintProto::ConstraintCase::kRoutes:
      AddIndices(ct.routes().literals(), literals);
      // The node expressions are not used by the constraint itself.
      break;
    case ConstraintProto::ConstraintCase::kInverse:
      if (!ct.inverse().f_direct().empty()) {
        AddIndices(ct.inverse().f_direct(), variables);
        AddIndices(ct.inverse().f_inverse(), variables);
      } else {
        for (const LinearExpressionProto& expr : ct.inverse().f_expr_direct()) {
          AddIndices(expr.vars(), variables);
        }
        for (const LinearExpressionProto& expr :
             ct.inverse().f_expr_inverse()) {
          AddIndices(expr.vars(), variables);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kReservoir:
      for (const LinearExpressionProto& time : ct.reservoir().time_exprs()) {
        AddIndices(time.vars(), variables);
      }
      for (const LinearExpressionProto& level :
           ct.reservoir().level_changes()) {
        AddIndices(level.vars(), variables);
      }
      AddIndices(ct.reservoir().active_literals(), literals);
      break;
    case ConstraintProto::ConstraintCase::kTable:
      if (!ct.table().vars().empty()) {
        AddIndices(ct.table().vars(), variables);
      } else {
        for (const LinearExpressionProto& expr : ct.table().exprs()) {
          AddIndices(expr.vars(), variables);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kAutomaton:
      if (!ct.automaton().vars().empty()) {
        AddIndices(ct.automaton().vars(), variables);
      } else {
        for (const LinearExpressionProto& expr : ct.automaton().exprs()) {
          AddIndices(expr.vars(), variables);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kInterval:
      AddIndices(ct.interval().start().vars(), variables);
      AddIndices(ct.interval().size().vars(), variables);
      AddIndices(ct.interval().end().vars(), variables);
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap:
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
      break;
    case ConstraintProto::ConstraintCase::kCumulative:
      AddIndices(ct.cumulative().capacity().vars(), variables);
      for (const LinearExpressionProto& demand : ct.cumulative().demands()) {
        AddIndices(demand.vars(), variables);
      }
      break;
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      break;
  }
}

#define APPLY_TO_SINGULAR_FIELD(ct_name, field_name)  \
  {                                                   \
    int temp = ct->mutable_##ct_name()->field_name(); \
    f(&temp);                                         \
    ct->mutable_##ct_name()->set_##field_name(temp);  \
  }

#define APPLY_TO_REPEATED_FIELD(ct_name, field_name)                       \
  {                                                                        \
    for (int& r : *ct->mutable_##ct_name()->mutable_##field_name()) f(&r); \
  }

void ApplyToAllLiteralIndices(absl::FunctionRef<void(int*)> f,
                              ConstraintProto* ct) {
  for (int& r : *ct->mutable_enforcement_literal()) f(&r);
  switch (ct->constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr:
      APPLY_TO_REPEATED_FIELD(bool_or, literals);
      break;
    case ConstraintProto::ConstraintCase::kBoolAnd:
      APPLY_TO_REPEATED_FIELD(bool_and, literals);
      break;
    case ConstraintProto::ConstraintCase::kAtMostOne:
      APPLY_TO_REPEATED_FIELD(at_most_one, literals);
      break;
    case ConstraintProto::ConstraintCase::kExactlyOne:
      APPLY_TO_REPEATED_FIELD(exactly_one, literals);
      break;
    case ConstraintProto::ConstraintCase::kBoolXor:
      APPLY_TO_REPEATED_FIELD(bool_xor, literals);
      break;
    case ConstraintProto::ConstraintCase::kIntDiv:
      break;
    case ConstraintProto::ConstraintCase::kIntMod:
      break;
    case ConstraintProto::ConstraintCase::kLinMax:
      break;
    case ConstraintProto::ConstraintCase::kIntProd:
      break;
    case ConstraintProto::ConstraintCase::kLinear:
      break;
    case ConstraintProto::ConstraintCase::kAllDiff:
      break;
    case ConstraintProto::ConstraintCase::kDummyConstraint:
      break;
    case ConstraintProto::ConstraintCase::kElement:
      break;
    case ConstraintProto::ConstraintCase::kCircuit:
      APPLY_TO_REPEATED_FIELD(circuit, literals);
      break;
    case ConstraintProto::ConstraintCase::kRoutes:
      APPLY_TO_REPEATED_FIELD(routes, literals);
      break;
    case ConstraintProto::ConstraintCase::kInverse:
      break;
    case ConstraintProto::ConstraintCase::kReservoir:
      APPLY_TO_REPEATED_FIELD(reservoir, active_literals);
      break;
    case ConstraintProto::ConstraintCase::kTable:
      break;
    case ConstraintProto::ConstraintCase::kAutomaton:
      break;
    case ConstraintProto::ConstraintCase::kInterval:
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap:
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
      break;
    case ConstraintProto::ConstraintCase::kCumulative:
      break;
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      break;
  }
}

void ApplyToAllVariableIndices(absl::FunctionRef<void(int*)> f,
                               ConstraintProto* ct) {
  switch (ct->constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr:
      break;
    case ConstraintProto::ConstraintCase::kBoolAnd:
      break;
    case ConstraintProto::ConstraintCase::kAtMostOne:
      break;
    case ConstraintProto::ConstraintCase::kExactlyOne:
      break;
    case ConstraintProto::ConstraintCase::kBoolXor:
      break;
    case ConstraintProto::ConstraintCase::kIntDiv:
      if (ct->int_div().has_target()) {
        APPLY_TO_REPEATED_FIELD(int_div, target()->mutable_vars);
      }
      for (int i = 0; i < ct->int_div().exprs_size(); ++i) {
        APPLY_TO_REPEATED_FIELD(int_div, exprs(i)->mutable_vars);
      }
      break;
    case ConstraintProto::ConstraintCase::kIntMod:
      if (ct->int_mod().has_target()) {
        APPLY_TO_REPEATED_FIELD(int_mod, target()->mutable_vars);
      }
      for (int i = 0; i < ct->int_mod().exprs_size(); ++i) {
        APPLY_TO_REPEATED_FIELD(int_mod, exprs(i)->mutable_vars);
      }
      break;
    case ConstraintProto::ConstraintCase::kLinMax:
      if (ct->lin_max().has_target()) {
        APPLY_TO_REPEATED_FIELD(lin_max, target()->mutable_vars);
      }
      for (int i = 0; i < ct->lin_max().exprs_size(); ++i) {
        APPLY_TO_REPEATED_FIELD(lin_max, exprs(i)->mutable_vars);
      }
      break;
    case ConstraintProto::ConstraintCase::kIntProd:
      if (ct->int_prod().has_target()) {
        APPLY_TO_REPEATED_FIELD(int_prod, target()->mutable_vars);
      }
      for (int i = 0; i < ct->int_prod().exprs_size(); ++i) {
        APPLY_TO_REPEATED_FIELD(int_prod, exprs(i)->mutable_vars);
      }
      break;
    case ConstraintProto::ConstraintCase::kLinear:
      APPLY_TO_REPEATED_FIELD(linear, vars);
      break;
    case ConstraintProto::ConstraintCase::kAllDiff:
      for (int i = 0; i < ct->all_diff().exprs_size(); ++i) {
        APPLY_TO_REPEATED_FIELD(all_diff, exprs(i)->mutable_vars);
      }
      break;
    case ConstraintProto::ConstraintCase::kDummyConstraint:
      APPLY_TO_REPEATED_FIELD(dummy_constraint, vars);
      break;
    case ConstraintProto::ConstraintCase::kElement:
      if (ct->element().index() != 0 || ct->element().target() != 0 ||
          !ct->element().vars().empty()) {
        APPLY_TO_SINGULAR_FIELD(element, index);
        APPLY_TO_SINGULAR_FIELD(element, target);
        APPLY_TO_REPEATED_FIELD(element, vars);
      } else if (ct->element().has_linear_index() ||
                 ct->element().has_linear_target() ||
                 !ct->element().exprs().empty()) {
        if (ct->element().has_linear_index()) {
          APPLY_TO_REPEATED_FIELD(element, linear_index()->mutable_vars);
        }
        if (ct->element().has_linear_target()) {
          APPLY_TO_REPEATED_FIELD(element, linear_target()->mutable_vars);
        }
        for (int i = 0; i < ct->element().exprs_size(); ++i) {
          APPLY_TO_REPEATED_FIELD(element, exprs(i)->mutable_vars);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kCircuit:
      break;
    case ConstraintProto::ConstraintCase::kRoutes:
      break;
    case ConstraintProto::ConstraintCase::kInverse:
      if (!ct->inverse().f_direct().empty()) {
        APPLY_TO_REPEATED_FIELD(inverse, f_direct);
        APPLY_TO_REPEATED_FIELD(inverse, f_inverse);
      } else {
        for (int i = 0; i < ct->inverse().f_expr_direct_size(); ++i) {
          APPLY_TO_REPEATED_FIELD(inverse, f_expr_direct(i)->mutable_vars);
        }
        for (int i = 0; i < ct->inverse().f_expr_inverse_size(); ++i) {
          APPLY_TO_REPEATED_FIELD(inverse, f_expr_inverse(i)->mutable_vars);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kReservoir:
      for (int i = 0; i < ct->reservoir().time_exprs_size(); ++i) {
        APPLY_TO_REPEATED_FIELD(reservoir, time_exprs(i)->mutable_vars);
      }
      for (int i = 0; i < ct->reservoir().level_changes_size(); ++i) {
        APPLY_TO_REPEATED_FIELD(reservoir, level_changes(i)->mutable_vars);
      }
      break;
    case ConstraintProto::ConstraintCase::kTable:
      if (!ct->table().vars().empty()) {
        APPLY_TO_REPEATED_FIELD(table, vars);
      } else {
        for (int i = 0; i < ct->table().exprs_size(); ++i) {
          APPLY_TO_REPEATED_FIELD(table, exprs(i)->mutable_vars);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kAutomaton:
      if (!ct->automaton().vars().empty()) {
        APPLY_TO_REPEATED_FIELD(automaton, vars);
      } else {
        for (int i = 0; i < ct->automaton().exprs_size(); ++i) {
          APPLY_TO_REPEATED_FIELD(automaton, exprs(i)->mutable_vars);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kInterval:
      if (ct->interval().has_start()) {
        APPLY_TO_REPEATED_FIELD(interval, start()->mutable_vars);
      }
      if (ct->interval().has_size()) {
        APPLY_TO_REPEATED_FIELD(interval, size()->mutable_vars);
      }
      if (ct->interval().has_end()) {
        APPLY_TO_REPEATED_FIELD(interval, end()->mutable_vars);
      }
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap:
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
      break;
    case ConstraintProto::ConstraintCase::kCumulative:
      if (ct->cumulative().has_capacity()) {
        APPLY_TO_REPEATED_FIELD(cumulative, capacity()->mutable_vars);
      }
      for (int i = 0; i < ct->cumulative().demands_size(); ++i) {
        for (int& r :
             *ct->mutable_cumulative()->mutable_demands(i)->mutable_vars()) {
          f(&r);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      break;
  }
}

void ApplyToAllIntervalIndices(absl::FunctionRef<void(int*)> f,
                               ConstraintProto* ct, bool filter) {
  switch (ct->constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr:
      break;
    case ConstraintProto::ConstraintCase::kBoolAnd:
      break;
    case ConstraintProto::ConstraintCase::kAtMostOne:
      break;
    case ConstraintProto::ConstraintCase::kExactlyOne:
      break;
    case ConstraintProto::ConstraintCase::kBoolXor:
      break;
    case ConstraintProto::ConstraintCase::kIntDiv:
      break;
    case ConstraintProto::ConstraintCase::kIntMod:
      break;
    case ConstraintProto::ConstraintCase::kLinMax:
      break;
    case ConstraintProto::ConstraintCase::kIntProd:
      break;
    case ConstraintProto::ConstraintCase::kLinear:
      break;
    case ConstraintProto::ConstraintCase::kAllDiff:
      break;
    case ConstraintProto::ConstraintCase::kDummyConstraint:
      break;
    case ConstraintProto::ConstraintCase::kElement:
      break;
    case ConstraintProto::ConstraintCase::kCircuit:
      break;
    case ConstraintProto::ConstraintCase::kRoutes:
      break;
    case ConstraintProto::ConstraintCase::kInverse:
      break;
    case ConstraintProto::ConstraintCase::kReservoir:
      break;
    case ConstraintProto::ConstraintCase::kTable:
      break;
    case ConstraintProto::ConstraintCase::kAutomaton:
      break;
    case ConstraintProto::ConstraintCase::kInterval:
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap:
      APPLY_TO_REPEATED_FIELD(no_overlap, intervals);
      if (filter) {
        auto* intervals = ct->mutable_no_overlap()->mutable_intervals();
        int new_size = 0;
        for (const int ref : *intervals) {
          if (ref != -1) intervals->Set(new_size++, ref);
        }
        intervals->Truncate(new_size);
      }
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
      APPLY_TO_REPEATED_FIELD(no_overlap_2d, x_intervals);
      APPLY_TO_REPEATED_FIELD(no_overlap_2d, y_intervals);
      if (filter) {
        auto* x_intervals = ct->mutable_no_overlap_2d()->mutable_x_intervals();
        auto* y_intervals = ct->mutable_no_overlap_2d()->mutable_y_intervals();
        int new_size = 0;
        for (int i = 0; i < x_intervals->size(); ++i) {
          const int x = x_intervals->Get(i);
          const int y = y_intervals->Get(i);
          if (x != -1 && y != -1) {
            x_intervals->Set(new_size, x);
            y_intervals->Set(new_size, y);
            ++new_size;
          }
        }
        x_intervals->Truncate(new_size);
        y_intervals->Truncate(new_size);
      }
      break;
    case ConstraintProto::ConstraintCase::kCumulative:
      APPLY_TO_REPEATED_FIELD(cumulative, intervals);
      if (filter) {
        auto* intervals = ct->mutable_cumulative()->mutable_intervals();
        auto* demands = ct->mutable_cumulative()->mutable_demands();
        int new_size = 0;
        for (int i = 0; i < intervals->size(); ++i) {
          const int ref = intervals->Get(i);
          if (ref != -1) {
            intervals->Set(new_size, ref);
            if (new_size != i) demands->SwapElements(new_size, i);
            ++new_size;
          }
        }
        intervals->Truncate(new_size);
        demands->DeleteSubrange(new_size, demands->size() - new_size);
      }
      break;
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      break;
  }
}

#undef APPLY_TO_SINGULAR_FIELD
#undef APPLY_TO_REPEATED_FIELD

void ApplyToAllLinearExpressions(
    absl::FunctionRef<void(LinearExpressionProto* expr)> f,
    ConstraintProto* ct) {
  switch (ct->constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr:
    case ConstraintProto::ConstraintCase::kBoolAnd:
    case ConstraintProto::ConstraintCase::kAtMostOne:
    case ConstraintProto::ConstraintCase::kExactlyOne:
    case ConstraintProto::ConstraintCase::kBoolXor:
    case ConstraintProto::ConstraintCase::kLinear:
    case ConstraintProto::ConstraintCase::kDummyConstraint:
    case ConstraintProto::ConstraintCase::kCircuit:
    case ConstraintProto::ConstraintCase::kNoOverlap:
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      break;
    case ConstraintProto::ConstraintCase::kIntDiv: {
      LinearArgumentProto* proto = ct->mutable_int_div();
      if (proto->has_target()) f(proto->mutable_target());
      for (LinearExpressionProto& expr : *proto->mutable_exprs()) {
        f(&expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kIntMod: {
      LinearArgumentProto* proto = ct->mutable_int_mod();
      if (proto->has_target()) f(proto->mutable_target());
      for (LinearExpressionProto& expr : *proto->mutable_exprs()) {
        f(&expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kLinMax: {
      LinearArgumentProto* proto = ct->mutable_lin_max();
      if (proto->has_target()) f(proto->mutable_target());
      for (LinearExpressionProto& expr : *proto->mutable_exprs()) {
        f(&expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kIntProd: {
      LinearArgumentProto* proto = ct->mutable_int_prod();
      if (proto->has_target()) f(proto->mutable_target());
      for (LinearExpressionProto& expr : *proto->mutable_exprs()) {
        f(&expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAllDiff:
      for (LinearExpressionProto& expr :
           *ct->mutable_all_diff()->mutable_exprs()) {
        f(&expr);
      }
      break;
    case ConstraintProto::ConstraintCase::kElement: {
      const ElementConstraintProto& elem = ct->element();
      if (elem.index() == 0 && elem.target() == 0 && elem.vars().empty() &&
          (elem.has_linear_index() || elem.has_linear_target() ||
           !elem.exprs().empty())) {
        ElementConstraintProto* proto = ct->mutable_element();
        if (proto->has_linear_index()) f(proto->mutable_linear_index());
        if (proto->has_linear_target()) f(proto->mutable_linear_target());
        for (LinearExpressionProto& expr : *proto->mutable_exprs()) {
          f(&expr);
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kRoutes:
      for (RoutesConstraintProto::NodeExpressions& dim :
           *ct->mutable_routes()->mutable_dimensions()) {
        for (LinearExpressionProto& expr : *dim.mutable_exprs()) {
          f(&expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kInverse:
      if (ct->inverse().f_direct().empty() &&
          ct->inverse().f_inverse().empty()) {
        InverseConstraintProto* proto = ct->mutable_inverse();
        for (LinearExpressionProto& expr : *proto->mutable_f_expr_direct()) {
          f(&expr);
        }
        for (LinearExpressionProto& expr : *proto->mutable_f_expr_inverse()) {
          f(&expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kReservoir: {
      ReservoirConstraintProto* proto = ct->mutable_reservoir();
      for (LinearExpressionProto& expr : *proto->mutable_time_exprs()) {
        f(&expr);
      }
      for (LinearExpressionProto& expr : *proto->mutable_level_changes()) {
        f(&expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kTable:
      if (ct->table().vars().empty()) {
        for (LinearExpressionProto& expr :
             *ct->mutable_table()->mutable_exprs()) {
          f(&expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kAutomaton:
      if (ct->automaton().vars().empty()) {
        for (LinearExpressionProto& expr :
             *ct->mutable_automaton()->mutable_exprs()) {
          f(&expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kInterval: {
      IntervalConstraintProto* proto = ct->mutable_interval();
      if (proto->has_start()) f(proto->mutable_start());
      if (proto->has_size()) f(proto->mutable_size());
      if (proto->has_end()) f(proto->mutable_end());
      break;
    }
    case ConstraintProto::ConstraintCase::kCumulative: {
      CumulativeConstraintProto* proto = ct->mutable_cumulative();
      if (proto->has_capacity()) f(proto->mutable_capacity());
      for (LinearExpressionProto& expr : *proto->mutable_demands()) {
        f(&expr);
      }
      break;
    }
  }
}

void ApplyToAllLinearExpressions(
    absl::FunctionRef<void(const LinearExpressionProto& expr)> f,
    const ConstraintProto& ct) {
  switch (ct.constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr:
    case ConstraintProto::ConstraintCase::kBoolAnd:
    case ConstraintProto::ConstraintCase::kAtMostOne:
    case ConstraintProto::ConstraintCase::kExactlyOne:
    case ConstraintProto::ConstraintCase::kBoolXor:
    case ConstraintProto::ConstraintCase::kLinear:
    case ConstraintProto::ConstraintCase::kDummyConstraint:
    case ConstraintProto::ConstraintCase::kCircuit:
    case ConstraintProto::ConstraintCase::kNoOverlap:
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      break;
    case ConstraintProto::ConstraintCase::kIntDiv: {
      const LinearArgumentProto& proto = ct.int_div();
      if (proto.has_target()) f(proto.target());
      for (const LinearExpressionProto& expr : proto.exprs()) {
        f(expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kIntMod: {
      const LinearArgumentProto& proto = ct.int_mod();
      if (proto.has_target()) f(proto.target());
      for (const LinearExpressionProto& expr : proto.exprs()) {
        f(expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kLinMax: {
      const LinearArgumentProto& proto = ct.lin_max();
      if (proto.has_target()) f(proto.target());
      for (const LinearExpressionProto& expr : proto.exprs()) {
        f(expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kIntProd: {
      const LinearArgumentProto& proto = ct.int_prod();
      if (proto.has_target()) f(proto.target());
      for (const LinearExpressionProto& expr : proto.exprs()) {
        f(expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAllDiff:
      for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
        f(expr);
      }
      break;
    case ConstraintProto::ConstraintCase::kElement: {
      const ElementConstraintProto& elem = ct.element();
      if (elem.index() == 0 && elem.target() == 0 && elem.vars().empty() &&
          (elem.has_linear_index() || elem.has_linear_target() ||
           !elem.exprs().empty())) {
        if (elem.has_linear_index()) f(elem.linear_index());
        if (elem.has_linear_target()) f(elem.linear_target());
        for (const LinearExpressionProto& expr : elem.exprs()) {
          f(expr);
        }
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kRoutes:
      for (const RoutesConstraintProto::NodeExpressions& dim :
           ct.routes().dimensions()) {
        for (const LinearExpressionProto& expr : dim.exprs()) {
          f(expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kInverse:
      if (ct.inverse().f_direct().empty() && ct.inverse().f_inverse().empty()) {
        for (const LinearExpressionProto& expr : ct.inverse().f_expr_direct()) {
          f(expr);
        }
        for (const LinearExpressionProto& expr :
             ct.inverse().f_expr_inverse()) {
          f(expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kReservoir: {
      const ReservoirConstraintProto& proto = ct.reservoir();
      for (const LinearExpressionProto& expr : proto.time_exprs()) {
        f(expr);
      }
      for (const LinearExpressionProto& expr : proto.level_changes()) {
        f(expr);
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kTable:
      if (ct.table().vars().empty()) {
        for (const LinearExpressionProto& expr : ct.table().exprs()) {
          f(expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kAutomaton:
      if (ct.automaton().vars().empty()) {
        for (const LinearExpressionProto& expr : ct.automaton().exprs()) {
          f(expr);
        }
      }
      break;
    case ConstraintProto::ConstraintCase::kInterval: {
      const IntervalConstraintProto& proto = ct.interval();
      if (proto.has_start()) f(proto.start());
      if (proto.has_size()) f(proto.size());
      if (proto.has_end()) f(proto.end());
      break;
    }
    case ConstraintProto::ConstraintCase::kCumulative: {
      const CumulativeConstraintProto& proto = ct.cumulative();
      if (proto.has_capacity()) f(proto.capacity());
      for (const LinearExpressionProto& expr : proto.demands()) {
        f(expr);
      }
      break;
    }
  }
}

void ApplyToAllSharedArrayIndices(absl::FunctionRef<void(int*)> f,
                                  ConstraintProto* ct) {
  const auto apply = [&f](int index, auto setter) {
    f(&index);
    setter(index);
  };
  switch (ct->constraint_case()) {
    case ConstraintProto::ConstraintCase::kTable: {
      TableConstraintProto* table = ct->mutable_table();
      if (table->has_values_array()) {
        apply(table->values_array(),
              [table](int i) { table->set_values_array(i); });
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAutomaton: {
      AutomatonConstraintProto* automaton = ct->mutable_automaton();
      if (automaton->has_transition_tail_array()) {
        apply(automaton->transition_tail_array(),
              [automaton](int i) { automaton->set_transition_tail_array(i); });
      }
      if (automaton->has_transition_head_array()) {
        apply(automaton->transition_head_array(),
              [automaton](int i) { automaton->set_transition_head_array(i); });
      }
      if (automaton->has_transition_label_array()) {
        apply(automaton->transition_label_array(),
              [automaton](int i) { automaton->set_transition_label_array(i); });
      }
      break;
    }
    default:
      break;
  }
}

absl::Span<const int64_t> GetTableValues(const CpModelProto& model,
                                         const TableConstraintProto& table) {
  if (table.has_values_array()) {
    return model.int64_arrays(table.values_array()).values();
  }
  return table.values();
}

absl::Span<const int64_t> GetAutomatonTransitionTails(
    const CpModelProto& model, const AutomatonConstraintProto& automaton) {
  if (automaton.has_transition_tail_array()) {
    return model.int64_arrays(automaton.transition_tail_array()).values();
  }
  return automaton.transition_tail();
}

absl::Span<const int64_t> GetAutomatonTransitionHeads(
    const CpModelProto& model, const AutomatonConstraintProto& automaton) {
  if (automaton.has_transition_head_array()) {
    return model.int64_arrays(automaton.transition_head_array()).values();
  }
  return automaton.transition_head();
}

absl::Span<const int64_t> GetAutomatonTransitionLabels(
    const CpModelProto& model, const AutomatonConstraintProto& automaton) {
  if (automaton.has_transition_label_array()) {
    return model.int64_arrays(automaton.transition_label_array()).values();
  }
  return automaton.transition_label();
}

void RemoveUnusedSharedArrays(CpModelProto* model) {
  const int num_arrays = model->int64_arrays_size();
  if (num_arrays == 0) return;

  // Mark the used arrays, then compact them while preserving their order.
  std::vector<int> mapping(num_arrays, -1);
  for (ConstraintProto& ct : *model->mutable_constraints()) {
    ApplyToAllSharedArrayIndices(
        [&mapping](int* index) { mapping[*index] = 0; }, &ct);
  }
  int new_size = 0;
  for (int i = 0; i < num_arrays; ++i) {
    if (mapping[i] == -1) continue;
    mapping[i] = new_size;
    model->mutable_int64_arrays()->SwapElements(i, new_size);
    ++new_size;
  }
  if (new_size == num_arrays) return;
  model->mutable_int64_arrays()->DeleteSubrange(new_size,
                                                num_arrays - new_size);
  for (ConstraintProto& ct : *model->mutable_constraints()) {
    ApplyToAllSharedArrayIndices(
        [&mapping](int* index) { *index = mapping[*index]; }, &ct);
  }
}

namespace {

// Calls f(inline_field, set_shared_index) for each list of `ct` that can be
// stored in CpModelProto.int64_arrays but is currently stored inline.
template <typename F>
void ForEachShareableInlineArray(ConstraintProto* ct, const F& f) {
  switch (ct->constraint_case()) {
    case ConstraintProto::ConstraintCase::kTable: {
      TableConstraintProto* table = ct->mutable_table();
      if (!table->has_values_array()) {
        f(table->mutable_values(),
          [table](int i) { table->set_values_array(i); });
      }
      break;
    }
    case ConstraintProto::ConstraintCase::kAutomaton: {
      AutomatonConstraintProto* automaton = ct->mutable_automaton();
      if (!automaton->has_transition_tail_array()) {
        f(automaton->mutable_transition_tail(),
          [automaton](int i) { automaton->set_transition_tail_array(i); });
      }
      if (!automaton->has_transition_head_array()) {
        f(automaton->mutable_transition_head(),
          [automaton](int i) { automaton->set_transition_head_array(i); });
      }
      if (!automaton->has_transition_label_array()) {
        f(automaton->mutable_transition_label(),
          [automaton](int i) { automaton->set_transition_label_array(i); });
      }
      break;
    }
    default:
      break;
  }
}

}  // namespace

void ShareDuplicateArrays(CpModelProto* model) {
  // First pass: assign to each non-empty inline list (in a fixed traversal
  // order) the id of the first list with the same content, and count the
  // number of lists per id. Nothing is modified, so the spans stay valid.
  absl::flat_hash_map<absl::Span<const int64_t>, int> content_to_id;
  std::vector<int> occurrence_to_id;
  std::vector<int> id_to_count;
  for (ConstraintProto& ct : *model->mutable_constraints()) {
    ForEachShareableInlineArray(
        &ct,
        [&](google::protobuf::RepeatedField<int64_t>* field, auto /*setter*/) {
          if (field->empty()) return;
          const auto [it, inserted] = content_to_id.insert(
              {absl::MakeConstSpan(*field), id_to_count.size()});
          if (inserted) id_to_count.push_back(0);
          ++id_to_count[it->second];
          occurrence_to_id.push_back(it->second);
        });
  }
  content_to_id.clear();

  // Second pass, with the same traversal order: move the lists appearing at
  // least twice. The first occurrence of an id is always visited first and is
  // still intact when we copy it to its new shared array.
  std::vector<int> id_to_array(id_to_count.size(), -1);
  int occurrence = 0;
  for (ConstraintProto& ct : *model->mutable_constraints()) {
    ForEachShareableInlineArray(
        &ct, [&](google::protobuf::RepeatedField<int64_t>* field, auto setter) {
          if (field->empty()) return;
          const int id = occurrence_to_id[occurrence++];
          if (id_to_count[id] < 2) return;
          if (id_to_array[id] == -1) {
            id_to_array[id] = model->int64_arrays_size();
            model->add_int64_arrays()->mutable_values()->Swap(field);
          }
          field->Clear();
          setter(id_to_array[id]);
        });
  }
}

std::vector<int> UsedVariables(const ConstraintProto& ct) {
  std::vector<int> result;
  GetReferencesUsedByConstraint(ct, &result, &result);
  for (int& ref : result) {
    ref = PositiveRef(ref);
  }
  for (const int lit : ct.enforcement_literal()) {
    result.push_back(PositiveRef(lit));
  }
  gtl::STLSortAndRemoveDuplicates(&result);
  return result;
}

std::vector<int> UsedIntervals(const ConstraintProto& ct) {
  std::vector<int> used_intervals;
  switch (ct.constraint_case()) {
    case ConstraintProto::ConstraintCase::kBoolOr:
      break;
    case ConstraintProto::ConstraintCase::kBoolAnd:
      break;
    case ConstraintProto::ConstraintCase::kAtMostOne:
      break;
    case ConstraintProto::ConstraintCase::kExactlyOne:
      break;
    case ConstraintProto::ConstraintCase::kBoolXor:
      break;
    case ConstraintProto::ConstraintCase::kIntDiv:
      break;
    case ConstraintProto::ConstraintCase::kIntMod:
      break;
    case ConstraintProto::ConstraintCase::kLinMax:
      break;
    case ConstraintProto::ConstraintCase::kIntProd:
      break;
    case ConstraintProto::ConstraintCase::kLinear:
      break;
    case ConstraintProto::ConstraintCase::kAllDiff:
      break;
    case ConstraintProto::ConstraintCase::kDummyConstraint:
      break;
    case ConstraintProto::ConstraintCase::kElement:
      break;
    case ConstraintProto::ConstraintCase::kCircuit:
      break;
    case ConstraintProto::ConstraintCase::kRoutes:
      break;
    case ConstraintProto::ConstraintCase::kInverse:
      break;
    case ConstraintProto::ConstraintCase::kReservoir:
      break;
    case ConstraintProto::ConstraintCase::kTable:
      break;
    case ConstraintProto::ConstraintCase::kAutomaton:
      break;
    case ConstraintProto::ConstraintCase::kInterval:
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap:
      AddIndices(ct.no_overlap().intervals(), &used_intervals);
      break;
    case ConstraintProto::ConstraintCase::kNoOverlap2D:
      used_intervals.reserve(2 * ct.no_overlap_2d().x_intervals_size());
      AddIndices(ct.no_overlap_2d().x_intervals(), &used_intervals);
      AddIndices(ct.no_overlap_2d().y_intervals(), &used_intervals);
      break;
    case ConstraintProto::ConstraintCase::kCumulative:
      AddIndices(ct.cumulative().intervals(), &used_intervals);
      break;
    case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
      break;
  }
  gtl::STLSortAndRemoveDuplicates(&used_intervals);
  return used_intervals;
}

int64_t ComputeInnerObjective(const CpObjectiveProto& objective,
                              absl::Span<const int64_t> solution) {
  int64_t objective_value = 0;
  for (int i = 0; i < objective.vars_size(); ++i) {
    objective_value += objective.coeffs(i) * solution[objective.vars(i)];
  }
  return objective_value;
}

bool ExpressionContainsSingleRef(const LinearExpressionProto& expr) {
  return expr.offset() == 0 && expr.vars_size() == 1 &&
         std::abs(expr.coeffs(0)) == 1;
}

bool ExpressionIsAffine(const LinearExpressionProto& expr) {
  return expr.vars_size() <= 1;
}

// Returns the reference the expression can be reduced to. It will DCHECK that
// ExpressionContainsSingleRef(expr) is true.
int GetSingleRefFromExpression(const LinearExpressionProto& expr) {
  DCHECK(ExpressionContainsSingleRef(expr));
  return expr.coeffs(0) == 1 ? expr.vars(0) : NegatedRef(expr.vars(0));
}

void AddLinearExpressionToLinearConstraint(const LinearExpressionProto& expr,
                                           int64_t coefficient,
                                           LinearConstraintProto* linear) {
  for (int i = 0; i < expr.vars_size(); ++i) {
    linear->add_vars(expr.vars(i));
    linear->add_coeffs(expr.coeffs(i) * coefficient);
  }
  DCHECK(!linear->domain().empty());
  const int64_t shift = coefficient * expr.offset();
  if (shift != 0) {
    FillDomainInProto(ReadDomainFromProto(*linear).AdditionWith(Domain(-shift)),
                      linear);
  }
}

void AddWeightedLiteralToLinearConstraint(int lit, int64_t coeff,
                                          LinearConstraintProto* linear,
                                          int64_t* offset) {
  if (coeff == 0) return;
  if (RefIsPositive(lit)) {
    linear->add_vars(lit);
    linear->add_coeffs(coeff);
  } else {
    linear->add_vars(NegatedRef(lit));
    linear->add_coeffs(-coeff);
    *offset += coeff;
  }
}

void LiteralsToLinear(absl::Span<const int> literals, int64_t lb, int64_t ub,
                      LinearConstraintProto* linear) {
  linear->Clear();
  for (const int lit : literals) {
    if (RefIsPositive(lit)) {
      linear->add_vars(lit);
      linear->add_coeffs(1);
    } else {
      linear->add_vars(NegatedRef(lit));
      linear->add_coeffs(-1);
      lb -= 1;
      ub -= 1;
    }
  }
  linear->add_domain(lb);
  linear->add_domain(ub);
}

bool SafeAddDomains(const Domain& lhs, const Domain& rhs, Domain* out) {
  if (lhs.IsEmpty() || rhs.IsEmpty() || AtMinOrMaxInt64(rhs.Min()) ||
      AtMinOrMaxInt64(rhs.Max())) {
    return false;
  }
  constexpr int64_t kMinInt64 = std::numeric_limits<int64_t>::min();
  constexpr int64_t kMaxInt64 = std::numeric_limits<int64_t>::max();
  for (const ClosedInterval& interval : lhs) {
    if (interval.start != kMinInt64 &&
        (AtMinOrMaxInt64(CapAdd(interval.start, rhs.Min())) ||
         AtMinOrMaxInt64(CapAdd(interval.start, rhs.Max())))) {
      return false;
    }
    if (interval.end != kMaxInt64 &&
        (AtMinOrMaxInt64(CapAdd(interval.end, rhs.Min())) ||
         AtMinOrMaxInt64(CapAdd(interval.end, rhs.Max())))) {
      return false;
    }
  }
  Domain added = lhs.AdditionWith(rhs);
  if (added.IsEmpty()) return false;
  if (out != nullptr) *out = std::move(added);
  return true;
}

bool SafeAddLinearExpressionToLinearConstraint(
    const LinearExpressionProto& expr, int64_t coefficient,
    LinearConstraintProto* linear) {
  for (int i = 0; i < expr.vars_size(); ++i) {
    const int64_t prod = CapProd(expr.coeffs(i), coefficient);
    if (AtMinOrMaxInt64(prod)) return false;
    linear->add_vars(expr.vars(i));
    linear->add_coeffs(prod);
  }
  DCHECK(!linear->domain().empty());

  const int64_t shift = CapProd(coefficient, expr.offset());
  if (AtMinOrMaxInt64(shift)) return false;
  Domain d;
  if (!SafeAddDomains(ReadDomainFromProto(*linear), Domain(-shift), &d)) {
    return false;
  }
  FillDomainInProto(d, linear);
  return true;
}

bool LinearExpressionProtosAreEqual(const LinearExpressionProto& a,
                                    const LinearExpressionProto& b,
                                    int64_t b_scaling) {
  if (a.vars_size() != b.vars_size()) return false;
  if (a.offset() != b.offset() * b_scaling) return false;
  absl::flat_hash_map<int, int64_t> coeffs;
  for (int i = 0; i < a.vars_size(); ++i) {
    coeffs[a.vars(i)] += a.coeffs(i);
    coeffs[b.vars(i)] += -b.coeffs(i) * b_scaling;
  }

  for (const auto [var, coeff] : coeffs) {
    if (coeff != 0) return false;
  }
  return true;
}

uint64_t FingerprintExpression(const LinearExpressionProto& lin,
                               uint64_t seed) {
  uint64_t fp = seed;
  if (!lin.vars().empty()) {
    fp = FingerprintRepeatedField(lin.vars(), fp);
    fp = FingerprintRepeatedField(lin.coeffs(), fp);
  }
  fp = FingerprintSingleField(lin.offset(), fp);
  return fp;
}

uint64_t FingerprintModel(const CpModelProto& model, uint64_t seed) {
  uint64_t fp = seed;
  for (const IntegerVariableProto& var_proto : model.variables()) {
    fp = FingerprintRepeatedField(var_proto.domain(), fp);
  }
  for (const ConstraintProto& ct : model.constraints()) {
    if (!ct.enforcement_literal().empty()) {
      fp = FingerprintRepeatedField(ct.enforcement_literal(), fp);
    }
    switch (ct.constraint_case()) {
      case ConstraintProto::ConstraintCase::kBoolOr:
        fp = FingerprintRepeatedField(ct.bool_or().literals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kBoolAnd:
        fp = FingerprintRepeatedField(ct.bool_and().literals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kAtMostOne:
        fp = FingerprintRepeatedField(ct.at_most_one().literals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kExactlyOne:
        fp = FingerprintRepeatedField(ct.exactly_one().literals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kBoolXor:
        fp = FingerprintRepeatedField(ct.bool_xor().literals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kIntDiv:
        fp = FingerprintExpression(ct.int_div().target(), fp);
        for (const LinearExpressionProto& expr : ct.int_div().exprs()) {
          fp = FingerprintExpression(expr, fp);
        }
        break;
      case ConstraintProto::ConstraintCase::kIntMod:
        fp = FingerprintExpression(ct.int_mod().target(), fp);
        for (const LinearExpressionProto& expr : ct.int_mod().exprs()) {
          fp = FingerprintExpression(expr, fp);
        }
        break;
      case ConstraintProto::ConstraintCase::kLinMax: {
        fp = FingerprintExpression(ct.lin_max().target(), fp);
        for (const LinearExpressionProto& expr : ct.lin_max().exprs()) {
          fp = FingerprintExpression(expr, fp);
        }
        break;
      }
      case ConstraintProto::ConstraintCase::kIntProd:
        fp = FingerprintExpression(ct.int_prod().target(), fp);
        for (const LinearExpressionProto& expr : ct.int_prod().exprs()) {
          fp = FingerprintExpression(expr, fp);
        }
        break;
      case ConstraintProto::ConstraintCase::kLinear:
        fp = FingerprintRepeatedField(ct.linear().vars(), fp);
        fp = FingerprintRepeatedField(ct.linear().coeffs(), fp);
        fp = FingerprintRepeatedField(ct.linear().domain(), fp);
        break;
      case ConstraintProto::ConstraintCase::kAllDiff:
        for (const LinearExpressionProto& expr : ct.all_diff().exprs()) {
          fp = FingerprintExpression(expr, fp);
        }
        break;
      case ConstraintProto::ConstraintCase::kDummyConstraint:
        break;
      case ConstraintProto::ConstraintCase::kElement:
        fp = FingerprintSingleField(ct.element().index(), fp);
        fp = FingerprintSingleField(ct.element().target(), fp);
        fp = FingerprintRepeatedField(ct.element().vars(), fp);
        fp = FingerprintExpression(ct.element().linear_index(), fp);
        fp = FingerprintExpression(ct.element().linear_target(), fp);
        for (const LinearExpressionProto& expr : ct.element().exprs()) {
          fp = FingerprintExpression(expr, fp);
        }
        break;
      case ConstraintProto::ConstraintCase::kCircuit:
        fp = FingerprintRepeatedField(ct.circuit().heads(), fp);
        fp = FingerprintRepeatedField(ct.circuit().tails(), fp);
        fp = FingerprintRepeatedField(ct.circuit().literals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kRoutes:
        fp = FingerprintRepeatedField(ct.routes().heads(), fp);
        fp = FingerprintRepeatedField(ct.routes().tails(), fp);
        fp = FingerprintRepeatedField(ct.routes().literals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kInverse:
        if (!ct.inverse().f_direct().empty()) {
          fp = FingerprintRepeatedField(ct.inverse().f_direct(), fp);
          fp = FingerprintRepeatedField(ct.inverse().f_inverse(), fp);
        } else {
          for (const LinearExpressionProto& expr :
               ct.inverse().f_expr_direct()) {
            fp = FingerprintExpression(expr, fp);
          }
          for (const LinearExpressionProto& expr :
               ct.inverse().f_expr_inverse()) {
            fp = FingerprintExpression(expr, fp);
          }
        }
        break;
      case ConstraintProto::ConstraintCase::kReservoir:
        fp = FingerprintSingleField(ct.reservoir().min_level(), fp);
        fp = FingerprintSingleField(ct.reservoir().max_level(), fp);
        for (const LinearExpressionProto& expr : ct.reservoir().time_exprs()) {
          fp = FingerprintExpression(expr, fp);
        }
        for (const LinearExpressionProto& expr :
             ct.reservoir().level_changes()) {
          fp = FingerprintExpression(expr, fp);
        }
        break;
      case ConstraintProto::ConstraintCase::kTable:
        if (!ct.table().vars().empty()) {
          fp = FingerprintRepeatedField(ct.table().vars(), fp);
        } else {
          for (const LinearExpressionProto& expr : ct.table().exprs()) {
            fp = FingerprintExpression(expr, fp);
          }
        }
        fp = FingerprintRepeatedField(ct.table().values(), fp);
        if (ct.table().has_values_array()) {
          fp = FingerprintSingleField(ct.table().values_array(), fp);
        }
        fp = FingerprintSingleField(ct.table().negated(), fp);
        break;
      case ConstraintProto::ConstraintCase::kAutomaton:
        fp = FingerprintSingleField(ct.automaton().starting_state(), fp);
        fp = FingerprintRepeatedField(ct.automaton().final_states(), fp);
        fp = FingerprintRepeatedField(ct.automaton().transition_tail(), fp);
        fp = FingerprintRepeatedField(ct.automaton().transition_head(), fp);
        fp = FingerprintRepeatedField(ct.automaton().transition_label(), fp);
        if (ct.automaton().has_transition_tail_array()) {
          fp = FingerprintSingleField(ct.automaton().transition_tail_array(),
                                      fp);
        }
        if (ct.automaton().has_transition_head_array()) {
          fp = FingerprintSingleField(ct.automaton().transition_head_array(),
                                      fp);
        }
        if (ct.automaton().has_transition_label_array()) {
          fp = FingerprintSingleField(ct.automaton().transition_label_array(),
                                      fp);
        }
        if (!ct.automaton().vars().empty()) {
          fp = FingerprintRepeatedField(ct.automaton().vars(), fp);
        } else {
          for (const LinearExpressionProto& expr : ct.automaton().exprs()) {
            fp = FingerprintExpression(expr, fp);
          }
        }
        break;
      case ConstraintProto::ConstraintCase::kInterval:
        fp = FingerprintExpression(ct.interval().start(), fp);
        fp = FingerprintExpression(ct.interval().size(), fp);
        fp = FingerprintExpression(ct.interval().end(), fp);
        break;
      case ConstraintProto::ConstraintCase::kNoOverlap:
        fp = FingerprintRepeatedField(ct.no_overlap().intervals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kNoOverlap2D:
        fp = FingerprintRepeatedField(ct.no_overlap_2d().x_intervals(), fp);
        fp = FingerprintRepeatedField(ct.no_overlap_2d().y_intervals(), fp);
        break;
      case ConstraintProto::ConstraintCase::kCumulative:
        fp = FingerprintRepeatedField(ct.cumulative().intervals(), fp);
        fp = FingerprintExpression(ct.cumulative().capacity(), fp);
        for (const LinearExpressionProto& demand : ct.cumulative().demands()) {
          fp = FingerprintExpression(demand, fp);
        }
        break;
      case ConstraintProto::ConstraintCase::CONSTRAINT_NOT_SET:
        break;
    }
  }

  // Fingerprint the objective.
  if (model.has_objective()) {
    fp = FingerprintRepeatedField(model.objective().vars(), fp);
    fp = FingerprintRepeatedField(model.objective().coeffs(), fp);
    fp = FingerprintSingleField(model.objective().offset(), fp);
    fp = FingerprintSingleField(model.objective().scaling_factor(), fp);
    fp = FingerprintRepeatedField(model.objective().domain(), fp);
  } else if (model.has_floating_point_objective()) {
    fp = FingerprintRepeatedField(model.floating_point_objective().vars(), fp);
    fp =
        FingerprintRepeatedField(model.floating_point_objective().coeffs(), fp);
    fp = FingerprintSingleField(model.floating_point_objective().offset(), fp);
    fp =
        FingerprintSingleField(model.floating_point_objective().maximize(), fp);
  }

  for (const Int64ArrayProto& array : model.int64_arrays()) {
    fp = FingerprintRepeatedField(array.values(), fp);
  }

  if (model.has_solution_hint()) {
    fp = FingerprintRepeatedField(model.solution_hint().vars(), fp);
    fp = FingerprintRepeatedField(model.solution_hint().values(), fp);
  }

  // TODO(user): Should we fingerprint decision strategies?

  return fp;
}

#if defined(ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR)
static_assert(kTargetOsSupportsProtoDescriptor);
namespace {

// We need to print " { " instead of " {\n" to inline our variables like:
//
// variables { domain: [0, 1] }
//
// instead of
//
// variables {
//   domain: [0, 1] }
class InlineFieldPrinter
    : public google::protobuf::TextFormat::FastFieldValuePrinter {
  void PrintMessageStart(const google::protobuf::Message& /*message*/,
                         int /*field_index*/, int /*field_count*/,
                         bool /*single_line_mode*/,
                         google::protobuf::TextFormat::BaseTextGenerator*
                             generator) const override {
    generator->PrintLiteral(" { ");
  }
};

class InlineMessagePrinter
    : public google::protobuf::TextFormat::MessagePrinter {
 public:
  InlineMessagePrinter() {
    printer_.SetSingleLineMode(true);
    printer_.SetUseShortRepeatedPrimitives(true);
  }

  void Print(const google::protobuf::Message& message,
             bool /*single_line_mode*/,
             google::protobuf::TextFormat::BaseTextGenerator* generator)
      const override {
    buffer_.clear();
    CHECK(printer_.PrintToString(message, &buffer_));
    generator->Print(buffer_.data(), buffer_.size());
  }

 private:
  google::protobuf::TextFormat::Printer printer_;
  mutable std::string buffer_;
};

// Register an InlineFieldPrinter() for all the fields containing the message we
// want to print in one line.
void RegisterFieldPrinters(
    const google::protobuf::Descriptor* descriptor,
    absl::flat_hash_set<const google::protobuf::Descriptor*>* descriptors,
    google::protobuf::TextFormat::Printer* printer) {
  // Recursion stopper.
  if (!descriptors->insert(descriptor).second) return;

  for (int i = 0; i < descriptor->field_count(); ++i) {
    const google::protobuf::FieldDescriptor* field = descriptor->field(i);
    if (field->type() == google::protobuf::FieldDescriptor::TYPE_MESSAGE) {
      if (field->message_type() == IntegerVariableProto::descriptor() ||
          field->message_type() == LinearExpressionProto::descriptor()) {
        printer->RegisterFieldValuePrinter(field, new InlineFieldPrinter());
      } else {
        RegisterFieldPrinters(field->message_type(), descriptors, printer);
      }
    }
  }
}

}  // namespace

void SetupTextFormatPrinter(google::protobuf::TextFormat::Printer* printer) {
  printer->SetUseShortRepeatedPrimitives(true);
  absl::flat_hash_set<const google::protobuf::Descriptor*> descriptors;
  RegisterFieldPrinters(CpModelProto::descriptor(), &descriptors, printer);
  printer->RegisterMessagePrinter(IntegerVariableProto::descriptor(),
                                  new InlineMessagePrinter());
  printer->RegisterMessagePrinter(LinearExpressionProto::descriptor(),
                                  new InlineMessagePrinter());
}
#else
static_assert(!kTargetOsSupportsProtoDescriptor);
#endif  // defined(ORTOOLS_TARGET_OS_SUPPORTS_PROTO_DESCRIPTOR)

namespace {
bool ModelHasOnlyClausesAndBooleanVariables(const CpModelProto& cp_model,
                                            int* num_clauses) {
  const int num_vars = cp_model.variables().size();
  *num_clauses = 0;
  for (int v = 0; v < num_vars; ++v) {
    const auto& domain = cp_model.variables(v).domain();
    if (domain.size() != 2) return false;
    const int64_t lb = domain.Get(0);
    const int64_t ub = domain.Get(1);
    if (lb == ub) {
      if (lb != 0 && lb != 1) return false;
      ++(*num_clauses);
    } else if (lb != 0 || ub != 1) {
      return false;
    }
  }
  for (const ConstraintProto& ct : cp_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kBoolOr) {
      ++(*num_clauses);
    } else if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      *num_clauses += ct.bool_and().literals().size();
    } else {
      return false;
    }
  }
  return true;
}

bool ModelIsMaxSat(const CpModelProto& cp_model) {
  // We should only have bool_or and bool_and, and an integral objective.
  int num_clauses = 0;
  if (!cp_model.has_objective()) return false;
  const CpObjectiveProto& obj = cp_model.objective();
  const double scaling = obj.scaling_factor() == 0 ? 1.0 : obj.scaling_factor();
  if (std::round(scaling) != scaling) return false;
  if (std::round(obj.offset()) != obj.offset()) return false;
  return ModelHasOnlyClausesAndBooleanVariables(cp_model, &num_clauses);
}

bool ModelIsPureSat(const CpModelProto& cp_model, int* num_clauses) {
  // We just ignore the objective if there is one, and the model should just
  // contain bool_or and bool_and.
  return ModelHasOnlyClausesAndBooleanVariables(cp_model, num_clauses);
}

void ConvertSatCpModelProtoToClauses(
    const CpModelProto& cp_model,
    const std::function<void(const std::vector<Literal>&)>& add_clause) {
  const int num_vars = cp_model.variables().size();
  for (int v = 0; v < num_vars; ++v) {
    const auto& domain = cp_model.variables(v).domain();
    const int64_t lb = domain.Get(0);
    const int64_t ub = domain.Get(1);
    if (lb == ub) {
      add_clause({Literal(BooleanVariable(v), lb == 1)});
    }
  }
  auto literal = [](int lit) {
    return Literal(BooleanVariable(PositiveRef(lit)), RefIsPositive(lit));
  };
  std::vector<Literal> clause;
  for (const ConstraintProto& ct : cp_model.constraints()) {
    if (ct.constraint_case() == ConstraintProto::kBoolOr) {
      clause.clear();
      for (const int lit : ct.enforcement_literal()) {
        clause.push_back(literal(lit).Negated());
      }
      for (const int lit : ct.bool_or().literals()) {
        clause.push_back(literal(lit));
      }
      add_clause(clause);
    } else if (ct.constraint_case() == ConstraintProto::kBoolAnd) {
      for (const int lit : ct.bool_and().literals()) {
        clause.clear();
        for (const int lit : ct.enforcement_literal()) {
          clause.push_back(literal(lit).Negated());
        }
        clause.push_back(literal(lit));
        add_clause(clause);
      }
    }
  }
}
}  // namespace

bool ConvertCpModelProtoToCnf(const CpModelProto& cp_model, std::string* out) {
  out->clear();

  const int num_vars = cp_model.variables().size();
  int num_clauses = 0;
  if (!ModelIsPureSat(cp_model, &num_clauses)) return false;

  absl::StrAppend(out, "p cnf ", num_vars, " ", num_clauses, "\n");
  ConvertSatCpModelProtoToClauses(
      cp_model, [&out](absl::Span<const Literal> clause) {
        for (const Literal lit : clause) {
          absl::StrAppend(out, lit.SignedValue(), " ");
        }
        absl::StrAppend(out, "0\n");
      });
  return true;
}

bool ConvertCpModelProtoToWCnf(const CpModelProto& cp_model, std::string* out) {
  out->clear();

  if (!ModelIsMaxSat(cp_model)) return false;

  ConvertSatCpModelProtoToClauses(
      cp_model, [&out](const std::vector<Literal>& clause) {
        absl::StrAppend(out, "h ");
        for (const Literal lit : clause) {
          absl::StrAppend(out, lit.SignedValue(), " ");
        }
        absl::StrAppend(out, "0\n");
      });

  // Add the objective for MaxSAT problems.
  const CpObjectiveProto& obj = cp_model.objective();

  // MaxSAT is maximization, CP-SAT is minimization by default.
  // All weights must be > 0.
  //
  // If we maximize (b1 + b2) in CP-SAT, we will have
  // obj = minimize(-b1 - b2), scaling factor = -1.
  // In wcnf, we want 1 b1 0; 1 b2 0;
  //
  // If we minimize (b1 + b2), in CP-SAT, we will have
  // obj = b1 + b2, scaling factor = 1 (or not set).
  // In wcnf, we want 1 -b1 0; 1 -b2 0;
  //
  // Note that the objective displayed by a max-sat solve will thus not match
  // the real objective (it misses an offset and possibly a negation).
  for (int i = 0; i < obj.vars().size(); ++i) {
    const int64_t opp_coeff = -obj.coeffs(i);
    const Literal lit(BooleanVariable(obj.vars(i)), true);
    if (opp_coeff > 0) {
      absl::StrAppend(out, opp_coeff, " ", lit.SignedValue(), " 0\n");
    } else if (opp_coeff < 0) {
      absl::StrAppend(out, -opp_coeff, " ", lit.Negated().SignedValue(),
                      " 0\n");
    }
  }
  return true;
}

int CombineSeed(int base_seed, int64_t delta) {
  CHECK_GE(delta, 0);
  const uint64_t fp = FingerprintSingleField(delta, kDefaultFingerprintSeed);
  return static_cast<int>(FingerprintSingleField(base_seed, fp) & (0x7FFFFFFF));
}

bool IsAffineIntAbs(const ConstraintProto& ct) {
  if (ct.constraint_case() != ConstraintProto::kLinMax ||
      ct.lin_max().exprs_size() != 2 || ct.lin_max().target().vars_size() > 1 ||
      ct.lin_max().exprs(0).vars_size() != 1 ||
      ct.lin_max().exprs(1).vars_size() != 1) {
    return false;
  }

  const LinearArgumentProto& lin_max = ct.lin_max();
  if (lin_max.exprs(0).offset() != -lin_max.exprs(1).offset()) return false;
  if (lin_max.exprs(0).vars(0) != lin_max.exprs(1).vars(0)) {
    return false;
  }
  return lin_max.exprs(0).coeffs(0) == -lin_max.exprs(1).coeffs(0);
}

AffineExpr GetAffineExpr(const LinearExpressionProto& expr) {
  CHECK_LE(expr.vars_size(), 1);
  if (expr.vars().empty()) {
    return AffineExpr::Const(expr.offset());
  }
  CHECK_EQ(expr.coeffs().size(), 1);
  return AffineExpr{
      .var = expr.vars(0), .coeff = expr.coeffs(0), .offset = expr.offset()};
}

std::string AffineExpr::ToString() const {
  if (var < 0 || coeff == 0) {
    return absl::StrCat(offset);
  }
  const std::string offset_str =
      offset > 0 ? absl::StrCat(" + ", offset)
                 : (offset < 0 ? absl::StrCat(" - ", -offset) : "");
  if (coeff == 1) return absl::StrCat("X", var, offset_str);
  if (coeff == -1) return absl::StrCat("-X", var, offset_str);
  return absl::StrCat(coeff, " * X", var, offset_str);
}

int64_t GetAffineExprMin(const AffineExpr& expr,
                         const CpModelProto& model_proto) {
  DCHECK_LE(expr.var, model_proto.variables_size());
  if (expr.var < 0) return expr.offset;
  const auto& var_proto = model_proto.variables(expr.var);
  CHECK(!var_proto.domain().empty());
  if (expr.coeff >= 0) {
    const int64_t d_min = var_proto.domain(0);
    return expr.coeff * d_min + expr.offset;
  } else {
    const int64_t d_max = var_proto.domain(var_proto.domain_size() - 1);
    return expr.coeff * d_max + expr.offset;
  }
}

int64_t GetAffineExprMax(const AffineExpr& expr,
                         const CpModelProto& model_proto) {
  DCHECK_LE(expr.var, model_proto.variables_size());
  if (expr.var < 0) return expr.offset;
  const auto& var_proto = model_proto.variables(expr.var);
  CHECK(!var_proto.domain().empty());
  if (expr.coeff >= 0) {
    const int64_t d_max = var_proto.domain(var_proto.domain_size() - 1);
    return expr.coeff * d_max + expr.offset;
  } else {
    const int64_t d_min = var_proto.domain(0);
    return expr.coeff * d_min + expr.offset;
  }
}

double ComputeFloatObjectiveValue(const FloatObjectiveProto& proto,
                                  absl::Span<const int64_t> solution) {
  TightSum sum;
  sum.Add(proto.offset());
  for (int i = 0; i < proto.vars_size(); ++i) {
    sum.AddProd(proto.coeffs(i), solution[proto.vars(i)]);
  }
  return proto.maximize() ? sum.TightLowerBound() : sum.TightUpperBound();
}

bool CanonicalizeGraphArcsAndNodes(
    google::protobuf::RepeatedField<int32_t>* tails,
    google::protobuf::RepeatedField<int32_t>* heads,
    google::protobuf::RepeatedField<int32_t>* literals,
    bool keep_node_zero_index, int true_lit,
    absl::flat_hash_map<int, int>* old_node_index_to_new) {
  const int num_arcs = literals->size();
  DCHECK_EQ(tails->size(), num_arcs);
  DCHECK_EQ(heads->size(), num_arcs);
  if (num_arcs <= 1) return false;

  using Arc = std::tuple<int, int, int>;  // (lit, tail, head).
  constexpr int kUnmapped = std::numeric_limits<int>::max();

  std::vector<Arc> arcs;
  arcs.reserve(num_arcs);
  for (int i = 0; i < num_arcs; ++i) {
    arcs.emplace_back((*literals)[i], (*tails)[i], (*heads)[i]);
  }
  absl::c_sort(arcs);

  absl::flat_hash_map<int, int> old_to_new;
  old_to_new.reserve(num_arcs);
  int next_node = 0;
  if (keep_node_zero_index) {
    old_to_new[0] = 0;
    next_node = 1;
  }
  const auto get_new_node = [&](int old_node) {
    const auto [it, inserted] = old_to_new.try_emplace(old_node, next_node);
    if (inserted) ++next_node;
    return it->second;
  };
  const auto mapped_or_max = [&](int old_node) {
    const auto it = old_to_new.find(old_node);
    return it == old_to_new.end() ? kUnmapped : it->second;
  };

  // Pass 1: Assign node IDs from arcs with unique non-fixed literals, whose
  // order is independent of the original node numbering.
  std::vector<int> remaining_indices;
  for (int i = 0; i < num_arcs; ++i) {
    const int lit = std::get<0>(arcs[i]);
    const bool is_unique =
        lit != true_lit && (i == 0 || std::get<0>(arcs[i - 1]) != lit) &&
        (i + 1 == num_arcs || std::get<0>(arcs[i + 1]) != lit);
    if (is_unique) {
      get_new_node(std::get<1>(arcs[i]));
      get_new_node(std::get<2>(arcs[i]));
    } else {
      remaining_indices.push_back(i);
    }
  }

  // Pass 2: Iteratively propagate node IDs wave-by-wave across remaining
  // (duplicate or fixed-true) arcs adjacent to already-mapped nodes, ordered by
  // `(lit, mapped_or_max(tail), mapped_or_max(head))` so tie-breaking depends
  // only on already-canonicalized node IDs.
  while (!remaining_indices.empty()) {
    const int mapped_before = next_node;
    absl::c_sort(remaining_indices, [&](int a, int b) {
      const auto& [la, ta, ha] = arcs[a];
      const auto& [lb, tb, hb] = arcs[b];
      return std::make_tuple(la, mapped_or_max(ta), mapped_or_max(ha), ta, ha) <
             std::make_tuple(lb, mapped_or_max(tb), mapped_or_max(hb), tb, hb);
    });
    int new_size = 0;
    bool assigned_any = false;
    for (const int idx : remaining_indices) {
      const auto& [lit, tail, head] = arcs[idx];
      const int mapped_tail = mapped_or_max(tail);
      const int mapped_head = mapped_or_max(head);
      if (mapped_tail < mapped_before && mapped_head < mapped_before) {
        continue;
      }
      if (mapped_tail < mapped_before || mapped_head < mapped_before) {
        get_new_node(tail);
        get_new_node(head);
        assigned_any = true;
        continue;
      }
      remaining_indices[new_size++] = idx;
    }
    remaining_indices.resize(new_size);
    if (!assigned_any && !remaining_indices.empty()) {
      // Only completely unmapped components remain; seed one arc and repeat.
      const auto& [lit, tail, head] = arcs[remaining_indices[0]];
      get_new_node(tail);
      get_new_node(head);
    }
  }

  for (auto& [lit, tail, head] : arcs) {
    tail = old_to_new[tail];
    head = old_to_new[head];
  }
  absl::c_sort(arcs);

  bool modified = false;
  for (int i = 0; i < num_arcs; ++i) {
    const auto [lit, tail, head] = arcs[i];
    if ((*tails)[i] != tail || (*heads)[i] != head || (*literals)[i] != lit) {
      (*tails)[i] = tail;
      (*heads)[i] = head;
      (*literals)[i] = lit;
      modified = true;
    }
  }
  if (old_node_index_to_new != nullptr) {
    *old_node_index_to_new = std::move(old_to_new);
  }
  return modified;
}

}  // namespace sat
}  // namespace operations_research
