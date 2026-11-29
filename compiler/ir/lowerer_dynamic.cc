#include "compiler/frontend/syntax/names.h"
#include "compiler/ir/declaration_bindings.h"
#include "compiler/ir/lowerer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/member.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"

namespace vela::ir {

void Lowerer::RegisterClassMembers(const frontend::ClassDescriptor& descriptor) {
  const auto receiver = RegisterRuntimeType(descriptor.type);
  for (const auto& name : descriptor.field_order) {
    const auto& field = descriptor.fields.at(name);
    if (field.visibility != frontend::Visibility::Public) {
      continue;
    }
    program_.members.push_back({
        .receiver_type = receiver,
        .name = name,
        .kind = MemberKind::Field,
        .target = field.index,
        .type = RegisterRuntimeType(field.type),
        .is_read_only = field.binding == frontend::BindingKind::Constant,
    });
  }
  std::vector<std::string> names;
  for (const auto& [name, signature] : descriptor.methods) {
    static_cast<void>(signature);
    names.push_back(name);
  }
  std::ranges::sort(names);
  for (const auto& name : names) {
    const auto& signature = descriptor.methods.at(name);
    if (name == frontend::kConstructorName ||
        signature.storage != frontend::MemberStorage::Instance ||
        !signature.type_arguments.empty()) {
      continue;
    }
    const auto& owner = signature.member_owner;
    if (signature.is_getter || signature.is_setter) {
      RegisterClassProperty(receiver, descriptor, name);
      continue;
    }
    const auto key = MethodKey(owner, DeclarationKind::Method, name);
    const auto target = function_ids_.find(key);
    if (signature.visibility != frontend::Visibility::Public || target == function_ids_.end()) {
      continue;
    }
    const std::array captures{MakeReceiverCapture(descriptor.type)};
    const auto selector = method_selectors_.find(key);
    const auto is_virtual = selector != method_selectors_.end();
    const auto wrapper =
        CallableClass(is_virtual ? selector->second : target->second,
                      is_virtual ? CallableMode::VirtualMethod : CallableMode::BoundMethod,
                      captures, is_virtual ? &signature : nullptr);
    program_.members.push_back(
        {.receiver_type = receiver, .name = name, .kind = MemberKind::Method, .target = wrapper});
  }
}

void Lowerer::RegisterClassProperty(std::uint32_t receiver,
                                    const frontend::ClassDescriptor& owner,
                                    const std::string& name) {
  MemberDefinition property{
      .receiver_type = receiver,
      .name = name,
      .kind = MemberKind::Property,
      .target = kInvalidFunctionTarget,
  };
  const auto& method = owner.methods.at(name);
  if (method.is_getter && method.visibility == frontend::Visibility::Public) {
    property.target =
        function_ids_.at(MethodKey(method.member_owner, DeclarationKind::Getter, name));
  }
  if (method.is_setter && method.setter_visibility == frontend::Visibility::Public) {
    property.setter =
        function_ids_.at(MethodKey(method.setter_owner, DeclarationKind::Setter, name));
  }
  if (property.target != kInvalidFunctionTarget || property.setter) {
    program_.members.push_back(std::move(property));
  }
}

Lowerer::LoweredValue Lowerer::LowerDynamicCall(const frontend::Expression& expression) {
  const auto location = expression.location;
  const auto value = LowerExpression(*expression.callee);
  const auto callable =
      EmitTemporary({.opcode = Opcode::Move, .lhs = value.reg, .location = location});
  const auto [arguments, names] = LowerDynamicArguments(expression);
  const auto result = AllocateRegister(location);
  const std::array values{callable, arguments, names};
  EmitBuiltinCall(Builtin::DynamicCall, result, values, location);
  return {.reg = result, .type = model_.expression_types.at(&expression)};
}

std::pair<RegisterId, RegisterId> Lowerer::LowerDynamicArguments(
    const frontend::Expression& expression) {
  const auto location = expression.location;
  const frontend::TypeDescriptor dynamic{
      .kind = frontend::TypeDescriptor::Kind::Dynamic,
      .name = frontend::kDynamicTypeName,
  };
  const frontend::TypeDescriptor string{
      .kind = frontend::TypeDescriptor::Kind::String,
      .name = frontend::kStringTypeName,
  };
  const auto count = static_cast<std::int64_t>(expression.arguments.size());
  const auto arguments = EmitTemporary({
      .opcode = Opcode::NewArray,
      .immediate = count,
      .index = RegisterArrayType(frontend::MakeArrayType(dynamic)),
      .location = location,
  });
  const auto names = EmitTemporary({
      .opcode = Opcode::NewArray,
      .immediate = count,
      .index = RegisterArrayType(frontend::MakeArrayType(string)),
      .location = location,
  });
  for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
    const auto& argument = expression.arguments.at(index);
    const auto actual = LowerExpression(*argument.value);
    const auto position = EmitTemporary({
        .opcode = Opcode::LoadInt,
        .immediate = static_cast<std::int64_t>(index),
        .location = argument.location,
    });
    Emit({
        .opcode = Opcode::SetIndex,
        .dst = arguments,
        .lhs = position,
        .rhs = actual.reg,
        .location = argument.location,
    });
    const auto text = EmitStringConstant(argument.name, argument.location);
    Emit({
        .opcode = Opcode::SetIndex,
        .dst = names,
        .lhs = position,
        .rhs = text.reg,
        .location = argument.location,
    });
  }
  return {arguments, names};
}

