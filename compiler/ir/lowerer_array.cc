#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>
#include "base/builtin.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/lowerer.h"

namespace vela::ir {

Builtin Lowerer::PrepareArrayMutation(Builtin builtin,
                                      RegisterId base,
                                      std::int64_t delete_count,
                                      frontend::SourceLocation location) {
  if (builtin == Builtin::ArraySplice) {
    Emit({.opcode = Opcode::LoadInt, .dst = base + 1, .location = location});
    Emit({
        .opcode = Opcode::LoadInt,
        .dst = base + 2,
        .immediate = delete_count,
        .location = location,
    });
  }
  if (builtin == Builtin::ReactiveListPush) {
    return Builtin::ReactiveListPushMany;
  }
  return builtin == Builtin::ArrayPush ? Builtin::ArrayPushMany : builtin;
}

Lowerer::LoweredValue Lowerer::LowerArrayMutation(const frontend::Expression& expression) {
  const auto& result_type = model_.expression_types.at(&expression);
  auto builtin = model_.builtin_calls.at(&expression);
  const auto location = expression.location;
  const bool splice = builtin == Builtin::ArraySplice;
  const auto base = AllocateRegisterWindow(BuiltinArity(builtin), location);
  const auto receiver = LowerExpression(*expression.callee->object);
  const bool reactive = receiver.type.kind == frontend::TypeDescriptor::Kind::ReactiveList;
  Emit({.opcode = Opcode::Move, .dst = base, .lhs = receiver.reg, .location = location});
  if (!splice && expression.arguments.empty()) {
    if (reactive) {
      EmitBuiltinCall(Builtin::ReactiveListCheckWrite, AllocateRegister(location), base, location);
    }
    const auto result = AllocateRegister(location);
    EmitBuiltinCall(Builtin::ArrayLength, result, base, location);
    return {.reg = result, .type = result_type};
  }
  builtin = PrepareArrayMutation(
      builtin, base, expression.arguments.empty() ? 0 : std::numeric_limits<std::int64_t>::max(),
      location);
  const auto& order = model_.argument_order.at(&expression);
  std::vector<RegisterId> items;
  for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
    const auto value = LowerExpression(*expression.arguments.at(index).value);
    if (splice && order.at(index) < 2) {
      Emit({
          .opcode = Opcode::Move,
          .dst = base + 1 + order.at(index),
          .lhs = value.reg,
          .location = location,
      });
    } else {
      items.push_back(
          EmitTemporary({.opcode = Opcode::Move, .lhs = value.reg, .location = location}));
    }
  }
  const auto packed = base + (splice ? 3 : 1);
  Emit({
      .opcode = Opcode::NewArray,
      .dst = packed,
      .immediate = static_cast<std::int64_t>(items.size()),
      .index = RegisterArrayType(reactive
                                    ? frontend::MakeArrayType(model_.array_elements.at(receiver.type.name))
                                    : receiver.type),
      .location = location,
  });
  for (std::size_t index = 0; index < items.size(); ++index) {
    const auto position = EmitTemporary({
        .opcode = Opcode::LoadInt,
        .immediate = static_cast<std::int64_t>(index),
        .location = location,
    });
    Emit({
        .opcode = Opcode::SetIndex,
        .dst = packed,
        .lhs = position,
        .rhs = items.at(index),
        .location = location,
    });
  }
  const auto result = AllocateRegister(location);
  EmitBuiltinCall(builtin, result, base, location);
  return {.reg = result, .type = result_type};
}

std::uint32_t Lowerer::RegisterArrayType(const frontend::TypeDescriptor& type) {
  if (type.nullable) {
    return RegisterArrayType(model_.types.at(frontend::NonNullableTypeName(type)));
  }
  const auto found = array_type_ids_.find(type.name);
  if (found != array_type_ids_.end()) {
    return found->second;
  }
  const auto& element = model_.array_elements.at(type.name);
  if (element.kind == frontend::TypeDescriptor::Kind::Enum) {
    static_cast<void>(RegisterEnumType(element));
  }
  if (element.kind == frontend::TypeDescriptor::Kind::Set ||
      element.kind == frontend::TypeDescriptor::Kind::Map) {
    static_cast<void>(RegisterCollectionType(element));
  }
  if (element.kind == frontend::TypeDescriptor::Kind::Array ||
      element.kind == frontend::TypeDescriptor::Kind::ReactiveList) {
    static_cast<void>(RegisterArrayType(element));
  }
  const auto index = static_cast<std::uint32_t>(program_.array_types.size());
  program_.array_types.push_back(type);
  array_type_ids_.emplace(type.name, index);
  return index;
}

Lowerer::LoweredValue Lowerer::LowerArrayLiteral(const frontend::Expression& expression) {
  const auto& type = model_.expression_types.at(&expression);
  const RegisterId array = AllocateRegister(expression.location);
  Emit({
      .opcode = Opcode::NewArray,
      .dst = array,
      .immediate = static_cast<std::int64_t>(expression.elements.size()),
      .index = RegisterArrayType(type),
      .location = expression.location,
  });
  for (std::size_t index = 0; index < expression.elements.size(); ++index) {
    const LoweredValue element = LowerExpression(*expression.elements.at(index));
    const RegisterId index_reg = AllocateRegister(expression.location);
    Emit({
        .opcode = Opcode::LoadInt,
        .dst = index_reg,
        .immediate = static_cast<std::int64_t>(index),
        .location = expression.location,
    });
    if (type.kind == frontend::TypeDescriptor::Kind::ReactiveList) {
      const std::array arguments{array, index_reg, element.reg};
      EmitBuiltinCall(Builtin::ReactiveListInitialize, AllocateRegister(expression.location),
                      arguments, expression.location);
      continue;
    }
    Emit({
        .opcode = Opcode::SetIndex,
        .dst = array,
        .lhs = index_reg,
        .rhs = element.reg,
        .location = expression.location,
    });
  }
  return {.reg = array, .type = type};
}

Lowerer::LoweredValue Lowerer::LowerIndex(const frontend::Expression& expression) {
  const auto& result_type = model_.expression_types.at(&expression);
  const LoweredValue array = LowerExpression(*expression.object);
  const RegisterId result = AllocateRegister(expression.location);
  if (expression.null_safe) {
    const auto null_jump = BeginNullSafe(array.reg, expression.location);
    const LoweredValue index = LowerExpression(*expression.index);
    EmitIndexRead(result, array, index.reg, expression.location);
    FinishNullSafe(null_jump, result, expression.location);
    return {.reg = result, .type = result_type};
  }
  const LoweredValue stable_array = SnapshotBefore(array, *expression.index);
  const LoweredValue index = LowerExpression(*expression.index);
  EmitIndexRead(result, stable_array, index.reg, expression.location);
  return {
      .reg = result,
      .type = result_type,
  };
}

}  // namespace vela::ir
