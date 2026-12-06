#include "compiler/frontend/typing/type_checker.h"

#include <string>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {

TypeChecker::Type TypeChecker::CheckTypeOperation(const Expression& expression) {
  const auto target = ResolveType(expression.type, VoidTypePolicy::Forbidden);
  const auto& operand = *expression.operand;
  auto source = CheckExpression(operand, nullptr);
  const auto* binding = operand.kind == Expression::Kind::Name ? LookupLocal(operand.text) : nullptr;
  const bool presence_test = target.kind == Type::Kind::Null && NullableReaderType(binding).has_value();
  if (target.kind != Type::Kind::ReactiveRead && !presence_test) {
    source = ReadReactiveValue(operand, source);
  }
  facts_.type_operands.insert_or_assign(&expression, target);
  if (!IsValid(source) || !IsValid(target)) {
    return InvalidType();
  }
  const bool source_nominal =
      source.kind == Type::Kind::Class || source.kind == Type::Kind::Interface;
  const bool target_nominal =
      target.kind == Type::Kind::Class || target.kind == Type::Kind::Interface;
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
  return expression.kind == Expression::Kind::TypeTest
             ? Type{.kind = Type::Kind::Bool, .name = kBoolTypeName}
             : target;
}

}  // namespace vela::frontend
