#include "compiler/ir/lowerer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "base/array_algorithm.h"
#include "base/builtin.h"
#include "base/execution_limits.h"
#include "base/source_location.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"

namespace vela::ir {
namespace {

bool IsDoubleConstant(const frontend::Expression& expression) {
  using frontend::Expression;
  using frontend::TokenKind;
  return expression.kind == Expression::Kind::DoubleLiteral ||
         (expression.kind == Expression::Kind::Unary &&
          (expression.operation == TokenKind::Plus || expression.operation == TokenKind::Minus) &&
          expression.operand->kind == Expression::Kind::DoubleLiteral);
}

std::optional<frontend::TokenKind> ScalarReductionOperator(
    const frontend::Expression& expression,
    const frontend::FunctionDescriptor& signature,
    frontend::TypeDescriptor::Kind kind) {
  using frontend::Expression;
  if (expression.kind != Expression::Kind::Lambda || signature.parameters.size() != 2 ||
      signature.return_type.kind != kind || signature.return_type.nullable) {
    return std::nullopt;
  }
  for (const auto& parameter : signature.parameters) {
    if (parameter.type.kind != kind || parameter.type.nullable) {
      return std::nullopt;
    }
  }
  const auto& function = *expression.function;
  const auto* statement = function.SingleStatement();
  if (statement == nullptr || statement->kind != frontend::Statement::Kind::Return) {
    return std::nullopt;
  }
  const auto& value = *statement->expression;
  if (value.kind != Expression::Kind::Binary || value.left->kind != Expression::Kind::Name ||
      value.right->kind != Expression::Kind::Name ||
      value.left->text != function.parameters[0].name ||
      value.right->text != function.parameters[1].name) {
    return std::nullopt;
  }
  return value.operation;
}

std::optional<Opcode> DoubleReductionOperation(const frontend::Expression& expression,
                                               const frontend::FunctionDescriptor& signature) {
  const auto operation =
      ScalarReductionOperator(expression, signature, frontend::TypeDescriptor::Kind::Double);
  if (!operation) {
    return std::nullopt;
  }
  switch (*operation) {
    case frontend::TokenKind::Plus:
      return Opcode::AddDouble;
    case frontend::TokenKind::Minus:
      return Opcode::SubDouble;
    case frontend::TokenKind::Star:
      return Opcode::MulDouble;
    default:
      return std::nullopt;
  }
}

}  // namespace

std::optional<Lowerer::LoweredValue> Lowerer::LowerCapturedIntegerSum(
    const ArrayAlgorithmRegisters& inputs,
    const frontend::Expression& callback,
    const frontend::TypeDescriptor& receiver,
    const frontend::TypeDescriptor& result,
    SourceLocation location) {
  using frontend::Expression;
  using frontend::Statement;
  using Kind = frontend::TypeDescriptor::Kind;
  if (inputs.callback_arity != 1) {
    return std::nullopt;
  }
  const auto& function = *callback.function;
  const auto* statement = function.SingleStatement();
  const auto& captures = model_.closures.at(model_.lambda_indices.at(&callback)).captures;
  if (captures.size() != 1 || statement == nullptr ||
      statement->kind != Statement::Kind::Expression) {
    return std::nullopt;
  }
  const auto& capture = captures.front();
  const auto& add = *statement->expression;
  if (capture.reactivity != frontend::Reactivity::None || !capture.UsesCell() ||
      capture.type.kind != Kind::Int || capture.type.nullable ||
      add.kind != Expression::Kind::CompoundAssignment ||
      add.operation != frontend::TokenKind::Plus || add.left->kind != Expression::Kind::Name ||
      add.left->text != capture.name || add.right->kind != Expression::Kind::Name ||
      add.right->text != function.parameters.front().name) {
    return std::nullopt;
  }
  return LowerIntegerSumChunks(inputs, add.left.get(), receiver, result, location);
}

std::optional<Lowerer::LoweredValue> Lowerer::LowerIntegerReduce(
    const ArrayAlgorithmRegisters& inputs,
    const frontend::Expression& callback,
    const frontend::TypeDescriptor& receiver,
    const frontend::TypeDescriptor& result,
    SourceLocation location) {
  using Kind = frontend::TypeDescriptor::Kind;
  if (result.kind != Kind::Int || result.nullable ||
      ScalarReductionOperator(callback, *inputs.signature, Kind::Int) !=
          frontend::TokenKind::Plus) {
    return std::nullopt;
  }
  return LowerIntegerSumChunks(inputs, nullptr, receiver, result, location);
}

Lowerer::LoweredValue Lowerer::LowerIntegerSumChunks(const ArrayAlgorithmRegisters& inputs,
                                                     const frontend::Expression* capture,
                                                     const frontend::TypeDescriptor& receiver,
                                                     const frontend::TypeDescriptor& result,
                                                     SourceLocation location) {
  const auto algorithm = capture == nullptr ? ArrayAlgorithm::Reduce : ArrayAlgorithm::ForEach;
  const auto output =
      InitializeArrayAlgorithmResult(inputs, algorithm, result, std::nullopt, location);
  const auto index = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto chunk = EmitTemporary({
      .opcode = Opcode::LoadInt,
      .immediate = static_cast<std::int64_t>(kNativeMaximumUnpolledIterations),
      .location = location,
  });
  const auto nonempty = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = index, .rhs = inputs.length, .location = location});
  const auto empty = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = nonempty, .location = location});
  const auto loop = static_cast<std::uint32_t>(current_function_->instructions.size());
  // 每段边界重读可能被观察修改的捕获槽；已经完成的片段只提交一次。
  const auto destination =
      capture == nullptr ? std::nullopt : std::optional(LowerMutationTarget(*capture));
  const auto accumulator = destination ? destination->value.reg : output;
  const std::array args{inputs.array, inputs.guard + 1, accumulator, index};
  const auto sum = AllocateRegister(location);
  EmitBuiltinCall(Builtin::ArrayTrySumInt, sum, args, location);
  const auto ordinary = BeginNullSafe(sum, location);
  if (destination) {
    StoreMutationTarget(*destination, {.reg = sum, .type = destination->value.type}, location);
  } else {
    Emit({.opcode = Opcode::Move, .dst = output, .lhs = sum, .location = location});
  }
  const auto next =
      EmitTemporary({.opcode = Opcode::AddInt, .lhs = index, .rhs = chunk, .location = location});
  const auto more = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = next, .rhs = inputs.length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = more, .location = location});
  Emit({.opcode = Opcode::Move, .dst = index, .lhs = next, .location = location});
  Emit({.opcode = Opcode::Jump, .index = loop, .location = location});
  BindJump(ordinary);
  const auto initial = algorithm == ArrayAlgorithm::Reduce ? std::optional(output) : std::nullopt;
  const auto checked = LowerArrayTraversal(inputs, algorithm, receiver, result, location,
                                           {.output = initial, .start = index});
  if (initial) {
    Emit({.opcode = Opcode::Move, .dst = output, .lhs = checked.reg, .location = location});
  }
  BindJump(done);
  BindJump(empty);
  return {.reg = output, .type = result};
}

