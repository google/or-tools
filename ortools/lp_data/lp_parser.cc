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

#include "ortools/lp_data/lp_parser.h"

#include <algorithm>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "absl/log/check.h"
#include "absl/log/log.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/match.h"
#include "absl/strings/numbers.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_split.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/lp_data/lp_data.h"
#include "ortools/lp_data/lp_types.h"
#include "ortools/lp_data/proto_utils.h"
#include "re2/re2.h"

namespace operations_research {
namespace glop {

using ::operations_research::glop_internal::LpParsedTerm;
using ::operations_research::glop_internal::LpParserCallback;

namespace {

using StringPiece = ::re2::StringPiece;
using ::absl::StatusOr;

enum class LPSolveTokenType {
  ERROR,
  END,
  ADDAND,
  VALUE,
  INF,
  NAME,
  SIGN_LE,
  SIGN_EQ,
  SIGN_GE,
  COMA,
};

bool TokenIsBound(LPSolveTokenType token_type) {
  if (token_type == LPSolveTokenType::VALUE ||
      token_type == LPSolveTokenType::INF) {
    return true;
  }
  return false;
}

// Not thread safe.
class LPSolveParser {
 public:
  // Accepts the string in LP file format (used by LinearProgram::Dump()).
  // On success, populates the linear program *lp and returns true. Otherwise,
  // returns false and leaves *lp in an unspecified state.
  [[nodiscard]] bool Parse(absl::string_view model, LinearProgram* lp);

 private:
  bool ParseEmptyLine(StringPiece line);
  bool ParseObjective(StringPiece objective);
  bool ParseIntegerVariablesList(StringPiece line);
  bool ParseConstraint(StringPiece constraint);
  LPSolveTokenType ConsumeToken(StringPiece* sp);
  bool SetVariableBounds(ColIndex col, Fractional lb, Fractional ub);

  // Linear program populated by the Parse() method. Not owned.
  LinearProgram* lp_;

  // Contains the last consumed coefficient and name. The name can be the
  // optimization direction, a constraint name, or a variable name.
  Fractional consumed_coeff_;
  std::string consumed_name_;

