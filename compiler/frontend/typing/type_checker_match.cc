#include "compiler/frontend/typing/type_checker.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {

bool TypeChecker::IsMatchComplete(const Type& selector, const MatchCoverage& coverage) {
  if (selector.kind == Type::Kind::Null) {
    return coverage.null;
  }
  return coverage.values && (coverage.null || !selector.nullable);
}

void TypeChecker::CheckMatchConstant(const MatchArm& arm,
                                     const Type& base,
                                     MatchCoverage& coverage) {
  if (CheckConstantLabel(*arm.pattern, base, coverage.labels, arm.location,
                         ConstantLabelKind::Match) == CheckStatus::Failed) {
    return;
  }
  if (base.kind == Type::Kind::Bool) {
    coverage.values = coverage.labels.size() == 2;
  } else if (base.kind == Type::Kind::Enum) {
    coverage.values = coverage.labels.size() == enum_sizes_.at(base.name);
  }
}

TypeChecker::Type TypeChecker::CheckMatchPattern(const MatchArm& arm,
                                                 const Type& selector,
                                                 MatchCoverage& coverage) {
  auto base = NonNullable(selector);
  if (arm.kind == MatchArm::Kind::Constant) {
    if (arm.pattern->kind != Expression::Kind::NullLiteral) {
      CheckMatchConstant(arm, base, coverage);
      return base;
    }
    if (coverage.null) {
      AddDiagnostic(arm.location, "duplicate null pattern");
    }
    if (!selector.nullable && selector.kind != Type::Kind::Null) {
      AddDiagnostic(arm.location, "null pattern requires a nullable selector");
    }
    coverage.null = true;
    return {.kind = Type::Kind::Null, .name = kNullTypeName};
  }
  Type narrowed = selector;
  if (coverage.null) {
    narrowed = base;
  } else if (coverage.values && selector.nullable) {
    narrowed = {.kind = Type::Kind::Null, .name = kNullTypeName};
  }
  if (arm.kind == MatchArm::Kind::Binding &&
      DeclareLocal(arm.binding, narrowed, arm.location, BindingKind::Mutable, &arm) != nullptr) {
    facts_.match_bindings.emplace(&arm, narrowed);
  }
  coverage.null = true;
  coverage.values = true;
  return narrowed;
}

void TypeChecker::CheckMatchResult(const Expression& expression,
                                   const Type* expected,
                                   ReactiveReadExpectation read,
                                   Type& result) {
  const auto arm_type = read.type != nullptr
                            ? CheckExpressionCore(expression, nullptr, read)
                            : CheckExpression(expression, IsValid(result) ? &result : nullptr);
  if (!ExpressionCanComplete(expression)) {
    return;
  }
  const bool unresolved_return = result.kind == Type::Kind::Function &&
                                 !IsValid(function_types_.at(NonNullable(result).name).return_type);
  if (!IsValid(result) || unresolved_return) {
    result = arm_type;
  } else if (IsValid(arm_type) && !CanAssign(result, arm_type)) {
    if (expected == nullptr && CanAssign(arm_type, result)) {
      result = arm_type;
    } else if (read.type != nullptr && expected != nullptr && CanAssign(*expected, result) &&
               CanAssign(*expected, arm_type)) {
      result = *expected;
    } else {
      AddDiagnostic(expression.location, "match arms must produce the same type");
    }
  }
}

TypeChecker::Type TypeChecker::EnterMatchArm(const Expression& selector_expression,
                                             const MatchArm& arm,
                                             const Type& selector,
                                             MatchCoverage& coverage,
                                             PreparedMatchArm* prepared) {
  Type narrowed;
  if (prepared != nullptr) {
    narrowed = prepared->narrowed;
    scopes_.back() = std::move(prepared->scope);
  } else {
    if (IsMatchComplete(selector, coverage)) {
      AddDiagnostic(arm.location, "unreachable match arm");
    }
    narrowed = CheckMatchPattern(arm, selector, coverage);
  }
  if (selector_expression.kind == Expression::Kind::Name) {
    if (const auto* binding = LookupLocal(selector_expression.text)) {
      refinements_.Set(binding->id, narrowed);
    }
  }
  return narrowed;
}

std::vector<std::size_t> TypeChecker::MatchResultOrder(const Expression& expression,
                                                       const Type* expected,
                                                       MatchPhase phase) {
  const bool inferred = phase == MatchPhase::Complete && expected == nullptr;
  if (inferred && !prepared_matches_.contains(&expression) &&
      std::ranges::any_of(expression.arms, [&](const auto& arm) {
        return !CanCheckExpression(*arm.value, nullptr);
      })) {
    static_cast<void>(CheckMatch(expression, nullptr, MatchPhase::Prepare));
  }
  const auto prepared = prepared_matches_.find(&expression);
  std::vector<std::size_t> order;
  std::vector<std::size_t> deferred;
  for (std::size_t index = 0; index < expression.arms.size(); ++index) {
    bool ready = true;
    if (inferred && prepared != prepared_matches_.end()) {
      BeginScope();
      scopes_.back() = prepared->second.at(index).scope;
      ready = CanCheckExpression(*expression.arms[index].value, nullptr);
      EndScope();
    }
    (ready ? order : deferred).push_back(index);
  }
  order.insert(order.end(), deferred.begin(), deferred.end());
  return order;
}

TypeChecker::Type TypeChecker::CheckMatch(const Expression& expression,
                                          const Type* expected,
                                          MatchPhase phase,
                                          ReactiveReadExpectation read) {
  const auto order = MatchResultOrder(expression, expected, phase);
  std::vector<PreparedMatchArm> prepared;
  const auto found = prepared_matches_.find(&expression);
  const bool resumed = found != prepared_matches_.end();
  if (resumed) {
    prepared = std::move(found->second);
    prepared_matches_.erase(found);
  }
  const bool preparing = phase == MatchPhase::Prepare;
  const auto selector = preparing ? PrepareInferenceExpression(*expression.operand)
                                  : CheckExpression(*expression.operand, nullptr);
  std::optional<RefinementDelta> exits;
  bool has_normal_exit = false;
  MatchCoverage coverage;
  Type result = expected == nullptr || read.type != nullptr ? InvalidType() : *expected;
  for (const auto index : order) {
    const auto& arm = expression.arms.at(index);
    const auto branch = refinements_.BeginBranch();
    BeginScope();
    const auto narrowed = EnterMatchArm(*expression.operand, arm, selector, coverage,
                                        resumed ? &prepared.at(index) : nullptr);
    if (preparing) {
      PrepareInferenceReceiver(*arm.value);
      prepared.push_back({.narrowed = narrowed, .scope = scopes_.back()});
    } else {
      CheckMatchResult(*arm.value, expected, read, result);
    }
    EndScope();
    auto changes = refinements_.Capture(branch);
    if (!preparing && !ExpressionCanComplete(*arm.value)) {
      continue;
    }
    has_normal_exit = true;
    if (exits) {
      refinements_.Intersect(*exits, changes);
    } else {
      exits = std::move(changes);
    }
  }
  if (!resumed && (expression.arms.empty() || !IsMatchComplete(selector, coverage))) {
    AddDiagnostic(expression.location,
                  "match is not exhaustive; cover every value or add a wildcard/binding arm");
  }
  if (exits) {
    refinements_.Apply(*exits);
  }
  if (preparing) {
    prepared_matches_.emplace(&expression, std::move(prepared));
  } else if (!has_normal_exit && !expression.arms.empty()) {
    return {.kind = Type::Kind::Never, .name = kNeverTypeName};
  }
  return result;
}

}  // namespace vela::frontend
