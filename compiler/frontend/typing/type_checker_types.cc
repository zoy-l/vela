#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {

TypeChecker::Type TypeChecker::ResolveType(std::string_view name,
                                           SourceLocation location,
                                           VoidTypePolicy void_type) {
  return ResolveType(
      {
          .name = std::string(name),
          .location = location,
          .kind = TypeName::Kind::Named,
          .arguments = {},
          .parameter = {},
      },
      void_type);
}

TypeChecker::Type TypeChecker::ResolveType(const TypeName& type_name, VoidTypePolicy void_type) {
  if (type_name.kind == TypeName::Kind::Named && type_name.name == kNullTypeName) {
    return {.kind = Type::Kind::Null, .name = kNullTypeName};
  }
  if (type_name.kind == TypeName::Kind::Parameter) {
    return type_parameters_.at(type_name.parameter).type;
  }
  if (type_name.name == kReactiveReadTypeName) {
    if (type_name.arguments.size() != 1) {
      AddDiagnostic(type_name.location, "Reactive.read requires exactly one value type");
      return InvalidType();
    }
    const auto payload = ResolveType(type_name.arguments.front(), VoidTypePolicy::Forbidden);
    return IsValid(payload) ? ReactiveReadType(payload) : InvalidType();
  }
  if (type_name.kind == TypeName::Kind::Array || type_name.kind == TypeName::Kind::Nullable ||
      type_name.kind == TypeName::Kind::ReactiveList) {
    return ResolveWrappedValueType(type_name);
  }
  if (specializer_->AliasTemplate(type_name.name) != nullptr) {
    const auto expanded = specializer_->ExpandAlias(type_name);
    for (auto& diagnostic : specializer_->TakeDiagnostics()) {
      diagnostics_.push_back(std::move(diagnostic));
    }
    if (expanded.kind != type_name.kind || expanded.name != type_name.name) {
      return ResolveType(expanded, void_type);
    }
    return InvalidType();
  }
  if (type_name.kind == TypeName::Kind::Generic &&
      (specializer_->ClassTemplate(type_name.name) != nullptr ||
       specializer_->InterfaceTemplate(type_name.name) != nullptr)) {
    return ResolveClassInstantiation(type_name);
  }
  if (type_name.kind == TypeName::Kind::Generic) {
    return ResolveGenericType(type_name);
  }
  if (type_name.kind == TypeName::Kind::Function) {
    return ResolveFunctionType(type_name);
  }
  auto result = ResolveNamedType(type_name);
  if (void_type == VoidTypePolicy::Forbidden && result.kind == Type::Kind::Void) {
    AddDiagnostic(type_name.location, "void is not a value type");
    return InvalidType();
  }
  return result;
}

TypeChecker::Type TypeChecker::ResolveWrappedValueType(const TypeName& type_name) {
  if (type_name.kind == TypeName::Kind::ReactiveList) {
    if (type_name.arguments.size() != 1) {
      AddDiagnostic(type_name.location, "Reactive.list requires exactly one element type");
      return InvalidType();
    }
    const auto element = ResolveType(type_name.arguments.front(), VoidTypePolicy::Forbidden);
    return IsValid(element) ? ReactiveListType(element) : InvalidType();
  }
  auto element = ResolveType(type_name.arguments.front(), VoidTypePolicy::Forbidden);
  if (!IsValid(element)) {
    return InvalidType();
  }
  if (type_name.kind == TypeName::Kind::Array) {
    return ArrayType(element);
  }
  if (element.nullable || element.kind == Type::Kind::Dynamic || element.kind == Type::Kind::Null) {
    AddDiagnostic(type_name.location, "type is already nullable");
    return InvalidType();
  }
  return NullableType(element);
}

TypeChecker::Type TypeChecker::ResolveNamedType(const TypeName& type_name) {
  const auto found = types_.find(type_name.name);
  if (found != types_.end()) {
    return found->second;
  }
  if (const auto alias = aliases_.find(type_name.name); alias != aliases_.end()) {
    const auto result = ResolveType(alias->second->target, VoidTypePolicy::Allowed);
    types_.try_emplace(type_name.name, result);
    return result;
  }
  AddDiagnostic(type_name.location, "unknown type '" + type_name.name + "'");
  return InvalidType();
}

TypeChecker::Type TypeChecker::ResolveFunctionType(const TypeName& type_name) {
  FunctionInfo signature;
  for (std::size_t index = 0; index + 1 < type_name.arguments.size(); ++index) {
    signature.AddParameter(std::to_string(index),
                           ResolveType(type_name.arguments.at(index), VoidTypePolicy::Forbidden));
  }
  signature.return_type = ResolveType(type_name.arguments.back(), VoidTypePolicy::Allowed);
  return FunctionType(signature);
}