  // To remember whether the variable bounds had already been set.
  std::set<ColIndex> bounded_variables_;
};

bool LPSolveParser::Parse(absl::string_view model, LinearProgram* lp) {
  lp_ = lp;
  bounded_variables_.clear();
  lp_->Clear();

  std::vector<StringPiece> lines =
      absl::StrSplit(model, ';', absl::SkipEmpty());
  bool has_objective = false;

  for (StringPiece line : lines) {
    if (!has_objective && ParseObjective(line)) {
      has_objective = true;
    } else if (!ParseConstraint(line) && !ParseIntegerVariablesList(line) &&
               !ParseEmptyLine(line)) {
      LOG(INFO) << "Error in line: " << line;
      return false;
    }
  }

  // Bound the non-bounded variables between -inf and +inf. We need to do this,
  // as glop bounds a variable by default between 0 and +inf.
  for (ColIndex col(0); col < lp_->num_variables(); ++col) {
    if (bounded_variables_.find(col) == bounded_variables_.end()) {
      lp_->SetVariableBounds(col, -kInfinity, +kInfinity);
    }
  }

  lp_->CleanUp();
  return true;
}

bool LPSolveParser::ParseEmptyLine(StringPiece line) {
  if (ConsumeToken(&line) == LPSolveTokenType::END) return true;
  return false;
}

bool LPSolveParser::ParseObjective(StringPiece objective) {
  // Get the required optimization direction.
  if (ConsumeToken(&objective) != LPSolveTokenType::NAME) return false;
  if (absl::EqualsIgnoreCase(consumed_name_, "min")) {
    lp_->SetMaximizationProblem(false);
  } else if (absl::EqualsIgnoreCase(consumed_name_, "max")) {
    lp_->SetMaximizationProblem(true);
  } else {
    return false;
  }

  // Get the optional offset.
  LPSolveTokenType token_type = ConsumeToken(&objective);
  if (token_type == LPSolveTokenType::VALUE) {
    lp_->SetObjectiveOffset(consumed_coeff_);
    token_type = ConsumeToken(&objective);
  } else {
    lp_->SetObjectiveOffset(0.0);
  }

  // Get the addands.
  while (token_type == LPSolveTokenType::ADDAND) {
    const ColIndex col = lp_->FindOrCreateVariable(consumed_name_);
    if (lp_->objective_coefficients()[col] != 0.0) return false;
    lp_->SetObjectiveCoefficient(col, consumed_coeff_);
    token_type = ConsumeToken(&objective);
  }
  return token_type == LPSolveTokenType::END;
}

bool LPSolveParser::ParseIntegerVariablesList(StringPiece line) {
  // Get the required "int" or "bin" keyword.
  bool binary_list = false;
  if (ConsumeToken(&line) != LPSolveTokenType::NAME) return false;
  if (absl::EqualsIgnoreCase(consumed_name_, "bin")) {
    binary_list = true;
  } else if (!absl::EqualsIgnoreCase(consumed_name_, "int")) {
    return false;
  }

  // Get the list of integer variables, separated by optional comas.
  LPSolveTokenType token_type = ConsumeToken(&line);
  while (token_type == LPSolveTokenType::ADDAND) {
    if (consumed_coeff_ != 1.0) return false;
    const ColIndex col = lp_->FindOrCreateVariable(consumed_name_);
    lp_->SetVariableType(col, LinearProgram::VariableType::INTEGER);
    if (binary_list && !SetVariableBounds(col, 0.0, 1.0)) return false;
    token_type = ConsumeToken(&line);
    if (token_type == LPSolveTokenType::COMA) {
      token_type = ConsumeToken(&line);
    }
  }

  // The last token must be END.
  if (token_type != LPSolveTokenType::END) return false;
  return true;
}

bool LPSolveParser::ParseConstraint(StringPiece constraint) {
  const StatusOr<ParsedConstraint> parsed_constraint_or_status =
      ::operations_research::glop::ParseConstraint(constraint);
  if (!parsed_constraint_or_status.ok()) return false;
  const ParsedConstraint& parsed_constraint =
      parsed_constraint_or_status.value();

  // Set the variables bounds without creating new constraints.
  if (parsed_constraint.name.empty() &&
      parsed_constraint.coefficients.size() == 1 &&
      parsed_constraint.coefficients[0] == 1.0) {
    const ColIndex col =
        lp_->FindOrCreateVariable(parsed_constraint.variable_names[0]);
    if (!SetVariableBounds(col, parsed_constraint.lower_bound,
                           parsed_constraint.upper_bound)) {
      return false;
    }
  } else {
    const RowIndex num_constraints_before_adding_variable =
        lp_->num_constraints();
    // The constraint has a name, or there are more than variable, or the
    // coefficient is not 1. Thus, create and fill a new constraint.
    // We don't use SetConstraintName() because constraints named that way
    // cannot be found via FindOrCreateConstraint() (see comment on
    // SetConstraintName()), which can be useful for tests using ParseLP.
    const RowIndex row =
        parsed_constraint.name.empty()
            ? lp_->CreateNewConstraint()
            : lp_->FindOrCreateConstraint(parsed_constraint.name);
    if (lp_->num_constraints() == num_constraints_before_adding_variable) {
      // No constraints were added, meaning we found one.
      LOG(INFO) << "Two constraints with the same name: "
                << parsed_constraint.name;
      return false;
    }
    if (!AreBoundsValid(parsed_constraint.lower_bound,
                        parsed_constraint.upper_bound)) {
      return false;
    }
    lp_->SetConstraintBounds(row, parsed_constraint.lower_bound,
                             parsed_constraint.upper_bound);
    for (int i = 0; i < parsed_constraint.variable_names.size(); ++i) {
      const ColIndex variable =
          lp_->FindOrCreateVariable(parsed_constraint.variable_names[i]);
      lp_->SetCoefficient(row, variable, parsed_constraint.coefficients[i]);
    }
  }
  return true;
}

bool SimpleAtoFractional(absl::string_view str, double* value) {
  return absl::SimpleAtod(str, value);
}

bool LPSolveParser::SetVariableBounds(ColIndex col, Fractional lb,
                                      Fractional ub) {
  if (bounded_variables_.find(col) == bounded_variables_.end()) {
    // The variable was not bounded yet, thus reset its bounds.
    bounded_variables_.insert(col);
    lp_->SetVariableBounds(col, -kInfinity, kInfinity);
  }
  // Set the bounds only if their stricter and valid.
  lb = std::max(lb, lp_->variable_lower_bounds()[col]);
  ub = std::min(ub, lp_->variable_upper_bounds()[col]);
  if (!AreBoundsValid(lb, ub)) return false;
  lp_->SetVariableBounds(col, lb, ub);
  return true;
}

LPSolveTokenType ConsumeToken(StringPiece* sp, std::string* consumed_name,
                              Fractional* consumed_coeff) {
  DCHECK(consumed_name != nullptr);
  DCHECK(consumed_coeff != nullptr);
  // We use LazyRE2 everywhere so that all the patterns are just compiled once
  // when they are needed for the first time. This speed up the code
  // significantly. Note that the use of LazyRE2 is thread safe.
  static const LazyRE2 kEndPattern = {R"(\s*)"};

  // There is nothing more to consume.
  if (sp->empty() || RE2::FullMatch(*sp, *kEndPattern)) {
    return LPSolveTokenType::END;
  }

  // Return NAME if the next token is a line name, or integer variable list
  // indicator.
  static const LazyRE2 kNamePattern1 = {R"(\s*(\w[\w[\]]*):)"};
  static const LazyRE2 kNamePattern2 = {R"((?i)\s*(int)\s*:?)"};
  static const LazyRE2 kNamePattern3 = {R"((?i)\s*(bin)\s*:?)"};
  if (RE2::Consume(sp, *kNamePattern1, consumed_name))
    return LPSolveTokenType::NAME;
  if (RE2::Consume(sp, *kNamePattern2, consumed_name))
    return LPSolveTokenType::NAME;
  if (RE2::Consume(sp, *kNamePattern3, consumed_name))
    return LPSolveTokenType::NAME;

  // Return SIGN_* if the next token is a relation sign.
  static const LazyRE2 kLePattern = {R"(\s*<=?)"};
  if (RE2::Consume(sp, *kLePattern)) return LPSolveTokenType::SIGN_LE;
  static const LazyRE2 kEqPattern = {R"(\s*=)"};
  if (RE2::Consume(sp, *kEqPattern)) return LPSolveTokenType::SIGN_EQ;
  static const LazyRE2 kGePattern = {R"(\s*>=?)"};
  if (RE2::Consume(sp, *kGePattern)) return LPSolveTokenType::SIGN_GE;

  // Return COMA if the next token is a coma.
  static const LazyRE2 kComaPattern = {R"(\s*\,)"};
  if (RE2::Consume(sp, *kComaPattern)) return LPSolveTokenType::COMA;

  // Consume all plus and minus signs.
  std::string sign;
  int minus_count = 0;
  static const LazyRE2 kSignPattern = {R"(\s*([-+]{1}))"};
  while (RE2::Consume(sp, *kSignPattern, &sign)) {
    if (sign == "-") minus_count++;
  }

  // Return INF if the next token is an infinite value.
  static const LazyRE2 kInfPattern = {R"((?i)\s*inf)"};
  if (RE2::Consume(sp, *kInfPattern)) {
    *consumed_coeff = minus_count % 2 == 0 ? kInfinity : -kInfinity;
    return LPSolveTokenType::INF;
  }

  // Check if the next token is a value. If it is infinite return INF.
  std::string coeff;
  bool has_value = false;
  static const LazyRE2 kValuePattern = {
      R"(\s*([0-9]*\.?[0-9]+([eE][-+]?[0-9]+)?))"};
  if (RE2::Consume(sp, *kValuePattern, &coeff)) {
    if (!SimpleAtoFractional(coeff, consumed_coeff)) {
      // Note: If absl::SimpleAtod(), Consume(), and kValuePattern are correct,
      // this should never happen.
      LOG(ERROR) << "Text: " << coeff << " was matched by RE2 to be "
                 << "a floating point number, but absl::SimpleAtod() failed.";
      return LPSolveTokenType::ERROR;
    }
    if (!IsFinite(*consumed_coeff)) {
      VLOG(1) << "Value " << coeff << " treated as infinite.";
      return LPSolveTokenType::INF;
    }
    has_value = true;
  } else {
    *consumed_coeff = 1.0;
  }
  if (minus_count % 2 == 1) *consumed_coeff *= -1.0;

  // Return ADDAND (coefficient and name) if the next token is a variable name.
  // Otherwise, if we found a finite value previously, return VALUE.
  // Otherwise, return ERROR.
  std::string multiplication;
  static const LazyRE2 kAddandPattern = {R"(\s*(\*?)\s*([a-zA-Z_)][\w[\])]*))"};
  if (RE2::Consume(sp, *kAddandPattern, &multiplication, consumed_name)) {
    if (!multiplication.empty() && !has_value) return LPSolveTokenType::ERROR;
    return LPSolveTokenType::ADDAND;
  } else if (has_value) {
    return LPSolveTokenType::VALUE;
  }

  return LPSolveTokenType::ERROR;
}

LPSolveTokenType LPSolveParser::ConsumeToken(StringPiece* sp) {
  using ::operations_research::glop::ConsumeToken;
  return ConsumeToken(sp, &consumed_name_, &consumed_coeff_);
}

}  // namespace

StatusOr<ParsedConstraint> ParseConstraint(absl::string_view constraint) {
  ParsedConstraint parsed_constraint;
  // Get the name, if present.
  StringPiece constraint_copy{constraint};
  std::string consumed_name;
  Fractional consumed_coeff;
  if (ConsumeToken(&constraint_copy, &consumed_name, &consumed_coeff) ==
      LPSolveTokenType::NAME) {
    parsed_constraint.name = consumed_name;
    constraint = constraint_copy;
  }

  Fractional left_bound;
  Fractional right_bound;
  LPSolveTokenType left_sign(LPSolveTokenType::END);
  LPSolveTokenType right_sign(LPSolveTokenType::END);
  absl::flat_hash_set<std::string> used_variables;

  // Get the left bound and the relation sign, if present.
  LPSolveTokenType token_type =
      ConsumeToken(&constraint, &consumed_name, &consumed_coeff);
  if (TokenIsBound(token_type)) {
    left_bound = consumed_coeff;
    left_sign = ConsumeToken(&constraint, &consumed_name, &consumed_coeff);
    if (left_sign != LPSolveTokenType::SIGN_LE &&
        left_sign != LPSolveTokenType::SIGN_EQ &&
        left_sign != LPSolveTokenType::SIGN_GE) {
      return absl::InvalidArgumentError(
          "Expected an equality/inequality sign for the left bound.");
    }
    token_type = ConsumeToken(&constraint, &consumed_name, &consumed_coeff);
  }

  // Get the addands, if present.
  while (token_type == LPSolveTokenType::ADDAND) {
    if (!used_variables.insert(consumed_name).second) {
      return absl::InvalidArgumentError(
          absl::StrCat("Duplicate variable name: ", consumed_name));
    }
    parsed_constraint.variable_names.push_back(consumed_name);
    parsed_constraint.coefficients.push_back(consumed_coeff);
    token_type = ConsumeToken(&constraint, &consumed_name, &consumed_coeff);
  }

  // If the left sign was EQ there can be no right side.
  if (left_sign == LPSolveTokenType::SIGN_EQ &&
      token_type != LPSolveTokenType::END) {
    return absl::InvalidArgumentError(
        "Equality constraints can have only one bound.");
  }

  // Get the right sign and the right bound, if present.
  if (token_type != LPSolveTokenType::END) {
    right_sign = token_type;
    if (right_sign != LPSolveTokenType::SIGN_LE &&
        right_sign != LPSolveTokenType::SIGN_EQ &&
        right_sign != LPSolveTokenType::SIGN_GE) {
      return absl::InvalidArgumentError(
          "Expected an equality/inequality sign for the right bound.");
    }
    // If the right sign is EQ, there can be no left side.
    if (left_sign != LPSolveTokenType::END &&
        right_sign == LPSolveTokenType::SIGN_EQ) {
      return absl::InvalidArgumentError(
          "Equality constraints can have only one bound.");
    }
    if (!TokenIsBound(
            ConsumeToken(&constraint, &consumed_name, &consumed_coeff))) {
      return absl::InvalidArgumentError("Bound value was expected.");
    }
    right_bound = consumed_coeff;
    if (ConsumeToken(&constraint, &consumed_name, &consumed_coeff) !=
        LPSolveTokenType::END) {
      return absl::InvalidArgumentError(
          absl::StrCat("End of input was expected, found: ", constraint));
    }
  }

  // There was no constraint!
  if (left_sign == LPSolveTokenType::END &&
      right_sign == LPSolveTokenType::END) {
    return absl::InvalidArgumentError("The input constraint was empty.");
  }

  // Calculate bounds to set.
  parsed_constraint.lower_bound = -kInfinity;
  parsed_constraint.upper_bound = kInfinity;
  if (left_sign == LPSolveTokenType::SIGN_LE ||
      left_sign == LPSolveTokenType::SIGN_EQ) {
    parsed_constraint.lower_bound = left_bound;
  }
  if (left_sign == LPSolveTokenType::SIGN_GE ||
      left_sign == LPSolveTokenType::SIGN_EQ) {
    parsed_constraint.upper_bound = left_bound;
  }
  if (right_sign == LPSolveTokenType::SIGN_LE ||
      right_sign == LPSolveTokenType::SIGN_EQ) {
    parsed_constraint.upper_bound =
        std::min(parsed_constraint.upper_bound, right_bound);
  }
  if (right_sign == LPSolveTokenType::SIGN_GE ||
      right_sign == LPSolveTokenType::SIGN_EQ) {
    parsed_constraint.lower_bound =
        std::max(parsed_constraint.lower_bound, right_bound);
  }
  return parsed_constraint;
}

namespace {

// Definition of token types for the CPLEX LP tokenization.
enum class CplexLpTokenType {
  ERROR,
  END,
  WORD,
  NUMBER,
  PLUS,
  MINUS,
  ASTERISK,
  CARET,
  COLON,
  COMMA,
  LESS_OR_EQUAL,
  GREATER_OR_EQUAL,
  EQUAL,
  ARROW,
  BRACKET_OPEN,
  BRACKET_CLOSE,
  SLASH,
};

struct CplexLpToken {
  CplexLpTokenType type = CplexLpTokenType::ERROR;
  absl::string_view text;
  double value = 0.0;
};

// Skips spaces and comments in CPLEX format.
void SkipWhitespaceAndComments(absl::string_view* sp) {
  static const LazyRE2 kCplexLpWhitespace = {R"(\s+)"};
  static const LazyRE2 kCplexLpComment = {R"(\\.*?(?:\n|$))"};
  while (true) {
    if (RE2::Consume(sp, *kCplexLpWhitespace)) {
      continue;
    }
    if (RE2::Consume(sp, *kCplexLpComment)) {
      continue;
    }
    break;
  }
}

// Consumes one token from string_view using RE2.
CplexLpToken ConsumeBlankSeparatedToken(absl::string_view* sp) {
  SkipWhitespaceAndComments(sp);
  CplexLpToken token;
  if (sp->empty()) {
    token.type = CplexLpTokenType::END;
    return token;
  }

  // Pre-compiled regex patterns for standard CPLEX elements.
  static const LazyRE2 kCplexLpRelationSignPattern = {
      R"(\s*(<=|>=|==|<=|=|<|>))"};
  static const LazyRE2 kCplexLpValuePattern = {
      R"(\s*([0-9]*\.?[0-9]+(?:[eE][-+]?[0-9]+)?))"};
  static const LazyRE2 kCplexLpVariableNamePattern = {
      R"(\s*([a-zA-Z!$%&\?_{}|~][a-zA-Z0-9\.!$%&\(\)/_{}|~]*))"};

  const char c1 = (*sp)[0];
  if (sp->size() >= 2) {
    const absl::string_view c2 = sp->substr(0, 2);
    if (c2 == "->") {
      token.type = CplexLpTokenType::ARROW;
      token.text = c2;
      sp->remove_prefix(2);
      return token;
    }
  }

  std::string matched_relation;
  const absl::string_view pre_rel_sp = *sp;
  if (RE2::Consume(sp, *kCplexLpRelationSignPattern, &matched_relation)) {
    if (matched_relation == "<=" || matched_relation == "=<" ||
        matched_relation == "<") {
      token.type = CplexLpTokenType::LESS_OR_EQUAL;
    } else if (matched_relation == ">=" || matched_relation == "=>" ||
               matched_relation == ">") {
      token.type = CplexLpTokenType::GREATER_OR_EQUAL;
    } else {
      token.type = CplexLpTokenType::EQUAL;
    }
    token.text =
        absl::string_view(pre_rel_sp.data(), pre_rel_sp.size() - sp->size());
    return token;
  }

  bool found_single_char = true;
  switch (c1) {
    case '+':
      token.type = CplexLpTokenType::PLUS;
      break;
    case '-':
      token.type = CplexLpTokenType::MINUS;
      break;
    case '*':
      token.type = CplexLpTokenType::ASTERISK;
      break;
    case '^':
      token.type = CplexLpTokenType::CARET;
      break;
    case ':':
      token.type = CplexLpTokenType::COLON;
      break;
    case '[':
      token.type = CplexLpTokenType::BRACKET_OPEN;
      break;
    case ']':
      token.type = CplexLpTokenType::BRACKET_CLOSE;
      break;
    case ',':
      token.type = CplexLpTokenType::COMMA;
      break;
    case '/':
      token.type = CplexLpTokenType::SLASH;
      break;
    default:
      found_single_char = false;
      break;
  }

  if (found_single_char) {
    token.text = sp->substr(0, 1);
    sp->remove_prefix(1);
    return token;
  }

  std::string matched_value;
  const absl::string_view sp_pre_val = *sp;
  if (RE2::Consume(sp, *kCplexLpValuePattern, &matched_value)) {
    token.type = CplexLpTokenType::NUMBER;
    token.text =
        absl::string_view(sp_pre_val.data(), sp_pre_val.size() - sp->size());
    if (!absl::SimpleAtod(matched_value, &token.value)) {
      token.type = CplexLpTokenType::ERROR;
      return token;
    }
    return token;
  }

  std::string matched_name;
  const absl::string_view sp_pre_var = *sp;
  if (RE2::Consume(sp, *kCplexLpVariableNamePattern, &matched_name)) {
    if (matched_name.size() > 255) {
      token.type = CplexLpTokenType::ERROR;
      return token;
    }
    token.type = CplexLpTokenType::WORD;
    token.text = absl::string_view(sp_pre_var.data(), matched_name.size());
    return token;
  }

  token.type = CplexLpTokenType::ERROR;
  return token;
}

enum class ParserState {
  START,
  OBJECTIVE,
  CONSTRAINTS,
  BOUNDS,
  GENERALS,
  BINARIES,
  SEMICONTINUOUS,
  SOS,
  GENERAL_CONSTRAINTS,
  PIECEWISE_LINEAR_OBJECTIVE,
  USER_CUTS,
  SCENARIO,
  END
};

bool IsKeyword(absl::string_view text, absl::string_view keyword) {
  return absl::EqualsIgnoreCase(text, keyword);
}

// Checks state changes based on keywords.
bool CheckStateTransition(const CplexLpToken& token, absl::string_view* sp,
                          ParserState* state, bool* is_maximize = nullptr) {
  if (token.type != CplexLpTokenType::WORD) return false;

  if (IsKeyword(token.text, "min") || IsKeyword(token.text, "minimize") ||
      IsKeyword(token.text, "minimum")) {
    *state = ParserState::OBJECTIVE;
    if (is_maximize != nullptr) {
      *is_maximize = false;
    }
    return true;
  }
  if (IsKeyword(token.text, "max") || IsKeyword(token.text, "maximize") ||
      IsKeyword(token.text, "maximum")) {
    *state = ParserState::OBJECTIVE;
    if (is_maximize != nullptr) {
      *is_maximize = true;
    }
    return true;
  }

  if (IsKeyword(token.text, "subject") && !sp->empty()) {
    absl::string_view next_sp = *sp;
    CplexLpToken next_token = ConsumeBlankSeparatedToken(&next_sp);
    if (next_token.type == CplexLpTokenType::WORD &&
        IsKeyword(next_token.text, "to")) {
      *sp = next_sp;
      *state = ParserState::CONSTRAINTS;
      return true;
    }
  }
  if (IsKeyword(token.text, "such") && !sp->empty()) {
    absl::string_view next_sp = *sp;
    CplexLpToken next_token = ConsumeBlankSeparatedToken(&next_sp);
    if (next_token.type == CplexLpTokenType::WORD &&
        IsKeyword(next_token.text, "that")) {
      *sp = next_sp;
      *state = ParserState::CONSTRAINTS;
      return true;
    }
  }
  if (IsKeyword(token.text, "st") || IsKeyword(token.text, "s.t.") ||
      IsKeyword(token.text, "s.t")) {
    *state = ParserState::CONSTRAINTS;
    return true;
  }

  if (IsKeyword(token.text, "bounds") || IsKeyword(token.text, "bound")) {
    *state = ParserState::BOUNDS;
    return true;
  }

  if (IsKeyword(token.text, "general") || IsKeyword(token.text, "generals") ||
      IsKeyword(token.text, "gen") || IsKeyword(token.text, "integer") ||
      IsKeyword(token.text, "integers")) {
    *state = ParserState::GENERALS;
    return true;
  }

  if (IsKeyword(token.text, "binary") || IsKeyword(token.text, "binaries") ||
      IsKeyword(token.text, "bin")) {
    *state = ParserState::BINARIES;
    return true;
  }

  if (IsKeyword(token.text, "semis") ||
      IsKeyword(token.text, "semicontinuous")) {
    *state = ParserState::SEMICONTINUOUS;
    return true;
  }
  if (IsKeyword(token.text, "semi")) {
    // We need to check if this is followed by "continuous" or not, with an
    // hyphen in between or not, with spaces in between or not,
    absl::string_view temp_sp = *sp;
    CplexLpToken next_tok = ConsumeBlankSeparatedToken(&temp_sp);
    if (next_tok.type == CplexLpTokenType::MINUS) {
      CplexLpToken next_next = ConsumeBlankSeparatedToken(&temp_sp);
      if (IsKeyword(next_next.text, "continuous")) {
        *sp = temp_sp;
      }
    }
    *state = ParserState::SEMICONTINUOUS;
    return true;
  }

  if (IsKeyword(token.text, "sos")) {
    *state = ParserState::SOS;
    return true;
  }

  if (IsKeyword(token.text, "gencons") || IsKeyword(token.text, "g.c.")) {
    *state = ParserState::GENERAL_CONSTRAINTS;
    return true;
  }
  if (IsKeyword(token.text, "general")) {
    absl::string_view temp_sp = *sp;
    CplexLpToken next = ConsumeBlankSeparatedToken(&temp_sp);
    if (IsKeyword(next.text, "constraints") ||
        IsKeyword(next.text, "constraint")) {
      *state = ParserState::GENERAL_CONSTRAINTS;
      *sp = temp_sp;
      return true;
    }
  }

  if (IsKeyword(token.text, "pwlobj")) {
    *state = ParserState::PIECEWISE_LINEAR_OBJECTIVE;
    return true;
  }

  if (IsKeyword(token.text, "user")) {
    absl::string_view temp_sp = *sp;
    CplexLpToken next = ConsumeBlankSeparatedToken(&temp_sp);
    if (IsKeyword(next.text, "cuts")) {
      *state = ParserState::USER_CUTS;
      *sp = temp_sp;
      return true;
    }
  }

  if (IsKeyword(token.text, "scenario")) {
    *state = ParserState::SCENARIO;
    return true;
  }

  if (IsKeyword(token.text, "end")) {
    *state = ParserState::END;
    return true;
  }

  return false;
}

bool IsReservedKeyword(const absl::string_view name) {
  ParserState dummy;
  CplexLpToken dummy_tok;
  dummy_tok.type = CplexLpTokenType::WORD;
  dummy_tok.text = name;
  absl::string_view dummy_sp = "";
  return CheckStateTransition(dummy_tok, &dummy_sp, &dummy) ||
         IsKeyword(name, "inf") || IsKeyword(name, "infinity") ||
         IsKeyword(name, "free");
}

// Parses terms in the objective section.
bool ParseObjectiveTerms(absl::string_view* sp, LpParserCallback* callback) {
  absl::flat_hash_set<std::string> used_variables;
  absl::string_view temp_sp = *sp;
  CplexLpToken token = ConsumeBlankSeparatedToken(&temp_sp);
  if (token.type == CplexLpTokenType::WORD) {
    CplexLpToken next_tok = ConsumeBlankSeparatedToken(&temp_sp);
    if (next_tok.type == CplexLpTokenType::COLON) {
      if (IsReservedKeyword(token.text)) {
        return false;
      }
      *sp = temp_sp;
    }
  }

  while (true) {
    absl::string_view next_sp = *sp;
    CplexLpToken token = ConsumeBlankSeparatedToken(&next_sp);
    if (token.type == CplexLpTokenType::END) {
      break;
    }
    ParserState next_state;
    if (CheckStateTransition(token, &next_sp, &next_state)) {
      break;
    }

    bool is_negative = false;
    while (token.type == CplexLpTokenType::PLUS ||
           token.type == CplexLpTokenType::MINUS) {
      is_negative ^= (token.type == CplexLpTokenType::MINUS);
      *sp = next_sp;
      token = ConsumeBlankSeparatedToken(&next_sp);
    }

    double coeff = 1.0;
    bool has_coeff = false;
    if (token.type == CplexLpTokenType::NUMBER) {
      coeff = token.value;
      has_coeff = true;
      *sp = next_sp;
      token = ConsumeBlankSeparatedToken(&next_sp);
      if (token.type == CplexLpTokenType::ASTERISK) {
        *sp = next_sp;
        token = ConsumeBlankSeparatedToken(&next_sp);
      }
    }

    coeff = is_negative ? -coeff : coeff;

    if (token.type == CplexLpTokenType::WORD) {
      ParserState dummy_state;
      if (CheckStateTransition(token, &next_sp, &dummy_state)) {
        if (!has_coeff) {
          return false;
        }
        callback->OnObjectiveOffset(coeff);
        break;
      }

      std::string var_name(token.text);
      if (IsReservedKeyword(var_name)) {
        return false;
      }
      if (!used_variables.insert(var_name).second) {
        return false;
      }
      callback->OnObjectiveTerm(var_name, coeff);
      *sp = next_sp;
    } else {
      if (!has_coeff) {
        return false;
      }
      callback->OnObjectiveOffset(coeff);
    }
  }
  return true;
}

// Parses constraints.
bool ParseConstraintSection(absl::string_view* sp, LpParserCallback* callback) {
  while (true) {
    absl::string_view next_sp = *sp;
    CplexLpToken token = ConsumeBlankSeparatedToken(&next_sp);
    if (token.type == CplexLpTokenType::END) {
      break;
    }
    ParserState next_state;
    if (CheckStateTransition(token, &next_sp, &next_state)) {
      break;
    }

    std::string constraint_name;
    if (token.type == CplexLpTokenType::WORD) {
      CplexLpToken next_tok = ConsumeBlankSeparatedToken(&next_sp);
      if (next_tok.type == CplexLpTokenType::COLON) {
        constraint_name = std::string(token.text);
        if (IsReservedKeyword(constraint_name)) {
          return false;
        }
        *sp = next_sp;
        token = ConsumeBlankSeparatedToken(&next_sp);
      }
    }

    std::string indicator_var;
    bool has_indicator = false;
    bool activate_on_zero = false;

    if (token.type == CplexLpTokenType::WORD) {
      absl::string_view temp_sp = next_sp;
      CplexLpToken op_tok = ConsumeBlankSeparatedToken(&temp_sp);
      if (op_tok.type == CplexLpTokenType::EQUAL) {
        CplexLpToken val_tok = ConsumeBlankSeparatedToken(&temp_sp);
        if (val_tok.type == CplexLpTokenType::NUMBER &&
            (val_tok.value == 0.0 || val_tok.value == 1.0)) {
          CplexLpToken arrow_tok = ConsumeBlankSeparatedToken(&temp_sp);
          if (arrow_tok.type == CplexLpTokenType::ARROW) {
            indicator_var = std::string(token.text);
            if (IsReservedKeyword(indicator_var)) {
              return false;
            }
            activate_on_zero = (val_tok.value == 0.0);
            has_indicator = true;
            *sp = temp_sp;
            next_sp = *sp;
            token = ConsumeBlankSeparatedToken(&next_sp);
          }
        }
      }
    }

    std::vector<LpParsedTerm> terms;
    absl::flat_hash_set<std::string> used_variables;

    while (token.type != CplexLpTokenType::LESS_OR_EQUAL &&
           token.type != CplexLpTokenType::GREATER_OR_EQUAL &&
           token.type != CplexLpTokenType::EQUAL) {
      if (token.type == CplexLpTokenType::END) {
        return false;
      }
      ParserState dummy;
      if (CheckStateTransition(token, &next_sp, &dummy)) {
        return false;
      }

      bool is_negative = false;
      while (token.type == CplexLpTokenType::PLUS ||
             token.type == CplexLpTokenType::MINUS) {
        is_negative ^= (token.type == CplexLpTokenType::MINUS);
        *sp = next_sp;
        token = ConsumeBlankSeparatedToken(&next_sp);
      }

      double coeff = 1.0;
      if (token.type == CplexLpTokenType::NUMBER) {
        coeff = token.value;
        *sp = next_sp;
        token = ConsumeBlankSeparatedToken(&next_sp);
        if (token.type == CplexLpTokenType::ASTERISK) {
          *sp = next_sp;
          token = ConsumeBlankSeparatedToken(&next_sp);
        }
      }

      coeff = is_negative ? -coeff : coeff;

      if (token.type != CplexLpTokenType::WORD) {
        return false;
      }

      std::string var_name(token.text);
      if (IsReservedKeyword(var_name)) {
        return false;
      }
      if (!used_variables.insert(var_name).second) {
        return false;
      }

      terms.push_back({var_name, coeff});
      *sp = next_sp;
      token = ConsumeBlankSeparatedToken(&next_sp);
    }

    CplexLpTokenType rel_op = token.type;
    *sp = next_sp;

    token = ConsumeBlankSeparatedToken(&next_sp);
    bool is_negative = false;
    while (token.type == CplexLpTokenType::PLUS ||
           token.type == CplexLpTokenType::MINUS) {
      is_negative ^= (token.type == CplexLpTokenType::MINUS);
      *sp = next_sp;
      token = ConsumeBlankSeparatedToken(&next_sp);
    }

    double rhs_value = 0.0;
    if (token.type == CplexLpTokenType::NUMBER) {
      rhs_value = token.value;
    } else if (token.type == CplexLpTokenType::WORD &&
               (IsKeyword(token.text, "inf") ||
                IsKeyword(token.text, "infinity"))) {
      rhs_value = kInfinity;
    } else {
      return false;
    }

    rhs_value = is_negative ? -rhs_value : rhs_value;
    *sp = next_sp;

    double lower_bound = -kInfinity;
    double upper_bound = kInfinity;

    if (rel_op == CplexLpTokenType::LESS_OR_EQUAL) {
      upper_bound = rhs_value;
    } else if (rel_op == CplexLpTokenType::GREATER_OR_EQUAL) {
      lower_bound = rhs_value;
    } else if (rel_op == CplexLpTokenType::EQUAL) {
      lower_bound = rhs_value;
      upper_bound = rhs_value;
    }

    if (has_indicator) {
      callback->OnIndicatorConstraint(constraint_name, indicator_var,
                                      activate_on_zero, terms, lower_bound,
                                      upper_bound);
    } else {
      callback->OnConstraint(constraint_name, terms, lower_bound, upper_bound);
    }
  }
  return true;
}

// Parses a single variable bound definition statement.
bool ParseBoundStatement(absl::string_view* sp, LpParserCallback* callback) {
  absl::string_view next_sp = *sp;
  CplexLpToken token = ConsumeBlankSeparatedToken(&next_sp);

  bool is_negative = false;
  while (token.type == CplexLpTokenType::PLUS ||
         token.type == CplexLpTokenType::MINUS) {
    is_negative ^= (token.type == CplexLpTokenType::MINUS);
    *sp = next_sp;
    token = ConsumeBlankSeparatedToken(&next_sp);
  }

  const bool is_left_inf =
      token.type == CplexLpTokenType::WORD &&
      (IsKeyword(token.text, "inf") || IsKeyword(token.text, "infinity"));
  if (token.type == CplexLpTokenType::NUMBER || is_left_inf) {
    double fb = is_left_inf ? kInfinity : token.value;
    fb = is_negative ? -fb : fb;

    *sp = next_sp;
    CplexLpToken rel1 = ConsumeBlankSeparatedToken(&next_sp);
    if (rel1.type != CplexLpTokenType::LESS_OR_EQUAL) {
      return false;
    }

    *sp = next_sp;
    CplexLpToken var = ConsumeBlankSeparatedToken(&next_sp);
    if (var.type != CplexLpTokenType::WORD) {
      return false;
    }
    std::string var_name(var.text);
    if (IsReservedKeyword(var_name)) {
      return false;
    }
    *sp = next_sp;

    double lb = fb;
    std::optional<double> ub;

    CplexLpToken rel2 = ConsumeBlankSeparatedToken(&next_sp);
    if (rel2.type == CplexLpTokenType::LESS_OR_EQUAL) {
      *sp = next_sp;
      CplexLpToken val2 = ConsumeBlankSeparatedToken(&next_sp);
      bool is_negative2 = false;
      while (val2.type == CplexLpTokenType::PLUS ||
             val2.type == CplexLpTokenType::MINUS) {
        is_negative2 ^= (val2.type == CplexLpTokenType::MINUS);
        *sp = next_sp;
        val2 = ConsumeBlankSeparatedToken(&next_sp);
      }

      double ub_val = 0.0;
      if (val2.type == CplexLpTokenType::NUMBER) {
        ub_val = val2.value;
      } else if (val2.type == CplexLpTokenType::WORD &&
                 (IsKeyword(val2.text, "inf") ||
                  IsKeyword(val2.text, "infinity"))) {
        ub_val = kInfinity;
      } else {
        return false;
      }
      ub = is_negative2 ? -ub_val : ub_val;
      *sp = next_sp;
    }

    if (!AreBoundsValid(lb, ub.value_or(kInfinity))) {
      return false;
    }

    callback->OnVariableBounds(var_name, lb, ub);
    return true;
  }

  if (token.type == CplexLpTokenType::WORD) {
    std::string var_name(token.text);
    if (IsReservedKeyword(var_name)) {
      return false;
    }
    *sp = next_sp;

    CplexLpToken rel = ConsumeBlankSeparatedToken(&next_sp);
    if (rel.type == CplexLpTokenType::WORD && IsKeyword(rel.text, "free")) {
      *sp = next_sp;
      callback->OnVariableBounds(var_name, -kInfinity, kInfinity);
      return true;
    }

    if (rel.type != CplexLpTokenType::LESS_OR_EQUAL &&
        rel.type != CplexLpTokenType::GREATER_OR_EQUAL &&
        rel.type != CplexLpTokenType::EQUAL) {
      return false;
    }
    *sp = next_sp;

    CplexLpToken val = ConsumeBlankSeparatedToken(&next_sp);
    bool is_negative3 = false;
    while (val.type == CplexLpTokenType::PLUS ||
           val.type == CplexLpTokenType::MINUS) {
      is_negative3 ^= (val.type == CplexLpTokenType::MINUS);
      *sp = next_sp;
      val = ConsumeBlankSeparatedToken(&next_sp);
    }

    double num_val = 0.0;
    if (val.type == CplexLpTokenType::NUMBER) {
      num_val = val.value;
    } else if (val.type == CplexLpTokenType::WORD &&
               (IsKeyword(val.text, "inf") ||
                IsKeyword(val.text, "infinity"))) {
      num_val = kInfinity;
    } else {
      return false;
    }
    num_val = is_negative3 ? -num_val : num_val;
    *sp = next_sp;

    std::optional<double> lb;
    std::optional<double> ub;
    if (rel.type == CplexLpTokenType::LESS_OR_EQUAL) {
      ub = num_val;
    } else if (rel.type == CplexLpTokenType::GREATER_OR_EQUAL) {
      lb = num_val;
    } else if (rel.type == CplexLpTokenType::EQUAL) {
      lb = num_val;
      ub = num_val;
    }

    if (!AreBoundsValid(lb.value_or(-kInfinity), ub.value_or(kInfinity))) {
      return false;
    }

    callback->OnVariableBounds(var_name, lb, ub);
    return true;
  }

  return false;
}

// Parses bounds block.
bool ParseBoundsSection(absl::string_view* sp, LpParserCallback* callback) {
  while (true) {
    absl::string_view next_sp = *sp;
    CplexLpToken token = ConsumeBlankSeparatedToken(&next_sp);
    if (token.type == CplexLpTokenType::END) {
      break;
    }
    ParserState next_state;
    if (CheckStateTransition(token, &next_sp, &next_state)) {
      break;
    }
    if (!ParseBoundStatement(sp, callback)) {
      return false;
    }
  }
  return true;
}

// Parses lists of integers/binaries/semis.
bool ParseVariableListSection(absl::string_view* sp, bool is_binary,
                              LpParserCallback* callback,
                              bool is_semi = false) {
  while (true) {
    absl::string_view next_sp = *sp;
    CplexLpToken token = ConsumeBlankSeparatedToken(&next_sp);
    if (token.type == CplexLpTokenType::END) {
      break;
    }
    ParserState next_state;
    if (CheckStateTransition(token, &next_sp, &next_state)) {
      break;
    }

    if (token.type == CplexLpTokenType::COMMA) {
      *sp = next_sp;
      continue;
    }

    if (token.type != CplexLpTokenType::WORD) {
      return false;
    }

    std::string var_name(token.text);
    if (IsReservedKeyword(var_name)) {
      return false;
    }
    if (is_semi) {
      callback->OnVariableSemiContinuous(var_name);
    } else if (is_binary) {
      callback->OnVariableBinary(var_name);
    } else {
      callback->OnVariableInteger(var_name);
    }
    *sp = next_sp;
  }
  return true;
}

// Parses SOS constraints.
bool ParseSosSection(absl::string_view* sp, LpParserCallback* callback) {
  while (true) {
    absl::string_view next_sp = *sp;
    CplexLpToken token = ConsumeBlankSeparatedToken(&next_sp);
    if (token.type == CplexLpTokenType::END) {
      break;
    }
    ParserState next_state;
    if (CheckStateTransition(token, &next_sp, &next_state)) {
      break;
    }

    std::string sos_name;
    if (token.type == CplexLpTokenType::WORD) {
      absl::string_view temp_sp = next_sp;
      CplexLpToken colon_tok = ConsumeBlankSeparatedToken(&temp_sp);
      if (colon_tok.type == CplexLpTokenType::COLON) {
        sos_name = std::string(token.text);
        if (IsReservedKeyword(sos_name)) {
          return false;
        }
        *sp = temp_sp;
        next_sp = *sp;
        token = ConsumeBlankSeparatedToken(&next_sp);
      }
    }

    if (token.type != CplexLpTokenType::WORD) {
      return false;
    }
    bool is_type_2 = false;
    if (IsKeyword(token.text, "s1")) {
      is_type_2 = false;
    } else if (IsKeyword(token.text, "s2")) {
      is_type_2 = true;
    } else {
      return false;
    }
    *sp = next_sp;

    token = ConsumeBlankSeparatedToken(&next_sp);
    if (token.type != CplexLpTokenType::COLON) {
      return false;
    }
    *sp = next_sp;
    token = ConsumeBlankSeparatedToken(&next_sp);
    if (token.type != CplexLpTokenType::COLON) {
      return false;
    }
    *sp = next_sp;

    std::vector<LpParserCallback::SosMember> members;
    token = ConsumeBlankSeparatedToken(&next_sp);
    while (token.type == CplexLpTokenType::WORD) {
      ParserState dummy_state;
      if (CheckStateTransition(token, &next_sp, &dummy_state)) {
        break;
      }
      std::string var_name(token.text);
      if (IsReservedKeyword(var_name)) {
        return false;
      }
      *sp = next_sp;

      absl::string_view check_sp = next_sp;
      CplexLpToken colon = ConsumeBlankSeparatedToken(&check_sp);
      if (colon.type == CplexLpTokenType::COLON) {
        CplexLpToken val = ConsumeBlankSeparatedToken(&check_sp);
        if (val.type != CplexLpTokenType::NUMBER) {
          break;
        }
      }

      token = ConsumeBlankSeparatedToken(&next_sp);
      if (token.type != CplexLpTokenType::COLON) {
        return false;
      }
      *sp = next_sp;

      token = ConsumeBlankSeparatedToken(&next_sp);
      if (token.type != CplexLpTokenType::NUMBER) {
        return false;
      }
      double weight = token.value;
      members.push_back({var_name, weight});
      *sp = next_sp;

      token = ConsumeBlankSeparatedToken(&next_sp);
    }

    if (members.empty()) {
      return false;
    }

    callback->OnSosConstraint(sos_name, is_type_2, members);
  }
  return true;
}

class LinearProgramBuilderCallback : public LpParserCallback {
 public:
  explicit LinearProgramBuilderCallback(LinearProgram* lp)
      : lp_(lp), is_maximize_(false), objective_offset_(0.0) {}

