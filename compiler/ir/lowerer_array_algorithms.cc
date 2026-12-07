#include "base/array_algorithm.h"
#include "compiler/ir/lowerer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "base/execution_limits.h"
#include "base/native_program_mode.h"
#include "base/source_location.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"

namespace vela::ir {
namespace {

// 通用排序的 8、16、32 元素分段实测中，32 元素减少归并及比较回调开销最多。
constexpr std::int64_t kInsertionSortRun = 32;

std::optional<bool> IntegerOrderCondition(const frontend::Expression& expression,
                                          std::span<const frontend::Parameter> parameters,
                                          int order) {
  using frontend::Expression;
  using frontend::TokenKind;
  if (expression.kind != Expression::Kind::Binary ||
      expression.left->kind != Expression::Kind::Name ||
      expression.right->kind != Expression::Kind::Name) {
    return std::nullopt;
  }
  const auto parameter_index = [&](const std::string& name) -> std::optional<std::size_t> {
    for (std::size_t index = 0; index < parameters.size(); ++index) {
      if (parameters[index].name == name) {
        return index;
      }
    }
    return std::nullopt;
  };
  const auto left = parameter_index(expression.left->text);
  const auto right = parameter_index(expression.right->text);
  if (!left || !right) {
    return std::nullopt;
  }
  const auto directed_order = *left == 0 ? order : -order;
  const auto comparison = *left == *right ? 0 : directed_order;
  switch (expression.operation) {
    case TokenKind::Less:
      return comparison < 0;
    case TokenKind::LessEqual:
      return comparison <= 0;
    case TokenKind::Greater:
      return comparison > 0;
    case TokenKind::GreaterEqual:
      return comparison >= 0;
    case TokenKind::EqualEqual:
      return comparison == 0;
    case TokenKind::BangEqual:
      return comparison != 0;
    default:
      return std::nullopt;
  }
}

std::optional<std::int64_t> IntegerOrderResult(const frontend::Expression& expression,
                                               std::span<const frontend::Parameter> parameters,
                                               int order) {
  using frontend::Expression;
  if (expression.kind == Expression::Kind::IntegerLiteral) {
    return expression.IntegerValue();
  }
  if (expression.kind == Expression::Kind::Unary &&
      expression.operation == frontend::TokenKind::Minus &&
      expression.operand->kind == Expression::Kind::IntegerLiteral) {
    const auto value = expression.operand->IntegerValue();
    if (value && *value != std::numeric_limits<std::int64_t>::min()) {
      return -*value;
    }
  }
  if (expression.kind == Expression::Kind::Conditional) {
    const auto condition = IntegerOrderCondition(*expression.operand, parameters, order);
    if (condition) {
      return IntegerOrderResult(*(*condition ? expression.left : expression.right), parameters,
                                order);
    }
  }
  return std::nullopt;
}

struct IntegerSortOrder final {
  Builtin builtin;
  bool requires_range_check = false;
};

std::optional<IntegerSortOrder> FindIntegerSortOrder(
    const frontend::Expression& expression,
    const frontend::FunctionDescriptor& signature) {
  using Kind = frontend::TypeDescriptor::Kind;
  if (expression.kind != frontend::Expression::Kind::Lambda || signature.parameters.size() != 2 ||
      signature.return_type.kind != Kind::Int ||
      std::ranges::any_of(signature.parameters, [](const auto& parameter) {
        return parameter.type.kind != Kind::Int || parameter.type.nullable;
      })) {
    return std::nullopt;
  }
  const auto& function = *expression.function;
  const auto* statement = function.SingleStatement();
  if (statement == nullptr || statement->kind != frontend::Statement::Kind::Return) {
    return std::nullopt;
  }
  const auto& result = *statement->expression;
  const auto parameters = std::span(function.parameters);
  using frontend::Expression;
  if (result.kind == Expression::Kind::Binary && result.operation == frontend::TokenKind::Minus &&
      result.left->kind == Expression::Kind::Name && result.right->kind == Expression::Kind::Name) {
    const auto& left = result.left->text;
    const auto& right = result.right->text;
    if (left == parameters[0].name && right == parameters[1].name) {
      return IntegerSortOrder{
          .builtin = Builtin::ArraySortIntAscending,
          .requires_range_check = true,
      };
    }
    if (right == parameters[0].name && left == parameters[1].name) {
      return IntegerSortOrder{
          .builtin = Builtin::ArraySortIntDescending,
          .requires_range_check = true,
      };
    }
  }
  // 只解释参数间比较、条件选择和整数常量；三个关系覆盖整个 int64 域，
  // 并非以少量输入采样猜测比较器，也不会省略可观察调用或算术错误。
  const auto less = IntegerOrderResult(result, parameters, -1);
  const auto equal = IntegerOrderResult(result, parameters, 0);
  const auto greater = IntegerOrderResult(result, parameters, 1);
  if (!less || !equal || !greater || *equal != 0) {
    return std::nullopt;
  }
  if (*less < 0 && *greater > 0) {
    return IntegerSortOrder{.builtin = Builtin::ArraySortIntAscending};
  }
  if (*less > 0 && *greater < 0) {
    return IntegerSortOrder{.builtin = Builtin::ArraySortIntDescending};
  }
  return std::nullopt;
}

}  // namespace

std::optional<RegisterId> Lowerer::LowerIntegerSearchNeedle(
    const frontend::Expression& expression,
    const frontend::FunctionDescriptor& signature,
    ArrayAlgorithm algorithm) {
  using frontend::Expression;
  using frontend::TokenKind;
  using Kind = frontend::TypeDescriptor::Kind;
  if (expression.kind != Expression::Kind::Lambda || signature.parameters.size() != 1 ||
      signature.parameters.front().type.kind != Kind::Int ||
      signature.parameters.front().type.nullable) {
    return std::nullopt;
  }
  const auto& function = *expression.function;
  const auto* statement = function.SingleStatement();
  if (statement == nullptr || statement->kind != frontend::Statement::Kind::Return) {
    return std::nullopt;
  }
  const auto& value = *statement->expression;
  auto compare = algorithm == ArrayAlgorithm::Every ? TokenKind::BangEqual : TokenKind::EqualEqual;
  if (algorithm == ArrayAlgorithm::Filter) {
    compare = TokenKind::Less;
  }
  if (value.kind != Expression::Kind::Binary || value.operation != compare) {
    return std::nullopt;
  }
  const auto& left = *value.left;
  const auto* needle = value.right.get();
  const auto& name = function.parameters.front().name;
  const auto is_parameter = [&](const Expression& operand) {
    return operand.kind == Expression::Kind::Name && operand.text == name;
  };
  if (!is_parameter(left)) {
    if (algorithm == ArrayAlgorithm::Filter || !is_parameter(*needle)) {
      return std::nullopt;
    }
    needle = &left;
  }
  if (needle->kind == Expression::Kind::IntegerLiteral ||
      (needle->kind == Expression::Kind::Unary && needle->operation == TokenKind::Minus &&
       needle->operand->kind == Expression::Kind::IntegerLiteral)) {
    return LowerExpression(*needle).reg;
  }
  if (needle->kind != Expression::Kind::Name) {
    return std::nullopt;
  }
  // 只复用按值捕获的整数。cell、响应式读取和全局值需要在回调执行时重新求值。
  const auto& captures = model_.closures.at(model_.lambda_indices.at(&expression)).captures;
  const auto capture = std::ranges::find(captures, needle->text, &frontend::Capture::name);
  if (capture == captures.end() || capture->UsesCell() || capture->type.kind != Kind::Int ||
      capture->type.nullable) {
    return std::nullopt;
  }
  return binding_registers_.at(capture->binding);
}

RegisterId Lowerer::EmitTemporary(Instruction instruction) {
  const auto result = AllocateRegister(instruction.location);
  instruction.dst = result;
  Emit(instruction);
  return result;
}

RegisterId Lowerer::EmitArrayCallback(RegisterId callback,
                                      std::span<const RegisterId> arguments,
                                      const frontend::FunctionDescriptor& signature,
                                      std::span<const frontend::TypeDescriptor> argument_types,
                                      RegisterId guard,
                                      frontend::SourceLocation location) {
  const auto base = AllocateRegisterWindow(arguments.size(), location);
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    auto argument = LoweredValue{
        .reg = arguments[index],
        .type = argument_types[index],
    };
    RecordValueType(argument.reg, argument.type);
    const auto& target = signature.parameters.at(index).type;
    if (argument.type.kind == frontend::TypeDescriptor::Kind::Dynamic ||
        target.kind == frontend::TypeDescriptor::Kind::Dynamic) {
      argument = LowerConversion(argument, target, location);
    }
    const auto slot = base + static_cast<RegisterId>(index);
    Emit({.opcode = Opcode::Move, .dst = slot, .lhs = argument.reg, .location = location});
  }
  const auto result = EmitTemporary({
      .opcode = Opcode::CallIndirect,
      .lhs = base,
      .rhs = callback,
      .index = static_cast<std::uint32_t>(arguments.size()),
      .location = location,
  });
  RecordValueType(result, signature.return_type);
  // 同一个已求值的 receiver/version 调用窗口跨所有迭代复用，避免逐次物化检查参数。
  EmitBuiltinCall(Builtin::ArrayCheckMutation, AllocateRegister(location), guard, location);
  return result;
}

