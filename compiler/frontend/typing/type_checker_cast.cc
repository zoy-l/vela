#include "compiler/frontend/typing/type_checker.h"

#include <optional>
#include <string>

#include "base/type_kind.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/generics/specialization.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {
TypeChecker::Type TypeChecker::CheckTypeOperation(const Expression& expression) {
  const auto type_test = expression.kind == Expression::Kind::TypeTest;
  auto target = ResolveType(expression.type, VoidTypePolicy::Forbidden);
  const auto& operand = *expression.operand;
  if (type_test) {
    facts_.lowering_conditions.erase(&expression);
  }
  auto source = CheckExpression(operand, nullptr);
  const auto* binding =
      operand.kind == Expression::Kind::Name ? LookupLocal(operand.text) : nullptr;
  const bool presence_test =
      target.kind == Type::Kind::Null && NullableReaderType(binding).has_value();
  if (target.kind != Type::Kind::ReactiveRead && !presence_test) {
    source = ReadReactiveValue(operand, source);
  }
  facts_.type_operands.insert_or_assign(&expression, target);
  if (!IsValid(source) || !IsValid(target)) {
    return InvalidType();
  }
  if (type_test) {
    if (const auto checked = CheckGenericTypeTest(expression, source, target)) {
      return *checked;
    }
  }
  const bool source_nominal = IsNominalType(source.kind);
  const bool target_nominal = IsNominalType(target.kind);
  const bool dynamic_source = source.kind == Type::Kind::Dynamic ||
                              (binding != nullptr && binding->type.kind == Type::Kind::Dynamic);
  const bool parameter_relation =
      (source.kind == Type::Kind::Parameter || target.kind == Type::Kind::Parameter) &&
      (IsSubtype(source, target) || IsSubtype(target, source));
  if (!presence_test && source.kind != Type::Kind::Null && !dynamic_source &&
      target.kind != Type::Kind::Dynamic && !(source_nominal && target_nominal) &&
      !parameter_relation) {
    const auto non_null_source = NonNullable(source);
    const auto non_null_target = NonNullable(target);
    const bool related =
        IsSameType(non_null_source, non_null_target) ||
        (source.kind == Type::Kind::ReactiveRead && target.kind == Type::Kind::ReactiveRead &&
         (IsSubtype(non_null_source, non_null_target) ||
          IsSubtype(non_null_target, non_null_source)));
    if (!related) {
      AddDiagnostic(
          expression.location,
          "type tests and casts require related types; numeric conversions use toInt()/toDouble()");
      return InvalidType();
    }
  }
  return type_test ? Type{.kind = Type::Kind::Bool, .name = kBoolTypeName} : target;
}

std::optional<TypeChecker::Type> TypeChecker::CheckGenericTypeTest(const Expression& expression,
                                                                   Type& source,
                                                                   Type& target) {
  if (source.kind == Type::Kind::Void) {
    AddDiagnostic(expression.operand->location, "void is not a value type");
    return InvalidType();
  }
  Type boolean{.kind = Type::Kind::Bool, .name = kBoolTypeName};
  if (specializer_->IsSpecializedTypeTest(expression)) {
    const auto truth = EvaluateTypeTest(source, target);
    if (truth != ConditionTruth::Unknown) {
      facts_.lowering_conditions.insert_or_assign(&expression, truth);
    }
    return boolean;
  }
  if (source.kind == Type::Kind::Parameter || target.kind == Type::Kind::Parameter) {
    if (checking_definitions_) {
      specializer_->MarkGenericTypeTest(expression);
    }
    const auto source_capability = ParameterCapability(source);
    const auto target_capability = ParameterCapability(target);
    if (!source_capability || !target_capability) {
      return boolean;
    }
    source = *source_capability;
    target = *target_capability;
  }
  return std::nullopt;
}

ConditionTruth TypeChecker::EvaluateTypeTest(const Type& source, const Type& target) const {
  using Truth = ConditionTruth;
  if (source.is_abstract || target.is_abstract || source.kind == Type::Kind::Never) {
    return Truth::Unknown;
  }
  if (target.kind == Type::Kind::Dynamic || IsSameType(source, target)) {
    return Truth::AlwaysTrue;
  }
  if (target.kind == Type::Kind::Never) {
    return Truth::AlwaysFalse;
  }
  if (source.kind == Type::Kind::Dynamic) {
    return Truth::Unknown;
  }
  if (source.kind == Type::Kind::Null) {
    return target.nullable ? Truth::AlwaysTrue : Truth::AlwaysFalse;
  }
  if (target.kind == Type::Kind::Null) {
    return source.nullable ? Truth::Unknown : Truth::AlwaysFalse;
  }
  const auto non_null_source = NonNullable(source);
  const auto non_null_target = NonNullable(target);
  const bool includes_source =
      IsSameType(non_null_source, non_null_target) ||
      (source.kind == Type::Kind::Class && target.kind == Type::Kind::Class &&
       IsSubtype(non_null_source, non_null_target));
  if (includes_source) {
    return !source.nullable || target.nullable ? Truth::AlwaysTrue : Truth::Unknown;
  }
  if (source.nullable && target.nullable) {
    return Truth::Unknown;
  }
  return EvaluateNonNullTypeTest(non_null_source, non_null_target);
}

ConditionTruth TypeChecker::EvaluateNonNullTypeTest(const Type& source, const Type& target) const {
  using Truth = ConditionTruth;
  if (IsNominalType(source.kind) && IsNominalType(target.kind)) {
    return source.kind == Type::Kind::Class && target.kind == Type::Kind::Class &&
                   !IsSubtype(target, source)
               ? Truth::AlwaysFalse
               : Truth::Unknown;
  }
  if (UsesCallableLayout(source.kind) && UsesCallableLayout(target.kind)) {
    return Truth::Unknown;
  }
  return source.kind != target.kind ? Truth::AlwaysFalse : Truth::Unknown;
}

}  // namespace vela::frontend