  // Sets optimization direction.
  void OnObjectiveDirection(bool is_maximize) override {
    is_maximize_ = is_maximize;
  }

  // Sets constant offset.
  void OnObjectiveOffset(double offset) override { objective_offset_ = offset; }

  // Adds term to objective.
  void OnObjectiveTerm(absl::string_view var, double coeff) override {
    const ColIndex col = lp_->FindOrCreateVariable(var);
    lp_->SetObjectiveCoefficient(col, coeff);
  }

  // Updates current constraint structure.
  void OnConstraint(absl::string_view name,
                    absl::Span<const LpParsedTerm> terms, double lower_bound,
                    double upper_bound) override {
    const RowIndex row = name.empty() ? lp_->CreateNewConstraint()
                                      : lp_->FindOrCreateConstraint(name);
    lp_->SetConstraintBounds(row, lower_bound, upper_bound);
    for (const auto& term : terms) {
      const ColIndex col = lp_->FindOrCreateVariable(term.variable_name);
      lp_->SetCoefficient(row, col, term.coefficient);
    }
  }

  // Configures variable bounds.
  void OnVariableBounds(absl::string_view var, std::optional<double> lb,
                        std::optional<double> ub) override {
    const ColIndex col = lp_->FindOrCreateVariable(var);
    const double new_lb = lb.value_or(lp_->variable_lower_bounds()[col]);
    const double new_ub = ub.value_or(lp_->variable_upper_bounds()[col]);
    if (!AreBoundsValid(new_lb, new_ub)) {
      status_ =
          absl::InvalidArgumentError(absl::StrCat("Invalid bounds for ", var));
      return;
    }
    lp_->SetVariableBounds(col, new_lb, new_ub);
  }

