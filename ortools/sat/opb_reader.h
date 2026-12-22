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

#ifndef ORTOOLS_SAT_OPB_READER_H_
#define ORTOOLS_SAT_OPB_READER_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/status_macros.h"
#include "absl/status/statusor.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/base/stl_util.h"
#include "ortools/base/types.h"
#include "ortools/sat/cp_model.pb.h"
#include "ortools/sat/cp_model_utils.h"
#include "ortools/util/line_reader.h"

namespace operations_research {
namespace sat {

// This class loads a file in pbo file format into a LinearBooleanProblem.
// The format is described here:
//   http://www.cril.univ-artois.fr/PB24/format.pdf
class OpbReader {
 public:
  // Loads and validates the given opb file into `model`, returning the number
  // of original variables in the problem on success.
  // Returns absl::UnimplementedError if the model contains an integer that does
  // not fit in int64_t, absl::InvalidArgumentError if the file is empty or
  // fails validation, or the underlying I/O error status on read failure.
  static absl::StatusOr<int> LoadAndValidate(absl::string_view filename,
                                             CpModelProto* model) {
    CHECK(model != nullptr);
    model->Clear();

    OpbReader reader;
    int num_lines = 0;

    // Read constraints line by line (1 constraint per line).
    // We process into a temporary structure to support non-linear constraints
    // and weighted constraints.
    ABSL_RETURN_IF_ERROR(ForEachLine(filename, [&](absl::string_view line) {
      ++num_lines;
      reader.ProcessNewLine(line);

      // Check if the model is supported. It is not supported if one constant
      // contains an integer that does not fit in an int64_t.
      return reader.model_is_supported_ ? LineReader::kContinue
                                        : LineReader::kStop;
    }));
    if (!reader.model_is_supported_) {
      return absl::UnimplementedError(absl::StrCat(
          "File '", filename, "' contains an integer outside int64_t range."));
    }
    if (num_lines == 0) {
      return absl::InvalidArgumentError(
          absl::StrCat("File '", filename, "' is empty."));
    }

    LOG(INFO) << "Read " << num_lines << " lines from " << filename;
    LOG(INFO) << "#variables: " << reader.num_variables_;
    LOG(INFO) << "#constraints: " << reader.constraints_.size();
    LOG(INFO) << "#objective: " << reader.objective_.size();
    if (reader.top_cost_.has_value()) {
      LOG(INFO) << "top_cost: " << reader.top_cost_.value();
    }

    const std::string error_message = reader.ValidateModel();
    if (!error_message.empty()) {
      return absl::InvalidArgumentError(absl::StrCat(
          "Error while trying to parse '", filename, "': ", error_message));
    }

    model->set_name(ExtractProblemName(filename));
    reader.BuildModel(model);
    return reader.num_variables_;
  }

 private:
  OpbReader() = default;
  OpbReader(const OpbReader&) = delete;
  OpbReader& operator=(const OpbReader&) = delete;

  // A term is coeff * Product(literals).
  // Note that it is okay to have duplicate literals here, we will just merge
  // them. Having a literal and its negation will always result in a product of
  // zero.
  struct PbTerm {
    int64_t coeff;
    std::vector<int> literals;  // CpModelProto literals
  };

  enum PbConstraintType {
    UNDEFINED_OPERATION,
    GE_OPERATION,
    EQ_OPERATION,
  };

  struct PbConstraint {
    std::vector<PbTerm> terms;
    PbConstraintType type = UNDEFINED_OPERATION;
    int64_t rhs = kint64min;
    int64_t soft_cost = kint64max;
  };

  // Since the problem name is not stored in the opb format, we infer it from
  // the file name.
  static std::string ExtractProblemName(absl::string_view filename) {
    const size_t found = filename.find_last_of('/');
    return std::string(found != absl::string_view::npos
                           ? filename.substr(found + 1)
                           : filename);
  }