Lowerer::LoweredValue Lowerer::LowerArrayAlgorithm(const frontend::Expression& expression) {
  if (const auto reduced = LowerArrayMapReduction(expression)) {
    return *reduced;
  }
  const auto location = expression.location;
  // 所有输入先保存到帧槽；实参中的赋值不能改变已求值的 receiver 或其他实参。
  const auto slots = std::max<std::size_t>(expression.arguments.size() + 1, 3);
  const auto base = AllocateRegisterWindow(slots, location);
  const auto receiver = LowerExpression(*expression.callee->object);
  Emit({.opcode = Opcode::Move, .dst = base, .lhs = receiver.reg, .location = location});
  return LowerArrayAlgorithmBody(expression, {.reg = base, .type = receiver.type});
}

Lowerer::LoweredValue Lowerer::LowerArrayAlgorithmBody(const frontend::Expression& expression,
                                                       const LoweredValue& receiver) {
  const auto base = receiver.reg;
  const auto& result_type = model_.call_targets.at(&expression).signature.return_type;
  const auto algorithm = model_.array_algorithms.at(&expression);
  const auto location = expression.location;
  const auto& order = model_.argument_order.at(&expression);
  const bool reactive = receiver.type.kind == frontend::TypeDescriptor::Kind::ReactiveList;
  const frontend::FunctionDescriptor* signature = nullptr;
  const frontend::Expression* callback_expression = nullptr;
  for (std::size_t index = 0; index < expression.arguments.size(); ++index) {
    const auto value = LowerExpression(*expression.arguments.at(index).value);
    if (order.at(index) == 0) {
      signature = &model_.function_types.at(value.type.name);
      callback_expression = expression.arguments[index].value.get();
    }
    Emit({
        .opcode = Opcode::Move,
        .dst = base + 1 + order.at(index),
        .lhs = value.reg,
        .location = location,
    });
  }
  if (algorithm == ArrayAlgorithm::Sort && signature == nullptr) {
    const auto result = AllocateRegister(location);
    EmitBuiltinCall(Builtin::ArraySortDefault, result, base, location);
    return {.reg = result, .type = result_type};
  }
  if (reactive && algorithm == ArrayAlgorithm::Sort) {
    EmitBuiltinCall(Builtin::ReactiveListCheckWrite, AllocateRegister(location), base, location);
  }
  const auto& element_type = model_.array_elements.at(receiver.type.name);
  using Comparison = ArrayAlgorithmRegisters::Comparison;
  auto comparison = Comparison::Integer;
  std::size_t callback_arity = 0;
  if (signature != nullptr) {
    callback_arity = signature->parameters.size();
    comparison = signature->return_type.kind == frontend::TypeDescriptor::Kind::Double
                     ? Comparison::Double
                     : Comparison::Integer;
  }
  const auto length = AllocateRegister(location);
  EmitBuiltinCall(Builtin::ArrayLength, length, base, location);
  const auto callback = base + 1;
  const auto guard = AllocateRegisterWindow(2, location);
  Emit({.opcode = Opcode::Move, .dst = guard, .lhs = base, .location = location});
  EmitBuiltinCall(Builtin::ArrayMutation, guard + 1, base, location);
  const ArrayAlgorithmRegisters inputs{
      .array = base,
      .callback = callback,
      .length = length,
      .guard = guard,
      .callback_arity = callback_arity,
      .comparison = comparison,
      .element_type = element_type,
      .signature = signature,
  };
  if (!reactive && native_mode_ == NativeProgramMode::Closed &&
      element_type.kind == frontend::TypeDescriptor::Kind::Int && !element_type.nullable) {
    if (auto specialized = LowerClosedIntegerTraversal(inputs, algorithm, *callback_expression,
                                                       receiver.type, result_type, location)) {
      return *specialized;
    }
  }
  return LowerArrayTraversal(inputs, algorithm, receiver.type, result_type, location, {});
}

