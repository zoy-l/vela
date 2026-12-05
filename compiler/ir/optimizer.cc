#include "compiler/ir/optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "base/builtin.h"
#include "base/integer_arithmetic.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::ir {
namespace {

using Constant = ConstantScalar;
using Constants = absl::flat_hash_map<RegisterId, Constant>;

void InvalidateRepresentative(RegisterId destination,
                              const absl::flat_hash_map<RegisterId, std::size_t>& values,
                              absl::flat_hash_map<std::size_t, RegisterId>& representatives) {
  const auto previous = values.find(destination);
  if (previous == values.end()) {
    return;
  }
  const auto representative = representatives.find(previous->second);
  if (representative != representatives.end() && representative->second == destination) {
    representatives.erase(representative);
  }
}

struct CopyValues final {
  absl::flat_hash_map<RegisterId, std::size_t> values;
  absl::flat_hash_map<std::size_t, RegisterId> representatives;
  std::size_t next = 0;

  std::size_t ValueOf(RegisterId reg) {
    const auto [entry, inserted] = values.try_emplace(reg, next);
    if (inserted) {
      ++next;
    }
    return entry->second;
  }

  void RewriteUses(Instruction& instruction,
                   const RegisterAccess& access,
                   std::span<const std::uint8_t> addressed) {
    for (const auto operand : std::span(access.uses).first(access.use_count)) {
      // 原地更新同时读取并重新定义同一寄存器；等值副本不能替换其写入目的地。
      if (operand == Operand::Destination && access.defines_value) {
        continue;
      }
      const auto reg = ReadOperand(instruction, operand);
      if (addressed[reg] != 0) {
        continue;
      }
      const auto [representative, inserted] = representatives.try_emplace(ValueOf(reg), reg);
      static_cast<void>(inserted);
      WriteOperand(instruction, operand, representative->second);
    }
  }
};

void PropagateCopies(Function& function,
                     std::span<const Function> functions,
                     const FlowGraph& graph,
                     std::span<std::uint8_t> keep) {
  CopyValues copies;
  auto& values = copies.values;
  auto& representatives = copies.representatives;
  std::vector<std::uint8_t> addressed(function.register_count);
  if (function.struct_receiver) {
    addressed[0] = 1;
  }
  for (const auto& instruction : function.instructions) {
    if (instruction.struct_receiver &&
        instruction.struct_receiver->kind == StructReceiver::Kind::Local) {
      addressed[instruction.struct_receiver->receiver] = 1;
    }
  }
  for (const auto& block : graph.blocks) {
    // Abseil clear() 可释放较大表的容量；整段 erase 保留桶数组供后续块复用。
    values.erase(values.begin(), values.end());
    representatives.erase(representatives.begin(), representatives.end());
    copies.next = 0;
    for (auto index = block.begin; index < block.end; ++index) {
      auto& instruction = function.instructions.at(index);
      const auto access = AnalyzeRegisters(instruction, functions);
      copies.RewriteUses(instruction, access, addressed);
      if (!access.defines_value) {
        continue;
      }
      const auto destination = instruction.dst;
      const auto copies_value = instruction.opcode == Opcode::Move &&
                                addressed[instruction.lhs] == 0 && addressed[destination] == 0 &&
                                (function.value_types.empty() ||
                                 frontend::IsSameType(function.value_types.at(instruction.lhs),
                                                      function.value_types.at(instruction.dst)));
      const auto source_value =
          copies_value ? std::optional(copies.ValueOf(instruction.lhs)) : std::nullopt;
      const auto previous = values.find(destination);
      if (source_value && previous != values.end() && previous->second == *source_value) {
        keep[index] = 0;
        continue;
      }
      InvalidateRepresentative(destination, values, representatives);
      const auto value = source_value ? *source_value : copies.next++;
      values.insert_or_assign(destination, value);
      representatives.try_emplace(value, destination);
    }
  }
}

void ThreadJumps(Function& function, std::vector<std::size_t>* origins) {
  const auto count = function.instructions.size();
  std::vector<std::uint8_t> states(count, 0);
  std::vector<std::uint32_t> resolved(count);
  std::vector<std::uint32_t> path;
  for (std::size_t index = 0; index < count; ++index) {
    if (function.instructions.at(index).opcode != Opcode::Jump || states.at(index) != 0) {
      continue;
    }
    auto target = static_cast<std::uint32_t>(index);
    path.clear();
    while (target < count && function.instructions.at(target).opcode == Opcode::Jump &&
           states.at(target) == 0) {
      states.at(target) = 1;
      path.push_back(target);
      target = function.instructions.at(target).index;
    }
    if (target < count && states.at(target) == 2) {
      target = resolved.at(target);
    }
    for (const auto jump : path) {
      states.at(jump) = 2;
      resolved.at(jump) = target;
    }
  }
  std::vector<std::uint8_t> keep(count, 1);
  for (std::size_t index = 0; index < count; ++index) {
    auto& instruction = function.instructions.at(index);
    if (instruction.opcode != Opcode::Jump && instruction.opcode != Opcode::JumpIfFalse &&
        instruction.opcode != Opcode::JumpIfNull) {
      continue;
    }
    const auto target = instruction.index;
    if (target < count && states.at(target) == 2) {
      instruction.index = resolved.at(target);
    }
    if (instruction.opcode == Opcode::Jump && instruction.index == index + 1) {
      keep.at(index) = 0;
    }
  }
  CompactInstructions(function, keep, origins);
}

std::optional<Constant> EvaluateIntegers(Opcode opcode, std::int64_t left, std::int64_t right) {
  switch (opcode) {
    case Opcode::AddInt:
    case Opcode::SubInt:
    case Opcode::MulInt:
    case Opcode::DivInt: {
      const auto value = EvaluateIntegerArithmetic(opcode, left, right);
      return value ? std::optional<Constant>(*value) : std::nullopt;
    }
    case Opcode::EqualInt:
      return left == right;
    case Opcode::NotEqualInt:
      return left != right;
    case Opcode::LessInt:
      return left < right;
    case Opcode::LessEqualInt:
      return left <= right;
    case Opcode::GreaterInt:
      return left > right;
    case Opcode::GreaterEqualInt:
      return left >= right;
    default:
      return std::nullopt;
  }
}

std::optional<Constant> EvaluateUnary(const Instruction& instruction, const Constant& operand) {
  if (instruction.opcode == Opcode::Move) {
    return operand;
  }
  if (instruction.opcode == Opcode::NotBool && std::holds_alternative<bool>(operand)) {
    return !std::get<bool>(operand);
  }
  if (instruction.opcode == Opcode::NegInt && std::holds_alternative<std::int64_t>(operand)) {
    const auto value =
        EvaluateIntegerArithmetic(Opcode::SubInt, 0, std::get<std::int64_t>(operand));
    return value ? std::optional<Constant>(*value) : std::nullopt;
  }
  return std::nullopt;
}

}  // namespace