TypeChecker::Type TypeChecker::ArrayType(const Type& element) {
  const auto result = MakeArrayType(element);
  array_elements_.try_emplace(result.name, element);
  types_.try_emplace(result.name, result);
  return result;
}

TypeChecker::Type TypeChecker::ReactiveListType(const Type& element) {
  const auto result = MakeReactiveListType(element);
  array_elements_.try_emplace(result.name, element);
  types_.try_emplace(result.name, result);
  static_cast<void>(ArrayType(element));
  return result;
}

TypeChecker::Type TypeChecker::NonNullable(Type type) {
  if (type.kind == Type::Kind::Parameter) {
    type.known_non_null = true;
  }
  if (type.nullable) {
    type.name = NonNullableTypeName(type);
    type.nullable = false;
  }
  return type;
}

bool TypeChecker::CanAssign(const Type& target, const Type& value) const {
  if ((target.kind == Type::Kind::Dynamic || value.kind == Type::Kind::Dynamic) &&
      IsValid(target) && IsValid(value) && target.kind != Type::Kind::Void &&
      value.kind != Type::Kind::Void && target.kind != Type::Kind::Never) {
    return true;
  }
  return IsSubtype(value, target);
}

bool TypeChecker::IsSubtype(const Type& subtype, const Type& supertype) const {
  if (!IsValid(subtype) || !IsValid(supertype)) {
    return false;
  }
  if (subtype.kind == Type::Kind::Never) {
    return true;
  }
  if (supertype.kind == Type::Kind::Never) {
    return false;
  }
  if (IsSameType(subtype, supertype)) {
    return true;
  }
  if (subtype.kind == Type::Kind::Function && supertype.kind == Type::Kind::Function &&
      (!subtype.nullable || supertype.nullable)) {
    return IsFunctionSubtype(subtype, supertype);
  }
  if (subtype.kind != Type::Kind::Class && subtype.kind != Type::Kind::Parameter &&
      subtype.kind != Type::Kind::Future && subtype.kind != Type::Kind::ReactiveRead) {
    return subtype.kind == Type::Kind::Null
               ? supertype.nullable
               : (!subtype.nullable || supertype.nullable) &&
                     IsSameType(NonNullable(subtype), NonNullable(supertype));
  }
  return IsSubtypeThroughParents(subtype, supertype);
}

bool TypeChecker::IsFunctionSubtype(const Type& subtype, const Type& supertype) const {
  const auto source_name = NonNullableTypeName(subtype);
  const auto target_name = NonNullableTypeName(supertype);
  if (source_name == target_name) {
    return true;
  }
  const auto& source = function_types_.at(source_name);
  const auto& target = function_types_.at(target_name);
  if (source.parameters.size() != target.parameters.size() ||
      (source.return_type.kind != Type::Kind::Never &&
       !IsSameType(source.return_type, target.return_type))) {
    return false;
  }
  for (std::size_t index = 0; index < source.parameters.size(); ++index) {
    if (!IsSameType(source.parameters[index].type, target.parameters[index].type)) {
      return false;
    }
  }
  const auto matched = !target.narrowed_parameter ||
                       (source.narrowed_parameter &&
                        IsSubtype(*source.narrowed_parameter, *target.narrowed_parameter));
  const auto unmatched =
      !target.false_narrowed_parameter ||
      (source.false_narrowed_parameter &&
       IsSubtype(*source.false_narrowed_parameter, *target.false_narrowed_parameter));
  return matched && unmatched;
}

bool TypeChecker::IsSubtypeThroughParents(Type current, const Type& supertype) const {
  const auto nonnullable_supertype = NonNullable(supertype);
  auto remaining_bounds = type_parameters_.size();
  while (true) {
    if (current.kind == Type::Kind::Null) {
      return IsSameType(current, supertype) || supertype.nullable;
    }
    if (current.nullable && !supertype.nullable) {
      return false;
    }
    if (current.kind == Type::Kind::Class) {
      return IsClassSubtype(NonNullableTypeName(current), nonnullable_supertype);
    }
    const auto nonnullable_current = NonNullable(current);
    if (IsSameType(nonnullable_current, nonnullable_supertype)) {
      return true;
    }
    if (current.kind == Type::Kind::Future && supertype.kind == Type::Kind::Future) {
      const auto& payload = generic_arguments_.at(nonnullable_current.name).front();
      const auto& expected = generic_arguments_.at(nonnullable_supertype.name).front();
      // Future 沿用载荷适配契约；dynamic 载荷不能证明其它载荷类型。
      return (payload.kind != Type::Kind::Dynamic || expected.kind == Type::Kind::Dynamic) &&
             CanAssign(expected, payload);
    }
    if (current.kind == Type::Kind::ReactiveRead && supertype.kind == Type::Kind::ReactiveRead) {
      const auto& source = ReactiveReadPayload(current);
      const auto& target = ReactiveReadPayload(supertype);
      return target.kind == Type::Kind::Dynamic || IsSubtype(source, target);
    }
    const auto* parameter = FindTypeParameter(current);
    if (parameter == nullptr || !parameter->bound || remaining_bounds == 0) {
      return false;
    }
    --remaining_bounds;
    current = ParentType(*parameter->bound, ParentNullabilityFor(current));
  }
}