  // Standard integer flag setting.
  void OnVariableInteger(absl::string_view var) override {
    const ColIndex col = lp_->FindOrCreateVariable(var);
    lp_->SetVariableType(col, LinearProgram::VariableType::INTEGER);
  }

  // Sets binary variable.
  void OnVariableBinary(absl::string_view var) override {
    const ColIndex col = lp_->FindOrCreateVariable(var);
    lp_->SetVariableType(col, LinearProgram::VariableType::INTEGER);
    double new_lb = std::max(0.0, lp_->variable_lower_bounds()[col]);
    double new_ub = std::min(1.0, lp_->variable_upper_bounds()[col]);
    lp_->SetVariableBounds(col, new_lb, new_ub);
  }

  void OnGeneralConstraint() override {
    status_ =
        absl::UnimplementedError("General constraints are not implemented.");
  }

  void OnPiecewiseLinearObjective() override {
    status_ = absl::UnimplementedError(
        "Piecewise-linear objectives are not implemented.");
  }

  void OnMultiObjective() override {
    status_ = absl::UnimplementedError("Multi-objectives are not implemented.");
  }

  void OnUserCut() override {
    status_ = absl::UnimplementedError("User cuts are not implemented.");
  }

  void OnScenario() override {
    status_ = absl::UnimplementedError("Scenarios are not implemented.");
  }