std::optional<ConstantScalar> EvaluateScalarBinary(Opcode opcode,
                                                   const ConstantScalar& left,
                                                   const ConstantScalar& right) {
  if (opcode == Opcode::EqualValue) {
    return left == right;
  }
  if (opcode == Opcode::NotEqualValue) {
    return left != right;
  }
  if (std::holds_alternative<std::int64_t>(left) && std::holds_alternative<std::int64_t>(right)) {
    return EvaluateIntegers(opcode, std::get<std::int64_t>(left), std::get<std::int64_t>(right));
  }
  if (std::holds_alternative<std::string_view>(left) &&
      std::holds_alternative<std::string_view>(right)) {
    if (opcode == Opcode::EqualString) {
      return left == right;
    }
    if (opcode == Opcode::NotEqualString) {
      return left != right;
    }
  }
  if (!std::holds_alternative<bool>(left) || !std::holds_alternative<bool>(right)) {
    return std::nullopt;
  }
  const auto lhs = std::get<bool>(left);
  const auto rhs = std::get<bool>(right);
  switch (opcode) {
    case Opcode::EqualBool:
      return lhs == rhs;
    case Opcode::NotEqualBool:
      return lhs != rhs;
    default:
      return std::nullopt;
  }
}

namespace {

std::optional<Constant> Evaluate(const Instruction& instruction, const Constants& constants) {
  switch (instruction.opcode) {
    case Opcode::LoadNull:
      return Constant();
    case Opcode::LoadBool:
      return instruction.immediate != 0;
    case Opcode::LoadInt:
      return instruction.immediate;
    case Opcode::SubInt:
      if (instruction.lhs == instruction.rhs) {
        return std::int64_t{0};
      }
      break;
    default:
      break;
  }
  const auto left = constants.find(instruction.lhs);
  if (left == constants.end()) {
    return std::nullopt;
  }
  if (instruction.opcode == Opcode::Move || instruction.opcode == Opcode::NegInt ||
      instruction.opcode == Opcode::NotBool) {
    return EvaluateUnary(instruction, left->second);
  }
  const auto right = constants.find(instruction.rhs);
  return right == constants.end()
             ? std::nullopt
             : EvaluateScalarBinary(instruction.opcode, left->second, right->second);
}

void Materialize(Instruction& instruction, const Constant& value) {
  if (const auto* integer = std::get_if<std::int64_t>(&value)) {
    instruction.opcode = Opcode::LoadInt;
    instruction.immediate = *integer;
  } else if (const auto* boolean = std::get_if<bool>(&value)) {
    instruction.opcode = Opcode::LoadBool;
    instruction.immediate = *boolean ? 1 : 0;
  } else {
    instruction.opcode = Opcode::LoadNull;
    instruction.immediate = 0;
  }
  instruction.lhs = 0;
  instruction.rhs = 0;
  instruction.index = 0;
}

enum class EmptyAggregate : std::uint8_t { Collection, Array };
using EmptyAggregates = absl::flat_hash_map<RegisterId, EmptyAggregate>;
using EvaluatedValue = std::variant<Constant, EmptyAggregate>;

bool IsEmptyAggregate(const EmptyAggregates& aggregates, RegisterId reg, EmptyAggregate kind) {
  const auto found = aggregates.find(reg);
  return found != aggregates.end() && found->second == kind;
}

std::optional<EvaluatedValue> EvaluateEmptyQuery(const Instruction& instruction,
                                                 const Constants& constants,
                                                 const EmptyAggregates& aggregates) {
  const auto input = instruction.lhs;
  switch (static_cast<Builtin>(instruction.index)) {
    case Builtin::CollectionSize:
      if (IsEmptyAggregate(aggregates, input, EmptyAggregate::Collection)) {
        return Constant(std::int64_t{0});
      }
      break;
    case Builtin::CollectionKeys:
    case Builtin::CollectionValues:
      if (IsEmptyAggregate(aggregates, input, EmptyAggregate::Collection) &&
          IsEmptyAggregate(aggregates, input + 1, EmptyAggregate::Array)) {
        return EmptyAggregate::Array;
      }
      break;
    case Builtin::ArrayLength:
    case Builtin::ArrayCapacity:
    case Builtin::ArrayMutation:
      if (IsEmptyAggregate(aggregates, input, EmptyAggregate::Array)) {
        return Constant(std::int64_t{0});
      }
      break;
    case Builtin::ArrayCheckMutation: {
      const auto expected = constants.find(input + 1);
      if (IsEmptyAggregate(aggregates, input, EmptyAggregate::Array) &&
          expected != constants.end() && expected->second == Constant(std::int64_t{0})) {
        return Constant();
      }
      break;
    }
    default:
      break;
  }
  return std::nullopt;
}

std::optional<EvaluatedValue> EvaluateConstantInstruction(const Function& function,
                                                          const Instruction& instruction,
                                                          const Constants& constants,
                                                          const EmptyAggregates& aggregates) {
  switch (instruction.opcode) {
    case Opcode::Move: {
      const auto source = aggregates.find(instruction.lhs);
      if (source != aggregates.end()) {
        return source->second;
      }
      break;
    }
    case Opcode::NewCollection:
      return EmptyAggregate::Collection;
    case Opcode::NewArray:
    case Opcode::NewDynamicArray: {
      // ReactiveList 的构造可参与观察；只虚拟化普通空数组。
      if (function.value_types.empty() ||
          function.value_types.at(instruction.dst).kind != frontend::TypeDescriptor::Kind::Array) {
        return std::nullopt;
      }
      if (instruction.opcode == Opcode::NewArray) {
        return instruction.immediate == 0 ? std::optional(EvaluatedValue(EmptyAggregate::Array))
                                          : std::nullopt;
      }
      const auto length = constants.find(instruction.lhs);
      return length != constants.end() && length->second == Constant(std::int64_t{0})
                 ? std::optional(EvaluatedValue(EmptyAggregate::Array))
                 : std::nullopt;
    }
    case Opcode::BuiltinCall:
      return EvaluateEmptyQuery(instruction, constants, aggregates);
    default:
      break;
  }
  const auto value = Evaluate(instruction, constants);
  return value ? std::optional(EvaluatedValue(*value)) : std::nullopt;
}

void MaterializeConstantReturn(Function& function,
                               std::size_t position,
                               const Constants& constants,
                               std::vector<std::size_t>* origins) {
  const auto returned = function.instructions[position];
  const auto value = constants.find(returned.dst);
  if (value == constants.end() || std::holds_alternative<std::string_view>(value->second)) {
    return;
  }
  Instruction load{.dst = returned.dst, .location = returned.location};
  Materialize(load, value->second);
  if (origins != nullptr) {
    const auto origin = origins->at(position);
    *origins = {origin, origin};
  }
  function.instructions = {load, returned};
}

std::optional<std::size_t> EvaluateBranch(const Instruction& instruction,
                                          const Constants& constants,
                                          std::size_t position) {
  const auto condition = constants.find(instruction.lhs);
  if (condition == constants.end()) {
    return std::nullopt;
  }
  const auto& value = condition->second;
  if (instruction.opcode == Opcode::JumpIfNull) {
    return std::holds_alternative<std::monostate>(value) ? instruction.index : position + 1;
  }
  const auto* tested = std::get_if<bool>(&value);
  if (tested == nullptr) {
    return std::nullopt;
  }
  return *tested ? position + 1 : instruction.index;
}

void FoldConstantFunction(Function& function, std::vector<std::size_t>* origins) {
  if (function.parameter_count != 0 || !CanAnalyzeSynchronousFunction(function)) {
    return;
  }
  Constants constants;
  EmptyAggregates aggregates;
  // 只沿已证明的前向路径求值；实际执行的回边留给原生优化，
  // 保留规范 IR 中的循环观察点及源位置。零次循环仍可沿前向退出边折叠。
  std::size_t position = 0;
  while (position < function.instructions.size()) {
    const auto& instruction = function.instructions[position];
    if (instruction.construction || instruction.completes_construction ||
        instruction.class_index_constant || instruction.no_normal_return) {
      return;
    }
    if (instruction.opcode == Opcode::Return) {
      MaterializeConstantReturn(function, position, constants, origins);
      return;
    }
    if (instruction.opcode == Opcode::Jump || instruction.opcode == Opcode::JumpIfFalse ||
        instruction.opcode == Opcode::JumpIfNull) {
      const auto next = instruction.opcode == Opcode::Jump
                            ? std::optional<std::size_t>(instruction.index)
                            : EvaluateBranch(instruction, constants, position);
      if (!next || *next <= position) {
        return;
      }
      position = *next;
      continue;
    }
    const auto value = EvaluateConstantInstruction(function, instruction, constants, aggregates);
    if (!value) {
      return;
    }
    const auto destination = instruction.dst;
    constants.erase(destination);
    aggregates.erase(destination);
    if (const auto* scalar = std::get_if<Constant>(&*value)) {
      constants.emplace(destination, *scalar);
    } else {
      aggregates.emplace(destination, std::get<EmptyAggregate>(*value));
    }
    ++position;
  }
}

void FoldBranch(Instruction& instruction, const Constants& constants, std::uint8_t& keep) {
  const auto condition = constants.find(instruction.lhs);
  if (condition == constants.end() || !std::holds_alternative<bool>(condition->second)) {
    return;
  }
  if (std::get<bool>(condition->second)) {
    keep = 0;
  } else {
    instruction.opcode = Opcode::Jump;
    instruction.lhs = 0;
  }
}

void FoldConstants(Function& function,
                   std::span<const Function> functions,
                   const FlowGraph& graph,
                   std::span<std::uint8_t> keep) {
  Constants constants;
  for (const auto& block : graph.blocks) {
    constants.erase(constants.begin(), constants.end());
    for (std::size_t index = block.begin; index < block.end; ++index) {
      auto& retained = keep[index];
      if (retained == 0) {
        continue;
      }
      auto& instruction = function.instructions.at(index);
      if (instruction.opcode == Opcode::JumpIfFalse) {
        FoldBranch(instruction, constants, retained);
        continue;
      }
      const auto access = AnalyzeRegisters(instruction, functions);
      if (!access.defines_value) {
        continue;
      }
      const auto value = Evaluate(instruction, constants);
      if (value) {
        constants.insert_or_assign(instruction.dst, *value);
        Materialize(instruction, *value);
      } else {
        constants.erase(instruction.dst);
      }
    }
  }
}

FlowGraph RemoveUnreachable(Function& function, std::vector<std::size_t>* origins) {
  auto graph = BuildFlowGraph(function);
  if (graph.blocks.empty()) {
    return graph;
  }
  const auto reached = FindReachableBlocks(graph);
  if (std::ranges::all_of(reached, [](auto value) { return value != 0; })) {
    return graph;
  }
  std::vector<std::uint8_t> keep(function.instructions.size(), 0);
  for (std::size_t index = 0; index < keep.size(); ++index) {
    keep.at(index) = reached.at(graph.instruction_blocks.at(index));
  }
  CompactInstructions(function, keep, origins);
  return BuildFlowGraph(function);
}

void RemoveUnusedValues(Function& function,
                        std::span<const Function> functions,
                        const FlowGraph& graph,
                        std::vector<std::size_t>* origins) {
  const auto keep = AnalyzeNecessaryLiveness(function, graph, functions);
  CompactInstructions(function, keep, origins);
}

void RemoveUnusedHandlers(Function& function) {
  std::vector<std::optional<std::uint32_t>> remap(function.handlers.size());
  std::vector<Function::Handler> handlers;
  for (auto& instruction : function.instructions) {
    const auto previous = instruction.handler;
    if (!previous) {
      continue;
    }
    if (!AnalyzeEffects(function, instruction).may_fail) {
      instruction.handler.reset();
      continue;
    }
    auto& target = remap.at(*previous);
    if (!target) {
      target = static_cast<std::uint32_t>(handlers.size());
      handlers.push_back(function.handlers.at(*previous));
    }
    instruction.handler = target;
  }
  function.handlers = std::move(handlers);
}

bool CanMeasureScalarText(const frontend::TypeDescriptor& input) {
  using Kind = frontend::TypeDescriptor::Kind;
  return !input.nullable &&
         (input.kind == Kind::Int || input.kind == Kind::Double || input.kind == Kind::Bool);
}

bool IsTemporaryString(const Instruction& instruction) {
  return IsBuiltinCall(instruction, Builtin::ScalarToString) ||
         IsBuiltinCall(instruction, Builtin::StringIndex);
}

enum class TemporaryStringFusion : std::uint8_t { None, Integer };

bool CanScalarizeTemporaryString(const Instruction& instruction, const Function& function) {
  if (!IsTemporaryString(instruction)) {
    return false;
  }
  const auto& input = function.value_types.at(instruction.lhs);
  if (instruction.index == static_cast<std::uint32_t>(Builtin::ScalarToString)) {
    return CanMeasureScalarText(input);
  }
  return input.kind == frontend::TypeDescriptor::Kind::String && !input.nullable;
}

TemporaryStringFusion FuseStringConsumer(Instruction& producer,
                                         Instruction& consumer,
                                         RegisterId value) {
  if (consumer.opcode != Opcode::BuiltinCall) {
    return TemporaryStringFusion::None;
  }
  const auto operation = static_cast<Builtin>(producer.index);
  const auto target = static_cast<Builtin>(consumer.index);
  if (operation == Builtin::ScalarToString &&
      (target == Builtin::StringLength || target == Builtin::StringByteLength)) {
    // 标量文本只含 ASCII；唯一消费是长度时，不产生可逃逸的字符串身份。
    producer.index = static_cast<std::uint32_t>(Builtin::ScalarTextLength);
    consumer.opcode = Opcode::Move;
    consumer.index = 0;
    return TemporaryStringFusion::Integer;
  }
  if (operation == Builtin::StringIndex && target == Builtin::MutableStringAppend &&
      consumer.lhs + 1 == value) {
    // 索引检查和追加仍在各自的原位置执行；仅将不逃逸的临时字符串替换为码点。
    producer.index = static_cast<std::uint32_t>(Builtin::StringCodePointAt);
    consumer.index = static_cast<std::uint32_t>(Builtin::MutableStringAppendCodePoint);
    return TemporaryStringFusion::Integer;
  }
  return TemporaryStringFusion::None;
}

void FuseTemporaryStrings(Function& function, std::span<const Function> functions) {
  if (std::ranges::none_of(function.instructions, IsTemporaryString)) {
    return;
  }
  auto& code = function.instructions;
  const auto accesses = AnalyzeRegisterAccesses(function, functions);
  const auto definitions = FindRegisterDefinitions(function, accesses);
  const auto uses = FindRegisterUses(function, accesses);
  using Kind = frontend::TypeDescriptor::Kind;
  for (auto& producer : code) {
    if (!CanScalarizeTemporaryString(producer, function)) {
      continue;
    }
    std::vector<RegisterId> path;
    auto reg = producer.dst;
    while (definitions[reg].count == 1 && uses[reg].count == 1) {
      path.push_back(reg);
      auto& consumer = code[uses[reg].last_instruction];
      if (consumer.opcode == Opcode::Move) {
        reg = consumer.dst;
        continue;
      }
      if (FuseStringConsumer(producer, consumer, reg) == TemporaryStringFusion::Integer) {
        for (const auto value : path) {
          function.value_types.at(value) = {.kind = Kind::Int, .name = frontend::kIntTypeName};
        }
      }
      break;
    }
  }
}

}  // namespace

void Optimize(Function& function,
              std::span<const Function> functions,
              std::vector<std::size_t>* origins) {
  {
    // 局部传播只依赖原始基本块边界；两个 pass 完成后统一压缩，保持指令编号稳定。
    const auto graph = BuildFlowGraph(function);
    std::vector<std::uint8_t> keep(function.instructions.size(), 1);
    PropagateCopies(function, functions, graph, keep);
    FoldConstants(function, functions, graph, keep);
    CompactInstructions(function, keep, origins);
  }
  ThreadJumps(function, origins);
  const auto graph = RemoveUnreachable(function, origins);
  RemoveUnusedValues(function, functions, graph, origins);
  FuseTemporaryStrings(function, functions);
  RemoveUnusedHandlers(function);
  FoldConstantFunction(function, origins);
}

}  // namespace vela::ir