bool TypeChecker::IsClassSubtype(std::string_view subtype, const Type& supertype) const {
  const auto interface = supertype.kind == Type::Kind::Interface;
  if (!interface && supertype.kind != Type::Kind::Class) {
    return false;
  }
  auto name = subtype;
  // 关系在类合并前也会被查询，此时无效源码仍可能形成继承环。
  for (auto remaining = classes_.size(); remaining > 0; --remaining) {
    if (!interface && name == supertype.name) {
      return true;
    }
    const auto& owner = classes_.at(name);
    if (interface && owner.interfaces.contains(supertype.name)) {
      return true;
    }
    if (!owner.base_class) {
      return false;
    }
    name = *owner.base_class;
  }
  return false;
}

TypeChecker::ParentNullability TypeChecker::ParentNullabilityFor(const Type& subtype) {
  if (subtype.known_non_null) {
    return ParentNullability::NonNullable;
  }
  return subtype.nullable ? ParentNullability::Nullable : ParentNullability::Declared;
}

TypeChecker::Type TypeChecker::ParentType(Type parent, ParentNullability nullability) {
  if (nullability == ParentNullability::NonNullable) {
    return NonNullable(std::move(parent));
  }
  if (nullability == ParentNullability::Nullable) {
    return MakeNullableType(std::move(parent));
  }
  return parent;
}

void TypeChecker::AppendDirectSupertypes(const Type& type, std::vector<Type>& result) const {
  const auto nullability = ParentNullabilityFor(type);
  if (const auto* parameter = FindTypeParameter(type)) {
    if (parameter->bound) {
      result.push_back(ParentType(*parameter->bound, nullability));
    }
  } else if (type.kind == Type::Kind::Class) {
    const auto& owner = classes_.at(NonNullableTypeName(type));
    if (owner.base_class) {
      result.push_back(ParentType(types_.at(*owner.base_class), nullability));
    }
    for (const auto& interface : owner.interfaces) {
      result.push_back(ParentType(types_.at(interface), nullability));
    }
  }
}

void TypeChecker::RecordConversion(const Expression& expression,
                                   const Type& target,
                                   const Type& actual) {
  if ((actual.kind == Type::Kind::Dynamic && target.kind != Type::Kind::Dynamic &&
       IsValid(target) && target.kind != Type::Kind::Void) ||
      (target.kind == Type::Kind::Dynamic && actual.kind == Type::Kind::Enum)) {
    const auto inserted = facts_.checked_conversions.insert_or_assign(&expression, target).second;
    if (inserted && actual.kind == Type::Kind::Dynamic) {
      DiagnoseDynamicConversion(expression, target, actual);
    }
  }
}

void TypeChecker::DiagnoseDynamicConversion(const Expression& expression,
                                            const Type& target,
                                            const Type& actual) {
  if (actual.kind != Type::Kind::Dynamic || target.kind == Type::Kind::Dynamic ||
      target.kind == Type::Kind::Void || !IsValid(target)) {
    return;
  }
  const auto location = expression.location;
  if (!dynamic_diagnostics_.emplace(location.source_id, location.line, location.column, target.name)
           .second) {
    return;
  }
  AddDiagnostic(expression.location, "implicit conversion from dynamic to '" +
                                         std::string(target.name) +
                                         "' may fail at runtime; use 'as' or narrow with 'is'");
  auto& diagnostic = diagnostics_.back();
  diagnostic.severity = options_.implicit_dynamic_conversion;
  diagnostic.code = DiagnosticCode::ImplicitDynamicConversion;
}

void TypeChecker::CheckBooleanOperand(const Expression& expression,
                                      const Type& type,
                                      std::string_view message) {
  const Type boolean{.kind = Type::Kind::Bool, .name = kBoolTypeName};
  RecordConversion(expression, boolean, type);
  if (!CanAssign(boolean, type)) {
    DiagnoseOperandMismatch(expression, type, message);
  }
}

bool TypeChecker::IsNumeric(const Type& type) {
  return !type.nullable && (type.kind == Type::Kind::Int || type.kind == Type::Kind::Double);
}

bool TypeChecker::IsValid(const Type& type) {
  return type.kind != Type::Kind::Invalid;
}

std::string TypeChecker::TypeNameFor(const Type& type) const {
  if (type.name.empty()) {
    return "<invalid>";
  }
  return type.is_abstract ? DescribeType(type).ToString() : std::string(type.name);
}

}  // namespace vela::frontend