  void ProcessNewLine(absl::string_view line) {
    const std::vector<std::string> words =
        absl::StrSplit(line, absl::ByAnyChar(" ;"), absl::SkipEmpty());
    if (words.empty() || words[0].empty() || words[0][0] == '*') return;

    if (words[0] == "soft:") {
      if (words.size() == 1) return;
      int64_t top_cost;
      if (!ParseInt64Into(words[1], &top_cost)) return;
      top_cost_ = top_cost;
      return;
    }

    if (words[0] == "min:") {
      for (int i = 1; i < words.size(); ++i) {
        const std::string& word = words[i];
        if (word.empty() || word[0] == ';') continue;
        if (word[0] == 'x') {
          const int index = ParseIndex(word.substr(1));
          num_variables_ = std::max(num_variables_, index);
          objective_.back().literals.push_back(
              PbLiteralToCpModelLiteral(index));
        } else if (word[0] == '~' && word[1] == 'x') {
          const int index = ParseIndex(word.substr(2));
          num_variables_ = std::max(num_variables_, index);
          objective_.back().literals.push_back(
              NegatedRef(PbLiteralToCpModelLiteral(index)));
        } else {
          // Note that coefficients always appear before the variable/variables.
          PbTerm term;
          if (!ParseInt64Into(word, &term.coeff)) return;
          objective_.emplace_back(std::move(term));
        }
      }

      // Normalize objective literals.
      for (PbTerm& term : objective_) {
        if (term.literals.size() <= 1) continue;
        gtl::STLSortAndRemoveDuplicates(&term.literals);
        CHECK_GT(term.literals.size(), 1);
      }

      return;
    }

    PbConstraint constraint;
    for (int i = 0; i < words.size(); ++i) {
      const std::string& word = words[i];
      CHECK(!word.empty());
      if (word[0] == '[') {  // Soft constraint.
        if (!ParseInt64Into(word.substr(1, word.size() - 2),
                            &constraint.soft_cost)) {
          return;
        }
      } else if (word == ">=") {
        CHECK_LT(i + 1, words.size());
        constraint.type = GE_OPERATION;
        if (!ParseInt64Into(words[i + 1], &constraint.rhs)) return;
        break;
      } else if (word == "=") {
        CHECK_LT(i + 1, words.size());
        constraint.type = EQ_OPERATION;
        if (!ParseInt64Into(words[i + 1], &constraint.rhs)) return;
        break;
      } else if (word[0] == 'x') {
        const int index = ParseIndex(word.substr(1));
        num_variables_ = std::max(num_variables_, index);
        constraint.terms.back().literals.push_back(
            PbLiteralToCpModelLiteral(index));
      } else if (word[0] == '~' && word[1] == 'x') {
        const int index = ParseIndex(word.substr(2));
        num_variables_ = std::max(num_variables_, index);
        constraint.terms.back().literals.push_back(
            NegatedRef(PbLiteralToCpModelLiteral(index)));
      } else {
        // Note that coefficients always appear before the variable/variables.
        PbTerm term;
        if (!ParseInt64Into(word, &term.coeff)) return;
        constraint.terms.emplace_back(std::move(term));
      }
    }

    // Normalize literals.
    for (PbTerm& term : constraint.terms) {
      if (term.literals.size() <= 1) continue;
      gtl::STLSortAndRemoveDuplicates(&term.literals);
      CHECK_GT(term.literals.size(), 1);
    }

    constraints_.push_back(std::move(constraint));
  }

  std::string ValidateModel() {
    // Normalize and validate constraints.
    for (const PbConstraint& constraint : constraints_) {
      if (constraint.rhs == kint64min) {
        return "constraint error: undefined rhs";
      }

      if (constraint.type == UNDEFINED_OPERATION) {
        return "constraint error: undefined operation";
      }

      for (const PbTerm& term : constraint.terms) {
        if (term.coeff == 0) {
          return "constraint error: coefficient cannot be zero";
        }
        if (term.literals.empty()) return "constraint error: empty literals";
        if (term.literals.size() == 1) {
          if (!RefIsPositive(term.literals[0])) {
            return "constraint error: linear terms must use positive literals";
          }
        }
      }
    }

    if (top_cost_.has_value() && *top_cost_ < 0) {
      return "objective error: top cost cannot be negative";
    }

    // Normalize and validate objective.
    if (objective_.empty()) return "";  // No objective.

    for (const PbTerm& term : objective_) {
      if (term.coeff == 0) return "objective error: coefficient cannot be zero";
      if (term.literals.empty()) return "objective error: empty literals";
      if (term.literals.size() == 1) {
        if (!RefIsPositive(term.literals[0])) {
          return "objective error: linear terms must use positive literals";
        }
        return "";
      }
    }

    return "";
  }