  absl::Status status() const override { return status_; }

  // Finalizes LP model structure.
  void Finalize() {
    lp_->SetMaximizationProblem(is_maximize_);
    lp_->SetObjectiveOffset(objective_offset_);
    lp_->CleanUp();
  }

 private:
  LinearProgram* lp_;
  bool is_maximize_;
  double objective_offset_;
  absl::flat_hash_set<ColIndex> bounded_variables_;
  absl::Status status_;
};

}  // namespace

bool ParseCplexLp(absl::string_view model, LpParserCallback* callback) {
  ParserState state = ParserState::START;
  absl::string_view sp = model;

  while (true) {
    SkipWhitespaceAndComments(&sp);
    if (sp.empty()) {
      break;
    }

    absl::string_view next_sp = sp;
    CplexLpToken token = ConsumeBlankSeparatedToken(&next_sp);

    ParserState next_state = state;
    bool is_maximize = false;
    if (CheckStateTransition(token, &next_sp, &next_state, &is_maximize)) {
      if (next_state == ParserState::OBJECTIVE) {
        callback->OnObjectiveDirection(is_maximize);
        absl::string_view temp_sp = next_sp;
        CplexLpToken next_tok = ConsumeBlankSeparatedToken(&temp_sp);
        if (IsKeyword(next_tok.text, "multi-objectives") ||
            IsKeyword(next_tok.text, "multi-objective")) {
          callback->OnMultiObjective();
        }
      }
      state = next_state;
      sp = next_sp;
      if (state == ParserState::END) {
        break;
      }
      continue;
    }

    switch (state) {
      case ParserState::START:
        return false;
      case ParserState::OBJECTIVE:
        if (!ParseObjectiveTerms(&sp, callback)) {
          return false;
        }
        break;
      case ParserState::CONSTRAINTS:
        if (!ParseConstraintSection(&sp, callback)) {
          return false;
        }
        break;
      case ParserState::BOUNDS:
        if (!ParseBoundsSection(&sp, callback)) {
          return false;
        }
        break;
      case ParserState::GENERALS:
        if (!ParseVariableListSection(&sp, /*is_binary=*/false, callback)) {
          return false;
        }
        break;
      case ParserState::BINARIES:
        if (!ParseVariableListSection(&sp, /*is_binary=*/true, callback)) {
          return false;
        }
        break;
      case ParserState::SEMICONTINUOUS:
        if (!ParseVariableListSection(&sp, /*is_binary=*/false, callback,
                                      /*is_semi=*/true)) {
          return false;
        }
        break;
      case ParserState::SOS:
        if (!ParseSosSection(&sp, callback)) {
          return false;
        }
        break;
      case ParserState::GENERAL_CONSTRAINTS:
        callback->OnGeneralConstraint();
        return false;
      case ParserState::PIECEWISE_LINEAR_OBJECTIVE:
        callback->OnPiecewiseLinearObjective();
        return false;
      case ParserState::USER_CUTS:
        callback->OnUserCut();
        return false;
      case ParserState::SCENARIO:
        callback->OnScenario();
        return false;
      default:
        return false;
    }
  }
  if (!callback->status().ok()) {
    return false;
  }
  return true;
}

bool ParseCplexLp(absl::string_view model, LinearProgram* lp) {
  lp->Clear();
  LinearProgramBuilderCallback builder(lp);
  if (!ParseCplexLp(model, &builder)) {
    return false;
  }
  builder.Finalize();
  return true;
}

bool ParseLp(absl::string_view model, LinearProgram* lp) {
  LPSolveParser parser;
  return parser.Parse(model, lp);
}

}  // namespace glop

absl::StatusOr<MPModelProto> ModelProtoFromLpFormat(absl::string_view model) {
  glop::LinearProgram lp;
  if (!ParseLp(model, &lp)) {
    return absl::InvalidArgumentError("Parsing error, see LOGs for details.");
  }
  MPModelProto model_proto;
  LinearProgramToMPModelProto(lp, &model_proto);
  return model_proto;
}

}  // namespace operations_research