Lowerer::LoweredValue Lowerer::LowerDynamicMember(const frontend::Expression& expression,
                                                  Builtin operation) {
  if (operation == Builtin::DynamicMemberGet && HasDynamicPlace(*expression.object)) {
    const auto location = expression.location;
    const auto place = LowerDynamicPlace(*expression.object);
    const auto name = EmitStringConstant(expression.text, location);
    const auto nullable = EmitTemporary({
        .opcode = Opcode::LoadBool,
        .immediate = expression.null_safe ? 1 : 0,
        .location = location,
    });
    const auto result = AllocateRegister(location);
    const std::array arguments{place, name.reg, nullable};
    EmitBuiltinCall(Builtin::DynamicPlaceMemberGet, result, arguments, location);
    return {.reg = result, .type = model_.expression_types.at(&expression)};
  }
  const auto receiver = LowerExpression(*expression.object);
  const auto location = expression.location;
  const auto result = AllocateRegister(location);
  std::optional<std::size_t> null_jump;
  if (expression.null_safe) {
    null_jump = BeginNullSafe(receiver.reg, location);
  }
  const auto text = EmitStringConstant(expression.text, location);
  const std::array values{receiver.reg, text.reg};
  EmitBuiltinCall(operation, result, values, location);
  FinishNullSafe(null_jump, result, location);
  return {.reg = result, .type = model_.expression_types.at(&expression)};
}

Lowerer::LoweredValue Lowerer::LowerDynamicMethodCall(const frontend::Expression& expression) {
  const auto& callee = *expression.callee;
  const auto location = expression.location;
  LoweredValue plan;
  if (HasDynamicPlace(*callee.object)) {
    const auto place = LowerDynamicPlace(*callee.object);
    const auto name = EmitStringConstant(callee.text, callee.location);
    const auto nullable = EmitTemporary(
        {.opcode = Opcode::LoadBool, .immediate = callee.null_safe ? 1 : 0, .location = location});
    plan.reg = AllocateRegister(location);
    const std::array arguments{place, name.reg, nullable};
    EmitBuiltinCall(Builtin::DynamicPlaceResolveCall, plan.reg, arguments, location);
  } else {
    plan = LowerDynamicMember(callee, Builtin::DynamicResolveCall);
  }
  const auto result = AllocateRegister(location);
  std::optional<std::size_t> null_jump;
  if (callee.null_safe) {
    null_jump = BeginNullSafe(plan.reg, location);
  }
  const auto [arguments, names] = LowerDynamicArguments(expression);
  const std::array values{plan.reg, arguments, names};
  EmitBuiltinCall(Builtin::DynamicMethodCall, result, values, location);
  FinishNullSafe(null_jump, result, location);
  return {.reg = result, .type = model_.expression_types.at(&expression)};
}