  static int PbLiteralToCpModelLiteral(int pb_literal) {
    return pb_literal > 0 ? pb_literal - 1 : -pb_literal;
  }

  bool ParseInt64Into(const std::string& word, int64_t* value) {
    if (!absl::SimpleAtoi(word, value)) {
      VLOG(1) << "Failed to parse int64_t: " << word;
      model_is_supported_ = false;
      return false;
    }
    return true;
  }

  static int ParseIndex(absl::string_view word) {
    int index;
    CHECK(absl::SimpleAtoi(word, &index));
    return index;
  }

  int GetVariable(const PbTerm& term, CpModelProto* model) {
    CHECK(!term.literals.empty());
    if (term.literals.size() == 1) {
      CHECK(RefIsPositive(term.literals[0]));
      return term.literals[0];
    }

    const auto it = product_to_var_.find(term.literals);
    if (it != product_to_var_.end()) {
      return it->second;
    }

    const int var_index = model->variables_size();
    IntegerVariableProto* var_proto = model->add_variables();
    var_proto->add_domain(0);
    var_proto->add_domain(1);

    product_to_var_[term.literals] = var_index;

    // Link the new variable to the terms.
    // var_index => and(literals).
    ConstraintProto* var_to_literals = model->add_constraints();
    var_to_literals->add_enforcement_literal(var_index);

    // and(literals) => var_index.
    ConstraintProto* literals_to_var = model->add_constraints();
    literals_to_var->mutable_bool_and()->add_literals(var_index);

    for (const int proto_literal : term.literals) {
      var_to_literals->mutable_bool_and()->add_literals(proto_literal);
      literals_to_var->add_enforcement_literal(proto_literal);
    }

    return var_index;
  }

  void BuildModel(CpModelProto* model) {
    // We know how many variables we have, so we can add them all.
    for (int i = 0; i < num_variables_; ++i) {
      IntegerVariableProto* var = model->add_variables();
      var->add_domain(0);
      var->add_domain(1);
    }

    for (const PbConstraint& constraint : constraints_) {
      ConstraintProto* ct = model->add_constraints();
      LinearConstraintProto* lin = ct->mutable_linear();
      for (const PbTerm& term : constraint.terms) {
        lin->add_vars(GetVariable(term, model));
        lin->add_coeffs(term.coeff);
      }
      if (constraint.type == GE_OPERATION) {
        lin->add_domain(constraint.rhs);
        lin->add_domain(kint64max);
      } else if (constraint.type == EQ_OPERATION) {
        lin->add_domain(constraint.rhs);
        lin->add_domain(constraint.rhs);
      } else {
        LOG(FATAL) << "Unsupported operation: " << constraint.type;
      }

      const bool is_soft =
          constraint.soft_cost != kint64max &&
          (!top_cost_.has_value() || constraint.soft_cost < *top_cost_);
      if (is_soft) {
        const int violation_var_index = model->variables_size();
        IntegerVariableProto* violation_var = model->add_variables();
        violation_var->add_domain(0);
        violation_var->add_domain(1);

        // Update the objective.
        model->mutable_objective()->add_vars(violation_var_index);
        model->mutable_objective()->add_coeffs(constraint.soft_cost);

        // Add the enforcement literal to ct.
        ct->add_enforcement_literal(NegatedRef(violation_var_index));
      }
    }

    if (!objective_.empty()) {
      CpObjectiveProto* obj = model->mutable_objective();
      for (const PbTerm& term : objective_) {
        obj->add_vars(GetVariable(term, model));
        obj->add_coeffs(term.coeff);
      }
    }

    // Per the WBO specification, valid assignments must have total violated
    // soft-constraint cost strictly less than `top_cost_`.
    if (top_cost_.has_value()) {
      CpObjectiveProto* obj = model->mutable_objective();
      obj->add_domain(kint64min);
      obj->add_domain(*top_cost_ - 1);
    }
  }

  int num_variables_ = 0;
  std::vector<PbTerm> objective_;
  std::vector<PbConstraint> constraints_;
  absl::flat_hash_map<absl::Span<const int>, int> product_to_var_;
  bool model_is_supported_ = true;
  std::optional<int64_t> top_cost_;
};

}  // namespace sat
}  // namespace operations_research

#endif  // ORTOOLS_SAT_OPB_READER_H_