std::optional<Lowerer::LoweredValue> Lowerer::LowerClosedIntegerTraversal(
    const ArrayAlgorithmRegisters& inputs,
    ArrayAlgorithm algorithm,
    const frontend::Expression& callback,
    const frontend::TypeDescriptor& receiver,
    const frontend::TypeDescriptor& result_type,
    frontend::SourceLocation location) {
  if (algorithm == ArrayAlgorithm::Sort) {
    if (const auto sort_order = FindIntegerSortOrder(callback, *inputs.signature)) {
      if (!sort_order->requires_range_check) {
        EmitOrderedIntegerSort(inputs, sort_order->builtin, location);
        return LoweredValue{
            .reg = inputs.array,
            .type = result_type,
        };
      }
      if (array_reductions_ == ArrayReductionOptimization::Enabled) {
        return LowerArraySortTraversal(inputs, result_type, location, sort_order->builtin);
      }
    }
  }
  if (array_reductions_ != ArrayReductionOptimization::Enabled) {
    return std::nullopt;
  }
  if (algorithm == ArrayAlgorithm::ForEach) {
    return LowerCapturedIntegerSum(inputs, callback, receiver, result_type, location);
  }
  const auto search = algorithm == ArrayAlgorithm::Find || algorithm == ArrayAlgorithm::FindIndex ||
                      algorithm == ArrayAlgorithm::Some || algorithm == ArrayAlgorithm::Every;
  if (search || algorithm == ArrayAlgorithm::Filter) {
    if (const auto needle = LowerIntegerSearchNeedle(callback, *inputs.signature, algorithm)) {
      return algorithm == ArrayAlgorithm::Filter
                 ? LowerIntegerFilter(inputs, result_type, *needle, location)
                 : LowerIntArraySearch(inputs, algorithm, result_type, *needle, location);
    }
  }
  return std::nullopt;
}

std::size_t Lowerer::BeginArrayPredicate(const ArrayAlgorithmRegisters& inputs,
                                         frontend::SourceLocation location) {
  const auto ready = AllocateRegister(location);
  EmitBuiltinCall(Builtin::ArrayPredicateCanInline, ready, inputs.guard, location);
  const auto observe = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = ready, .location = location});
  return observe;
}

RegisterId Lowerer::EmitObservedArrayPredicate(const ArrayAlgorithmRegisters& inputs,
                                               RegisterId element,
                                               frontend::SourceLocation location) {
  const std::array values{element};
  const std::array types{inputs.element_type};
  return EmitArrayCallback(inputs.callback, values, *inputs.signature, types, inputs.guard,
                           location);
}

