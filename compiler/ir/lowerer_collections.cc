#include "compiler/ir/lowerer.h"

#include <absl/container/flat_hash_set.h>
#include <cstddef>
#include <cstdint>
#include <string>

#include "base/builtin.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"

namespace vela::ir {
namespace {

std::size_t ScalarMapLiteralSize(const frontend::Expression& expression) {
  using Kind = frontend::Expression::Kind;
  absl::flat_hash_set<frontend::ConstantValue> keys;
  for (const auto& entry : expression.entries) {
    const auto value_kind = entry.value->kind;
    if (value_kind != Kind::IntegerLiteral && value_kind != Kind::DoubleLiteral &&
        value_kind != Kind::BooleanLiteral && value_kind != Kind::NullLiteral) {
      return 0;
    }
    const auto& key = *entry.key;
    if (key.kind == Kind::IntegerLiteral) {
      const auto integer = key.IntegerValue();
      if (!integer) {
        return 0;
      }
      keys.emplace(*integer);
    } else if (key.kind == Kind::DoubleLiteral) {
      keys.emplace(key.double_value);
    } else if (key.kind == Kind::BooleanLiteral) {
      keys.emplace(key.boolean_value);
    } else {
      return 0;
    }
  }
  return keys.size();
}

}  // namespace

std::uint32_t Lowerer::RegisterCollectionType(frontend::TypeDescriptor type) {
  if (type.nullable) {
    type = model_.types.at(frontend::NonNullableTypeName(type));
  }
  if (const auto found = collection_type_ids_.find(type.name);
      found != collection_type_ids_.end()) {
    return found->second;
  }
  const auto index = static_cast<std::uint32_t>(program_.collection_types.size());
  collection_type_ids_.emplace(type.name, index);
  program_.collection_types.push_back(type);
  for (const auto& argument : model_.generic_arguments.at(type.name)) {
    const auto array_name = argument.kind == frontend::TypeDescriptor::Kind::Function
                                ? "(" + std::string(argument.name) + ")[]"
                                : std::string(argument.name) + "[]";
    static_cast<void>(RegisterArrayType(model_.types.at(array_name)));
  }
  return index;
}

Lowerer::LoweredValue Lowerer::LowerCollectionConstruction(const frontend::Expression& expression) {
  const auto& type = model_.expression_types.at(&expression);
  const auto layout = RegisterCollectionType(type);
  const auto result = AllocateRegister(expression.location);
  Emit({
      .opcode = Opcode::NewCollection,
      .dst = result,
      .index = layout,
      .location = expression.location,
  });
  return {.reg = result, .type = type};
}

Lowerer::LoweredValue Lowerer::LowerMapLiteral(const frontend::Expression& expression) {
  const auto map = LowerCollectionConstruction(expression);
  const auto& key_type = model_.generic_arguments.at(map.type.name).front();
  using Kind = frontend::TypeDescriptor::Kind;
  if (key_type.kind == Kind::Int || key_type.kind == Kind::Dynamic) {
    // 只提前预留全为标量常量的字面量；动态键的整数和浮点数保留不同标签。
    current_function_->instructions.back().immediate =
        static_cast<std::int64_t>(ScalarMapLiteralSize(expression));
  }
  for (const auto& entry : expression.entries) {
    const auto location = entry.key->location;
    const auto base = AllocateRegisterWindow(BuiltinArity(Builtin::MapSet), location);
    Emit({.opcode = Opcode::Move, .dst = base, .lhs = map.reg, .location = location});
    const auto key = LowerExpression(*entry.key);
    // 在值表达式执行前保存已转换的键，防止赋值、调用或 await 改变键的来源。
    Emit({.opcode = Opcode::Move, .dst = base + 1, .lhs = key.reg, .location = location});
    const auto value = LowerExpression(*entry.value);
    Emit({
        .opcode = Opcode::Move,
        .dst = base + 2,
        .lhs = value.reg,
        .location = entry.value->location,
    });
    const auto result = AllocateRegister(location);
    RecordValueType(
        result, {.kind = frontend::TypeDescriptor::Kind::Void, .name = frontend::kVoidTypeName});
    EmitBuiltinCall(Builtin::MapSet, result, base, location);
  }
  return map;
}

}  // namespace vela::ir