Lowerer::LoweredValue Lowerer::LowerDynamicAssignment(const frontend::Expression& expression) {
  const auto& member = *expression.left;
  if (!HasDynamicPlace(*member.object)) {
    const auto receiver = SnapshotBefore(LowerExpression(*member.object), *expression.right);
    const auto name = EmitStringConstant(member.text, member.location);
    const auto value = LowerExpression(*expression.right);
    const auto result = AllocateRegister(expression.location);
    const std::array arguments{receiver.reg, name.reg, value.reg};
    EmitBuiltinCall(Builtin::DynamicMemberSet, result, arguments, expression.location);
    return {.reg = result, .type = model_.expression_types.at(&expression)};
  }
  const auto place = LowerDynamicPlace(member);
  const auto value = LowerExpression(*expression.right);
  const auto result = AllocateRegister(expression.location);
  const std::array values{place, value.reg};
  EmitBuiltinCall(Builtin::DynamicPlaceWrite, result, values, expression.location);
  return {.reg = result, .type = model_.expression_types.at(&expression)};
}

bool Lowerer::HasDynamicPlace(const frontend::Expression& expression) const {
  return expression.kind == frontend::Expression::Kind::Index || IsDynamicMember(expression);
}

RegisterId Lowerer::LowerDynamicPlace(const frontend::Expression& expression) {
  const auto location = expression.location;
  Builtin operation = Builtin::DynamicMemberPlace;
  LoweredValue receiver;
  LoweredValue key;
  if (expression.kind == frontend::Expression::Kind::Index) {
    receiver = SnapshotBefore(LowerExpression(*expression.object), *expression.index);
    key = LowerExpression(*expression.index);
    operation = Builtin::DynamicIndexPlace;
  } else {
    if (HasDynamicPlace(*expression.object)) {
      receiver.reg = LowerDynamicPlace(*expression.object);
      operation = Builtin::DynamicProjectPlace;
    } else {
      receiver = LowerExpression(*expression.object);
    }
    key = EmitStringConstant(expression.text, location);
  }
  const auto result = AllocateRegister(location);
  const std::array arguments{receiver.reg, key.reg};
  EmitBuiltinCall(operation, result, arguments, location);
  return result;
}

Lowerer::LoweredValue Lowerer::LowerDynamicCompoundAssignment(
    const frontend::Expression& expression,
    Opcode operation) {
  auto target = LowerMutationTarget(*expression.left);
  target.value = SnapshotBefore(target.value, *expression.right);
  const auto right = LowerExpression(*expression.right);
  const auto selector = EmitTemporary({
      .opcode = Opcode::LoadInt,
      .immediate = static_cast<std::int64_t>(operation),
      .location = expression.location,
  });
  const auto result = AllocateRegister(expression.location);
  const std::array values{selector, target.value.reg, right.reg};
  EmitBuiltinCall(Builtin::DynamicBinary, result, values, expression.location);
  StoreMutationTarget(target, result, expression.location);
  return {.reg = result, .type = model_.expression_types.at(&expression)};
}

RegisterId Lowerer::LowerFuturePayload(const LoweredValue& value,
                                       const frontend::TypeDescriptor& future,
                                       frontend::SourceLocation location) {
  using Kind = frontend::TypeDescriptor::Kind;
  if (value.type.kind == Kind::Enum) {
    return LowerConversion(value, {.kind = Kind::Dynamic, .name = frontend::kDynamicTypeName},
                           location)
        .reg;
  }
  if (value.type.kind != Kind::Dynamic) {
    return value.reg;
  }
  const auto identity = EmitTemporary({
      .opcode = Opcode::LoadInt,
      .immediate = RegisterRuntimeType(future),
      .location = location,
  });
  const auto result = AllocateRegister(location);
  const std::array arguments{value.reg, identity};
  EmitBuiltinCall(Builtin::CheckFuturePayload, result, arguments, location);
  return result;
}

}  // namespace vela::ir