Lowerer::LoweredValue Lowerer::LowerIntArraySearch(const ArrayAlgorithmRegisters& inputs,
                                                   ArrayAlgorithm algorithm,
                                                   const frontend::TypeDescriptor& result_type,
                                                   RegisterId key,
                                                   frontend::SourceLocation location) {
  const auto zero = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto limit = EmitTemporary({
      .opcode = Opcode::LoadInt,
      .immediate = static_cast<std::int64_t>(kNativeMaximumUnpolledIterations),
      .location = location,
  });
  const auto begin = EmitTemporary({.opcode = Opcode::Move, .lhs = zero, .location = location});
  const auto result =
      InitializeArrayAlgorithmResult(inputs, algorithm, result_type, std::nullopt, location);
  const auto loop = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto nonempty = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = begin, .rhs = inputs.length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = nonempty, .location = location});
  const auto element = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = inputs.array, .rhs = begin, .location = location});
  RecordValueType(element, inputs.element_type);
  const auto observe = BeginArrayPredicate(inputs, location);
  const auto matched = EmitTemporary({
      .opcode = algorithm == ArrayAlgorithm::Every ? Opcode::NotEqualInt : Opcode::EqualInt,
      .lhs = element,
      .rhs = key,
      .location = location,
  });
  const auto inline_done = current_function_->instructions.size();
  Emit({.opcode = Opcode::Jump, .location = location});
  BindJump(observe);
  const auto observed = EmitObservedArrayPredicate(inputs, element, location);
  Emit({.opcode = Opcode::Move, .dst = matched, .lhs = observed, .location = location});
  BindJump(inline_done);
  const auto first =
      LowerArrayPredicateResult(inputs, algorithm, {.reg = result, .type = result_type},
                                {.element = element, .index = begin, .matched = matched}, location);
  const auto start =
      EmitTemporary({.opcode = Opcode::AddInt, .lhs = begin, .rhs = one, .location = location});
  const auto count_limit =
      EmitTemporary({.opcode = Opcode::AddInt, .lhs = begin, .rhs = limit, .location = location});
  const auto end =
      EmitTemporary({.opcode = Opcode::Move, .lhs = inputs.length, .location = location});
  const auto limited = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = count_limit, .rhs = end, .location = location});
  const auto use_length = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = limited, .location = location});
  Emit({.opcode = Opcode::Move, .dst = end, .lhs = count_limit, .location = location});
  BindJump(use_length);
  const std::array search{inputs.array, key, start, end};
  const auto index = AllocateRegister(location);
  EmitBuiltinCall(Builtin::ArrayFindInt, index, search, location);
  const auto present = EmitTemporary(
      {.opcode = Opcode::GreaterEqualInt, .lhs = index, .rhs = zero, .location = location});
  const auto missing = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = present, .location = location});
  auto value = algorithm == ArrayAlgorithm::Find ? key : index;
  if (algorithm == ArrayAlgorithm::Some || algorithm == ArrayAlgorithm::Every) {
    value = EmitTemporary({
        .opcode = Opcode::LoadBool,
        .immediate = algorithm == ArrayAlgorithm::Some ? 1 : 0,
        .location = location,
    });
  }
  Emit({.opcode = Opcode::Move, .dst = result, .lhs = value, .location = location});
  const auto found = current_function_->instructions.size();
  Emit({.opcode = Opcode::Jump, .location = location});
  BindJump(missing);
  Emit({.opcode = Opcode::Move, .dst = begin, .lhs = end, .location = location});
  Emit({.opcode = Opcode::Jump, .index = loop, .location = location});
  BindJump(found);
  if (first) {
    BindJump(*first);
  }
  BindJump(done);
  return {.reg = result, .type = result_type};
}

Lowerer::LoweredValue Lowerer::LowerIntegerFilter(const ArrayAlgorithmRegisters& inputs,
                                                  const frontend::TypeDescriptor& result_type,
                                                  RegisterId key,
                                                  frontend::SourceLocation location) {
  const auto zero = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto result = InitializeArrayAlgorithmResult(inputs, ArrayAlgorithm::Filter, result_type,
                                                     std::nullopt, location);
  const auto index = EmitTemporary({.opcode = Opcode::Move, .lhs = zero, .location = location});
  const auto loop = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto more = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = index, .rhs = inputs.length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = more, .location = location});
  const auto observe = BeginArrayPredicate(inputs, location);
  const auto next = AllocateRegister(location);
  const std::array arguments{inputs.array, result, key, index};
  EmitBuiltinCall(Builtin::ArrayFilterIntLess, next, arguments, location);
  Emit({.opcode = Opcode::Move, .dst = index, .lhs = next, .location = location});
  Emit({.opcode = Opcode::Jump, .index = loop, .location = location});
  BindJump(observe);
  // 批量路径不读取单个元素；观察路径仍在真实回调前读取并保留当前值。
  const auto element = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = inputs.array, .rhs = index, .location = location});
  RecordValueType(element, inputs.element_type);
  const auto matched = EmitObservedArrayPredicate(inputs, element, location);
  LowerArrayPredicateResult(inputs, ArrayAlgorithm::Filter, {.reg = result, .type = result_type},
                            {.element = element, .index = index, .matched = matched}, location);
  Emit({.opcode = Opcode::AddInt, .dst = index, .lhs = index, .rhs = one, .location = location});
  Emit({.opcode = Opcode::Jump, .index = loop, .location = location});
  BindJump(done);
  return {.reg = result, .type = result_type};
}

void Lowerer::EmitOrderedIntegerSort(const ArrayAlgorithmRegisters& inputs,
                                     Builtin order,
                                     frontend::SourceLocation location) {
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto compares = EmitTemporary(
      {.opcode = Opcode::GreaterInt, .lhs = inputs.length, .rhs = one, .location = location});
  const auto trivial = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = compares, .location = location});
  // 非平凡输入先沿原比较器入口检查逻辑深度、控制请求及 receiver 的修改版本。
  const auto zero = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto first = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = inputs.array, .rhs = one, .location = location});
  const auto previous = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = inputs.array, .rhs = zero, .location = location});
  const std::array values{first, previous};
  const std::array types{inputs.element_type, inputs.element_type};
  EmitArrayCallback(inputs.callback, values, *inputs.signature, types, inputs.guard, location);
  BindJump(trivial);
  EmitBuiltinCall(order, inputs.array, inputs.array, location);
}