std::optional<Lowerer::LoweredValue> Lowerer::LowerArrayMapReduction(
    const frontend::Expression& expression) {
  using frontend::Expression;
  using Kind = frontend::TypeDescriptor::Kind;
  if (array_reductions_ != ArrayReductionOptimization::Enabled ||
      model_.array_algorithms.at(&expression) != ArrayAlgorithm::Reduce ||
      expression.arguments.size() != 2) {
    return std::nullopt;
  }
  const auto& mapping = *expression.callee->object;
  if (mapping.kind != Expression::Kind::Call || mapping.arguments.size() != 1) {
    return std::nullopt;
  }
  const auto algorithm = model_.array_algorithms.find(&mapping);
  if (algorithm == model_.array_algorithms.end() || algorithm->second != ArrayAlgorithm::Map) {
    return std::nullopt;
  }
  const auto& source = *mapping.callee->object;
  const auto& receiver_type = model_.expression_types.at(&source);
  if (receiver_type.kind != Kind::Array || receiver_type.nullable) {
    return std::nullopt;
  }
  std::array<const Expression*, 2> operands{};
  const auto& order = model_.argument_order.at(&expression);
  for (std::size_t index = 0; index < operands.size(); ++index) {
    operands[order[index]] = expression.arguments[index].value.get();
  }
  const auto& reducer = *operands[0];
  const auto& initial_expression = *operands[1];
  if (!IsDoubleConstant(initial_expression)) {
    return std::nullopt;
  }
  const auto& reducer_type = model_.expression_types.at(&reducer);
  const auto& reduction_signature = model_.function_types.at(reducer_type.name);
  const auto operation = DoubleReductionOperation(reducer, reduction_signature);
  if (!operation) {
    return std::nullopt;
  }
  const auto& mapper = *mapping.arguments.front().value;
  const auto& mapper_type = model_.expression_types.at(&mapper);
  const auto& mapping_signature = model_.function_types.at(mapper_type.name);
  const auto& result_type = mapping_signature.return_type;
  if (result_type.kind != Kind::Double || result_type.nullable) {
    return std::nullopt;
  }

  // 临时映射数组没有可发布的身份；归约体只含两个参数上的不失败 double 运算。
  // mapper 的顺序、次数及源数组修改检查保持原样，只有纯标量归约与映射交错。
  const auto location = mapping.location;
  const auto base = AllocateRegisterWindow(3, location);
  const auto receiver = LowerExpression(source);
  Emit({.opcode = Opcode::Move, .dst = base, .lhs = receiver.reg, .location = location});
  const auto callback = LowerExpression(mapper);
  Emit({.opcode = Opcode::Move, .dst = base + 1, .lhs = callback.reg, .location = location});
  const auto length = AllocateRegister(location);
  EmitBuiltinCall(Builtin::ArrayLength, length, base, location);
  const auto guard = AllocateRegisterWindow(2, location);
  Emit({.opcode = Opcode::Move, .dst = guard, .lhs = base, .location = location});
  EmitBuiltinCall(Builtin::ArrayMutation, guard + 1, base, location);
  const auto initial = LowerExpression(initial_expression);
  RecordValueType(initial.reg, result_type);
  const auto result =
      EmitTemporary({.opcode = Opcode::Move, .lhs = initial.reg, .location = location});
  const auto first =
      EmitTemporary({.opcode = Opcode::Move, .lhs = initial.reg, .location = location});
  RecordValueType(result, result_type);
  RecordValueType(first, result_type);
  const auto zero = EmitTemporary({.opcode = Opcode::LoadInt, .location = location});
  const auto one = EmitTemporary({.opcode = Opcode::LoadInt, .immediate = 1, .location = location});
  const auto index = EmitTemporary({.opcode = Opcode::Move, .lhs = zero, .location = location});
  const auto loop = static_cast<std::uint32_t>(current_function_->instructions.size());
  const auto more =
      EmitTemporary({.opcode = Opcode::LessInt, .lhs = index, .rhs = length, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = more, .location = location});
  const auto element =
      EmitTemporary({.opcode = Opcode::GetIndex, .lhs = base, .rhs = index, .location = location});
  const auto& element_type = model_.array_elements.at(receiver_type.name);
  RecordValueType(element, element_type);
  const frontend::TypeDescriptor integer{.kind = Kind::Int, .name = frontend::kIntTypeName};
  const std::array arguments{element, index, base};
  const std::array types{element_type, integer, receiver_type};
  const auto arity = mapping_signature.parameters.size();
  const auto mapped =
      EmitArrayCallback(base + 1, std::span(arguments).first(arity), mapping_signature,
                        std::span(types).first(arity), guard, location);
  const auto is_first =
      EmitTemporary({.opcode = Opcode::EqualInt, .lhs = index, .rhs = zero, .location = location});
  const auto skip_first = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = is_first, .location = location});
  Emit({.opcode = Opcode::Move, .dst = first, .lhs = mapped, .location = location});
  BindJump(skip_first);
  Emit({.opcode = *operation, .dst = result, .lhs = result, .rhs = mapped, .location = location});
  Emit({.opcode = Opcode::AddInt, .dst = index, .lhs = index, .rhs = one, .location = location});
  Emit({.opcode = Opcode::Jump, .index = loop, .location = location});
  BindJump(done);

  // 回调表达式仍在所有 mapper 之后求值。非空输入沿第一次真实归约调用检查
  // 逻辑深度与控制请求；剩余归约只有不分配、不失败的标量操作。
  const auto reducing = LowerExpression(reducer);
  const auto nonempty = EmitTemporary(
      {.opcode = Opcode::LessInt, .lhs = zero, .rhs = length, .location = expression.location});
  const auto empty = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = nonempty, .location = expression.location});
  const auto call = AllocateRegisterWindow(2, expression.location);
  Emit({.opcode = Opcode::Move, .dst = call, .lhs = initial.reg, .location = expression.location});
  Emit({.opcode = Opcode::Move, .dst = call + 1, .lhs = first, .location = expression.location});
  const auto checked = EmitTemporary({
      .opcode = Opcode::CallIndirect,
      .lhs = call,
      .rhs = reducing.reg,
      .index = 2,
      .location = expression.location,
  });
  RecordValueType(checked, result_type);
  BindJump(empty);
  return LoweredValue{.reg = result, .type = result_type};
}

}  // namespace vela::ir