Lowerer::LoweredValue Lowerer::LowerArraySortTraversal(const ArrayAlgorithmRegisters& inputs,
                                                       const frontend::TypeDescriptor& result_type,
                                                       frontend::SourceLocation location,
                                                       std::optional<Builtin> difference_order) {
  const bool reactive = result_type.kind == frontend::TypeDescriptor::Kind::ReactiveList;
  const auto work_type = reactive ? frontend::MakeArrayType(inputs.element_type) : result_type;
  const auto base = inputs.array;
  const auto length = inputs.length;
  const auto arguments = AllocateRegisterWindow(3, location);
  Emit({.opcode = Opcode::Move, .dst = arguments, .lhs = base, .location = location});
  Emit({.opcode = Opcode::LoadInt, .dst = arguments + 1, .location = location});
  Emit({.opcode = Opcode::Move, .dst = arguments + 2, .lhs = length, .location = location});
  const auto work = AllocateRegister(location);
  EmitBuiltinCall(Builtin::ArraySlice, work, arguments, location);
  RecordValueType(work, work_type);
  auto sorting = inputs;
  sorting.array = work;
  std::optional<std::size_t> sorted;
  if (difference_order) {
    // 值域证明只依赖私有快照，比较器入口即使交付宿主请求也不会使这个证明失效。
    const auto fits = AllocateRegister(location);
    EmitBuiltinCall(Builtin::ArrayIntegerDifferencesFit, fits, work, location);
    const auto checked = current_function_->instructions.size();
    Emit({.opcode = Opcode::JumpIfFalse, .lhs = fits, .location = location});
    EmitOrderedIntegerSort(sorting, *difference_order, location);
    sorted = current_function_->instructions.size();
    Emit({.opcode = Opcode::Jump, .location = location});
    BindJump(checked);
  }
  const auto scratch = EmitTemporary({
      .opcode = Opcode::NewDynamicArray,
      .lhs = length,
      .index = RegisterArrayType(work_type),
      .location = location,
  });
  RecordValueType(scratch, work_type);
  LowerArraySort(sorting, scratch, location);
  if (sorted) {
    BindJump(*sorted);
  }
  if (reactive) {
    const std::array commit{base, work};
    const auto result = AllocateRegister(location);
    EmitBuiltinCall(Builtin::ReactiveListCommitReorder, result, commit, location);
    return {.reg = result, .type = result_type};
  }
  // 比较器读取快照；全部比较成功后才写回原数组。
  const auto index = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto write = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto more =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = index, .rhs = length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = more, .location = location});
  const auto value =
      EmitTemporary({.opcode = Opcode::GetIndex, .lhs = work, .rhs = index, .location = location});
  RecordValueType(value, inputs.element_type);
  Emit({
      .opcode = Opcode::SetIndex,
      .dst = base,
      .lhs = index,
      .rhs = value,
      .location = location,
  });
  Emit({.opcode = Opcode::AddInt, .dst = index, .lhs = index, .rhs = one, .location = location});
  Emit({.opcode = Opcode::Jump, .index = write, .location = location});
  BindJump(done);
  return {
      .reg = base,
      .type = result_type,
  };
}

RegisterId Lowerer::EmitPlanValidation(const ArrayAlgorithmRegisters& inputs,
                                       RegisterId value,
                                       std::optional<frontend::TypeDescriptor> type,
                                       frontend::SourceLocation location) {
  if (!inputs.validation_plan) {
    return value;
  }
  const std::array arguments{*inputs.validation_plan, value};
  const auto result = AllocateRegister(location);
  if (type) {
    RecordValueType(result, *type);
  }
  EmitBuiltinCall(Builtin::DynamicArrayValidate, result, arguments, location);
  return result;
}

RegisterId Lowerer::CheckArrayCallbackResult(RegisterId value,
                                             const ArrayAlgorithmRegisters& inputs,
                                             ArrayAlgorithm algorithm,
                                             const frontend::TypeDescriptor& result_type,
                                             frontend::SourceLocation location) {
  const auto& callback_result = inputs.signature->return_type;
  const auto expected_result = algorithm == ArrayAlgorithm::Reduce
                                   ? result_type
                                   : frontend::TypeDescriptor{
                                         .kind = frontend::TypeDescriptor::Kind::Bool,
                                         .name = frontend::kBoolTypeName,
                                     };
  value =
      EmitPlanValidation(inputs, value,
                         algorithm == ArrayAlgorithm::Map || algorithm == ArrayAlgorithm::ForEach
                             ? std::nullopt
                             : std::optional(expected_result),
                         location);
  if (!inputs.validation_plan && callback_result.kind == frontend::TypeDescriptor::Kind::Dynamic &&
      algorithm != ArrayAlgorithm::Map && algorithm != ArrayAlgorithm::ForEach) {
    value = LowerConversion({.reg = value, .type = callback_result}, expected_result, location).reg;
  }
  if (algorithm == ArrayAlgorithm::Reduce &&
      expected_result.kind == frontend::TypeDescriptor::Kind::Dynamic &&
      callback_result.kind == frontend::TypeDescriptor::Kind::Enum) {
    value = LowerConversion({.reg = value, .type = callback_result}, expected_result, location).reg;
  }
  return value;
}

RegisterId Lowerer::InitializeArrayAlgorithmResult(const ArrayAlgorithmRegisters& inputs,
                                                   ArrayAlgorithm algorithm,
                                                   const frontend::TypeDescriptor& result_type,
                                                   std::optional<RegisterId> output,
                                                   frontend::SourceLocation location) {
  using Algorithm = ArrayAlgorithm;
  const auto base = inputs.array;
  const auto length = inputs.length;
  Instruction initial{.opcode = Opcode::LoadNull, .location = location};
  if (algorithm == Algorithm::Reduce) {
    initial.opcode = Opcode::Move;
    initial.lhs = base + 2;
  } else if (algorithm == Algorithm::Map || algorithm == Algorithm::Filter) {
    if (output) {
      initial.opcode = Opcode::Move;
      initial.lhs = *output;
    } else {
      initial.opcode = Opcode::NewDynamicArray;
      if (algorithm == Algorithm::Filter) {
        initial.opcode = Opcode::NewReservedArray;
      } else if (native_mode_ == NativeProgramMode::Closed &&
                 array_reductions_ == ArrayReductionOptimization::Enabled) {
        // 结果对 mapper 不可见，成功返回前必定顺序写满每个元素。
        initial.opcode = Opcode::NewMapResultArray;
      }
      initial.lhs = length;
      initial.index = RegisterArrayType(result_type);
    }
  } else if (algorithm == Algorithm::FindIndex) {
    initial.opcode = Opcode::LoadInt;
    initial.immediate = -1;
  } else if (algorithm == Algorithm::Some || algorithm == Algorithm::Every) {
    initial.opcode = Opcode::LoadBool;
    initial.immediate = algorithm == Algorithm::Every ? 1 : 0;
  }
  const auto result = EmitTemporary(initial);
  RecordValueType(result, result_type);
  if (algorithm == Algorithm::Filter && output) {
    const std::array reserve{result, length};
    EmitBuiltinCall(Builtin::ArrayReserve, AllocateRegister(location), reserve, location);
  }
  return result;
}

void Lowerer::EmitArrayFilterValue(const ArrayAlgorithmRegisters& inputs,
                                   const LoweredValue& result,
                                   RegisterId element,
                                   frontend::SourceLocation location) {
  const auto plan = inputs.validation_plan;
  if (plan) {
    const std::array append{*plan, element};
    EmitBuiltinCall(Builtin::DynamicArrayAppend, AllocateRegister(location), append, location);
    return;
  }
  const auto& output_element = model_.array_elements.at(result.type.name);
  const auto selected =
      LowerConversion({.reg = element, .type = inputs.element_type}, output_element, location);
  const std::array append{result.reg, selected.reg};
  EmitBuiltinCall(Builtin::ArrayPush, AllocateRegister(location), append, location);
}

std::optional<std::size_t> Lowerer::LowerArrayPredicateResult(const ArrayAlgorithmRegisters& inputs,
                                                              ArrayAlgorithm algorithm,
                                                              const LoweredValue& result,
                                                              const ArrayPredicateRegisters& values,
                                                              frontend::SourceLocation location) {
  const auto element = values.element;
  const auto index = values.index;
  const auto matched = values.matched;
  const auto skip_condition =
      algorithm == ArrayAlgorithm::Every
          ? EmitTemporary({.opcode = Opcode::NotBool, .lhs = matched, .location = location})
          : matched;
  const auto skip = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = skip_condition, .location = location});
  std::optional<std::size_t> short_exit;
  if (algorithm == ArrayAlgorithm::Filter) {
    EmitArrayFilterValue(inputs, result, element, location);
  } else {
    auto selected = matched;
    if (algorithm == ArrayAlgorithm::FindIndex) {
      selected = index;
    } else if (algorithm == ArrayAlgorithm::Find) {
      selected = element;
      if (inputs.element_type.name != result.type.name &&
          inputs.element_type.kind == frontend::TypeDescriptor::Kind::Dynamic) {
        selected =
            LowerConversion({.reg = element, .type = inputs.element_type}, result.type, location)
                .reg;
      }
    }
    Emit({.opcode = Opcode::Move, .dst = result.reg, .lhs = selected, .location = location});
    short_exit = current_function_->instructions.size();
    Emit({.opcode = Opcode::Jump, .location = location});
  }
  BindJump(skip);
  return short_exit;
}

Lowerer::LoweredValue Lowerer::LowerArrayTraversal(const ArrayAlgorithmRegisters& inputs,
                                                   ArrayAlgorithm algorithm,
                                                   const frontend::TypeDescriptor& receiver_type,
                                                   const frontend::TypeDescriptor& result_type,
                                                   frontend::SourceLocation location,
                                                   ArrayTraversalState state) {
  using Algorithm = ArrayAlgorithm;
  const auto base = inputs.array;
  const auto callback = inputs.callback;
  const auto length = inputs.length;
  const auto guard = inputs.guard;
  const auto callback_arity = inputs.callback_arity;
  const auto* signature = inputs.signature;
  if (algorithm == Algorithm::Sort) {
    return LowerArraySortTraversal(inputs, result_type, location);
  }
  const auto first =
      state.start ? *state.start : EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto index = EmitTemporary({.opcode = Opcode::Move, .lhs = first, .location = location});
  const auto result =
      InitializeArrayAlgorithmResult(inputs, algorithm, result_type, state.output, location);
  const auto loop = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto condition =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = index, .rhs = length, .location = location});
  const auto exit = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = condition, .location = location});
  const auto element =
      EmitTemporary({.opcode = Opcode::GetIndex, .lhs = base, .rhs = index, .location = location});
  RecordValueType(element, inputs.element_type);
  auto arguments = algorithm == Algorithm::Reduce ? std::vector{result, element, index, base}
                                                  : std::vector{element, index, base};
  arguments.resize(callback_arity);
  const auto& element_type = inputs.element_type;
  const frontend::TypeDescriptor integer{
      .kind = frontend::TypeDescriptor::Kind::Int,
      .name = frontend::kIntTypeName,
  };
  auto argument_types = algorithm == Algorithm::Reduce
                            ? std::vector{result_type, element_type, integer, receiver_type}
                            : std::vector{element_type, integer, receiver_type};
  auto value = EmitArrayCallback(callback, arguments, *signature, argument_types, guard, location);
  value = CheckArrayCallbackResult(value, inputs, algorithm, result_type, location);
  std::optional<std::size_t> short_exit;
  if (algorithm == Algorithm::Reduce) {
    Emit({.opcode = Opcode::Move, .dst = result, .lhs = value, .location = location});
  } else if (algorithm == Algorithm::Map) {
    const LoweredValue output{.reg = result, .type = result_type};
    EmitIndexWrite(output, index, value, location);
  } else if (algorithm != Algorithm::ForEach) {
    short_exit =
        LowerArrayPredicateResult(inputs, algorithm, {.reg = result, .type = result_type},
                                  {.element = element, .index = index, .matched = value}, location);
  }
  Emit({.opcode = Opcode::AddInt, .dst = index, .lhs = index, .rhs = one, .location = location});
  Emit({.opcode = Opcode::Jump, .index = loop, .location = location});
  const auto end = static_cast<std::uint32_t>(current_function_->instructions.size());
  current_function_->instructions.at(exit).index = end;
  if (short_exit) {
    current_function_->instructions.at(*short_exit).index = end;
  }
  return {.reg = result, .type = result_type};
}

RegisterId Lowerer::EmitArrayLess(const ArrayAlgorithmRegisters& inputs,
                                  std::pair<RegisterId, RegisterId> indices,
                                  frontend::SourceLocation location) {
  const auto [left, right] = indices;
  const auto left_value = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = inputs.array, .rhs = left, .location = location});
  const auto right_value = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = inputs.array, .rhs = right, .location = location});
  const auto& element_type = inputs.element_type;
  RecordValueType(left_value, element_type);
  RecordValueType(right_value, element_type);
  return EmitArrayValueLess(inputs, {left_value, right_value}, location);
}

RegisterId Lowerer::EmitArrayValueLess(const ArrayAlgorithmRegisters& inputs,
                                       std::pair<RegisterId, RegisterId> operands,
                                       frontend::SourceLocation location) {
  const auto values = std::array{operands.first, operands.second};
  const auto& element_type = inputs.element_type;
  const std::array types{element_type, element_type};
  auto comparison =
      EmitArrayCallback(inputs.callback, std::span(values).first(inputs.callback_arity),
                        *inputs.signature, types, inputs.guard, location);
  comparison = EmitPlanValidation(inputs, comparison,
                                  frontend::TypeDescriptor{
                                      .kind = frontend::TypeDescriptor::Kind::Int,
                                      .name = frontend::kIntTypeName,
                                  },
                                  location);
  using Comparison = ArrayAlgorithmRegisters::Comparison;
  const bool floating = inputs.comparison == Comparison::Double;
  const auto zero = floating ? EmitDoubleConstant(0, location).reg
                             : EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto less = EmitTemporary({
      .opcode = floating ? Opcode::LessDouble : Opcode::LessInt,
      .lhs = comparison,
      .rhs = zero,
      .location = location,
  });
  return less;
}

RegisterId Lowerer::EmitArrayRunEnd(const ArrayAlgorithmRegisters& inputs,
                                    std::pair<RegisterId, RegisterId> run,
                                    frontend::SourceLocation location) {
  const auto [begin, width] = run;
  const auto length = inputs.length;
  const auto end =
      EmitTemporary({.opcode = Opcode::AddInt, .lhs = begin, .rhs = width, .location = location});
  const auto exceeds = EmitTemporary(
      {.opcode = Opcode::GreaterInt, .lhs = end, .rhs = length, .location = location});
  const auto bounded = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = exceeds, .location = location});
  Emit({.opcode = Opcode::Move, .dst = end, .lhs = length, .location = location});
  BindJump(bounded);
  return end;
}

void Lowerer::LowerArrayInsertionSort(const ArrayAlgorithmRegisters& inputs,
                                      frontend::SourceLocation location) {
  const auto array = inputs.array;
  const auto length = inputs.length;
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto run = EmitTemporary(
      {.opcode = Opcode::LoadInt, .immediate = kInsertionSortRun, .location = location});
  const auto begin = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto block = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto more =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = begin, .rhs = length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = more, .location = location});
  const auto end = EmitArrayRunEnd(inputs, {begin, run}, location);
  const auto index =
      EmitTemporary({.opcode = Opcode::AddInt, .lhs = begin, .rhs = one, .location = location});
  const auto inserting = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto remaining =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = index, .rhs = end, .location = location});
  const auto inserted = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = remaining, .location = location});
  const auto value =
      EmitTemporary({.opcode = Opcode::GetIndex, .lhs = array, .rhs = index, .location = location});
  RecordValueType(value, inputs.element_type);
  const auto cursor = EmitTemporary({.opcode = Opcode::Move, .lhs = index, .location = location});
  const auto shifting = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto has_previous = EmitTemporary(
      {.opcode = Opcode::GreaterInt, .lhs = cursor, .rhs = begin, .location = location});
  const auto placed = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = has_previous, .location = location});
  const auto previous =
      EmitTemporary({.opcode = Opcode::SubInt, .lhs = cursor, .rhs = one, .location = location});
  const auto before = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = array, .rhs = previous, .location = location});
  RecordValueType(before, inputs.element_type);
  const auto less = EmitArrayValueLess(inputs, {value, before}, location);
  const auto ordered = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = less, .location = location});
  Emit({
      .opcode = Opcode::SetIndex,
      .dst = array,
      .lhs = cursor,
      .rhs = before,
      .location = location,
  });
  Emit({.opcode = Opcode::Move, .dst = cursor, .lhs = previous, .location = location});
  Emit({.opcode = Opcode::Jump, .index = shifting, .location = location});
  BindJump(placed);
  BindJump(ordered);
  // 严格小于才移动已有元素；相等和 NaN 保留快照中已有元素的先后顺序。
  Emit({
      .opcode = Opcode::SetIndex,
      .dst = array,
      .lhs = cursor,
      .rhs = value,
      .location = location,
  });
  Emit({.opcode = Opcode::AddInt, .dst = index, .lhs = index, .rhs = one, .location = location});
  Emit({.opcode = Opcode::Jump, .index = inserting, .location = location});
  BindJump(inserted);
  Emit({.opcode = Opcode::Move, .dst = begin, .lhs = end, .location = location});
  Emit({.opcode = Opcode::Jump, .index = block, .location = location});
  BindJump(done);
}

void Lowerer::LowerArrayMergePass(RegisterId output,
                                  const ArrayAlgorithmRegisters& inputs,
                                  RegisterId width,
                                  frontend::SourceLocation location) {
  const auto length = inputs.length;
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto begin = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto pair = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto more =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = begin, .rhs = length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = more, .location = location});
  const auto middle = EmitArrayRunEnd(inputs, {begin, width}, location);
  const auto end = EmitArrayRunEnd(inputs, {middle, width}, location);
  const auto left = EmitTemporary({.opcode = Opcode::Move, .lhs = begin, .location = location});
  const auto right = EmitTemporary({.opcode = Opcode::Move, .lhs = middle, .location = location});
  const auto destination =
      EmitTemporary({.opcode = Opcode::Move, .lhs = begin, .location = location});
  const auto merge = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto remaining = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = destination, .rhs = end, .location = location});
  const auto merged = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = remaining, .location = location});
  const auto has_left =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = left, .rhs = middle, .location = location});
  const auto exhausted_left = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = has_left, .location = location});
  const auto has_right =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = right, .rhs = end, .location = location});
  const auto exhausted_right = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = has_right, .location = location});
  // 右值严格小于左值时才取右侧；相等或 NaN 都先取左侧，天然保持稳定性。
  const auto right_first = EmitArrayLess(inputs, {right, left}, location);
  const auto ordered_left = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = right_first, .location = location});
  BindJump(exhausted_left);
  const auto value = EmitTemporary(
      {.opcode = Opcode::GetIndex, .lhs = inputs.array, .rhs = right, .location = location});
  RecordValueType(value, inputs.element_type);
  Emit({.opcode = Opcode::AddInt, .dst = right, .lhs = right, .rhs = one, .location = location});
  const auto selected_right = current_function_->instructions.size();
  Emit({.opcode = Opcode::Jump, .location = location});
  const auto take_left = static_cast<std::uint32_t>(current_function_->instructions.size());
  current_function_->instructions.at(exhausted_right).index = take_left;
  current_function_->instructions.at(ordered_left).index = take_left;
  Emit({
      .opcode = Opcode::GetIndex,
      .dst = value,
      .lhs = inputs.array,
      .rhs = left,
      .location = location,
  });
  Emit({.opcode = Opcode::AddInt, .dst = left, .lhs = left, .rhs = one, .location = location});
  BindJump(selected_right);
  Emit({
      .opcode = Opcode::SetIndex,
      .dst = output,
      .lhs = destination,
      .rhs = value,
      .location = location,
  });
  Emit({
      .opcode = Opcode::AddInt,
      .dst = destination,
      .lhs = destination,
      .rhs = one,
      .location = location,
  });
  Emit({.opcode = Opcode::Jump, .index = merge, .location = location});
  BindJump(merged);
  Emit({.opcode = Opcode::Move, .dst = begin, .lhs = end, .location = location});
  Emit({.opcode = Opcode::Jump, .index = pair, .location = location});
  BindJump(done);
}

void Lowerer::LowerArraySort(const ArrayAlgorithmRegisters& inputs,
                             RegisterId scratch,
                             frontend::SourceLocation location) {
  const auto array = inputs.array;
  LowerArrayInsertionSort(inputs, location);
  const auto width = EmitTemporary(
      {.opcode = Opcode::LoadInt, .immediate = kInsertionSortRun, .location = location});
  const auto loop = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto more = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = width, .rhs = inputs.length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = more, .location = location});
  LowerArrayMergePass(scratch, inputs, width, location);
  const auto previous = EmitTemporary({.opcode = Opcode::Move, .lhs = array, .location = location});
  Emit({.opcode = Opcode::Move, .dst = array, .lhs = scratch, .location = location});
  Emit({.opcode = Opcode::Move, .dst = scratch, .lhs = previous, .location = location});
  // 数组长度最多 uint32；最后一轮的加倍仍在 int64 范围内。
  Emit({.opcode = Opcode::AddInt, .dst = width, .lhs = width, .rhs = width, .location = location});
  Emit({.opcode = Opcode::Jump, .index = loop, .location = location});
  BindJump(done);
}

}  // namespace vela::ir
