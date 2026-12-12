#include "compiler/native/native_image_data.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <yyjson.h>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/json_decode.h"
#include "base/layout_description.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/reactivity.h"
#include "base/reflection.h"
#include "base/source_location.h"
#include "base/type_kind.h"
#include "base/utf8.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"
#include "compiler/native/field_access.h"
#include "runtime/native/host_callback.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_image.h"
#include "runtime/native_build_identity.h"

namespace vela::compiler::native {
namespace {

static_assert(kInvalidFunctionTarget == runtime::kNoNativeIndex);

std::pair<std::uint8_t, std::uint8_t> ScalarValidationTag(JSONDecodeKind kind) {
  constexpr auto kNumericMask = YYJSON_TYPE_MASK | YYJSON_SUBTYPE_REAL;
  switch (kind) {
    case JSONDecodeKind::Bool:
      return {YYJSON_TYPE_MASK, YYJSON_TYPE_BOOL};
    case JSONDecodeKind::Int:
      return {kNumericMask, YYJSON_TYPE_NUM};
    case JSONDecodeKind::Double:
      return {kNumericMask, YYJSON_TYPE_NUM | YYJSON_SUBTYPE_REAL};
    case JSONDecodeKind::String:
      return {YYJSON_TYPE_MASK, YYJSON_TYPE_STR};
    default:
      return {};
  }
}

runtime::NativeTypeDescription Describe(const layout::Type& type) {
  return {
      .kind = static_cast<std::uint32_t>(type.kind),
      .nullable = static_cast<std::uint32_t>(type.nullable),
      .index = type.index,
  };
}

template <typename Parameter>
std::uint32_t ParameterFlags(const Parameter& parameter) {
  return (parameter.optional ? runtime::kNativeOptionalParameter : 0U) |
         (parameter.rest ? runtime::kNativeRestParameter : 0U);
}

std::optional<DeclarationId> BindingTarget(const ir::Program& program,
                                           const ir::Instruction& instruction) {
  if (instruction.opcode == Opcode::CallVirtual) {
    return program.selector_declarations.at(instruction.index);
  }
  std::optional<FunctionIdentity> function;
  if (instruction.opcode == Opcode::Call) {
    function = program.functions.at(instruction.index).identity;
  } else if (instruction.opcode == Opcode::NewInstance) {
    const auto& callable = program.classes.at(instruction.index).callable;
    if (callable) {
      if (callable->mode == CallableMode::VirtualMethod) {
        return program.selector_declarations.at(callable->function);
      }
      function = program.functions.at(callable->function).identity;
    }
  }
  return function && function->local == 0 ? std::optional(function->declaration) : std::nullopt;
}

using runtime::NativeReactiveRead;

bool IsConstantGlobal(std::uint32_t flags) {
  return !IsReactiveGlobal(flags) &&
         (flags & static_cast<std::uint32_t>(GlobalFlag::Constant)) != 0;
}

bool IsReceiverCapture(const ir::Instruction& instruction) {
  return instruction.opcode == Opcode::GetField && instruction.lhs == 0 && instruction.index == 0 &&
         !instruction.field_declaration && !instruction.inline_value;
}

bool IsReactiveReadLiteral(Opcode opcode) {
  return opcode == Opcode::LoadNull || opcode == Opcode::LoadBool || opcode == Opcode::LoadInt ||
         opcode == Opcode::LoadDouble;
}

bool IsFixedCallableField(const ir::Class& owner, std::uint32_t slot) {
  const auto& field = owner.fields[slot];
  const auto& type = owner.field_types[slot];
  return field.binding == frontend::BindingKind::Constant && field.reactivity == Reactivity::None &&
         UsesCallableLayout(type.kind) && !type.nullable;
}

const ir::Class* InlineReadOwner(const FieldTargets& fields, const frontend::TypeDescriptor& type) {
  if (type.kind != frontend::TypeDescriptor::Kind::Class || type.nullable) {
    return nullptr;
  }
  const auto* owner = fields.FindClass(type);
  return owner != nullptr && owner->kind == ir::Class::Kind::Instance && !owner->callable ? owner
                                                                                          : nullptr;
}

NativeReactiveRead ForwardedReactiveRead(const FieldTargets& fields, const ir::Function& function) {
  const auto code = std::span(function.instructions);
  if (code.size() != 4 || !IsReceiverCapture(code.front())) {
    return {};
  }
  const auto& field = code[1];
  const auto& call = code[2];
  if (field.opcode != Opcode::GetField || field.lhs != code.front().dst ||
      field.field_declaration || field.inline_value || call.opcode != Opcode::CallIndirect ||
      call.index != 0 || call.rhs != field.dst || code.back().dst != call.dst) {
    return {};
  }
  const auto* owner = InlineReadOwner(fields, function.value_types[field.lhs]);
  if (owner == nullptr || !IsFixedCallableField(*owner, field.index)) {
    return {};
  }
  return {
      .kind = NativeReactiveRead::Kind::ForwardedField,
      .slot = ir::PhysicalFieldOffset(*owner, field.index),
      .declaration = {},
  };
}

bool IsNonNullableDouble(const frontend::TypeDescriptor& type) {
  return type.kind == frontend::TypeDescriptor::Kind::Double && !type.nullable;
}

NativeReactiveRead CapturedFieldRead(const ir::Function& function,
                                     const ir::RegisterFlow& flow,
                                     const ir::Instruction& read,
                                     NativeReactiveRead::Kind kind) {
  using Kind = frontend::TypeDescriptor::Kind;
  const auto code = std::span(function.instructions);
  const auto& capture = function.value_types[code.front().dst];
  if (capture.kind != Kind::Class || capture.nullable || capture.value_layout != nullptr ||
      flow.OriginDefinition(read.lhs) != 0) {
    return {};
  }
  const auto declaration = flow.OriginDefinition(read.lhs + 1);
  const auto slot = flow.OriginDefinition(read.lhs + 2);
  if (!declaration || code[*declaration].opcode != Opcode::LoadInt || !slot ||
      code[*slot].opcode != Opcode::LoadInt) {
    return {};
  }
  return {
      .kind = kind,
      .slot = static_cast<std::uint32_t>(code[*slot].immediate),
      .declaration = {.value = std::bit_cast<std::uint64_t>(code[*declaration].immediate)},
  };
}

NativeReactiveRead ReactiveAddition(const ir::Function& function,
                                    const ir::RegisterFlow& flow,
                                    const ir::Instruction& read,
                                    const ir::Instruction& add,
                                    NativeReactiveRead::Kind kind) {
  const auto operand = flow.OriginDefinition(add.rhs);
  if (!IsNonNullableDouble(function.value_types[read.dst]) ||
      !IsNonNullableDouble(function.return_type) || flow.origins[add.lhs] != read.dst ||
      !IsNonNullableDouble(function.value_types[add.rhs]) || !operand) {
    return {};
  }
  const auto code = std::span(function.instructions);
  const auto& operand_load = code[*operand];
  const bool literal = operand_load.opcode == Opcode::LoadDouble;
  if (kind == NativeReactiveRead::Kind::ReaderAdd) {
    return literal && flow.OriginDefinition(read.rhs) == 0
               ? NativeReactiveRead{
                     .kind = kind,
                     .declaration = {},
                     .operand = std::bit_cast<std::uint64_t>(function.doubles[operand_load.index]),
                 }
               : NativeReactiveRead{};
  }
  auto plan = CapturedFieldRead(function, flow, read, kind);
  if (plan.kind == NativeReactiveRead::Kind::None) {
    return {};
  }
  // 按值捕获直接读取闭包槽；可变捕获还需要读取共享单元，不能绑定为固定操作数。
  if (!literal && (operand_load.opcode != Opcode::GetField || operand_load.lhs != 0 ||
                   operand_load.index == 0)) {
    return {};
  }
  plan.operand_kind =
      literal ? NativeReactiveRead::OperandKind::Literal : NativeReactiveRead::OperandKind::Capture;
  plan.operand = literal ? std::bit_cast<std::uint64_t>(function.doubles[operand_load.index])
                         : operand_load.index;
  return plan;
}

NativeReactiveRead SimpleCapturedRead(const ir::Function& function,
                                      const ir::RegisterFlow& flow,
                                      std::size_t read,
                                      std::size_t returned,
                                      NativeReactiveRead::Kind read_kind) {
  using Kind = frontend::TypeDescriptor::Kind;
  const auto code = std::span(function.instructions);
  const auto& accessed = code[read];
  const auto kind = function.return_type.kind;
  if (read_kind == NativeReactiveRead::Kind::Signal) {
    return returned == read && IsNonNullableDouble(function.return_type)
               ? CapturedFieldRead(function, flow, accessed, NativeReactiveRead::Kind::Signal)
               : NativeReactiveRead{};
  }
  if (returned == read && (kind == Kind::Bool || kind == Kind::Int || kind == Kind::Double)) {
    return CapturedFieldRead(function, flow, accessed, NativeReactiveRead::Kind::ComputedField);
  }
  if (code[returned].opcode != Opcode::LoadDouble || !IsNonNullableDouble(function.return_type) ||
      !IsNonNullableDouble(function.value_types[accessed.dst])) {
    return {};
  }
  // 只丢弃标量读取；上游可能失败，因此仍需在复用常量前确认其缓存。
  auto plan = CapturedFieldRead(function, flow, accessed, NativeReactiveRead::Kind::Cutoff);
  plan.operand = std::bit_cast<std::uint64_t>(function.doubles[code[returned].index]);
  return plan;
}

NativeReactiveRead ComputedArrayElement(const ir::Function& function) {
  using Kind = frontend::TypeDescriptor::Kind;
  const auto code = std::span(function.instructions);
  constexpr std::size_t kInstructionCount = 8;
  if (code.size() != kInstructionCount || !IsNonNullableDouble(function.return_type)) {
    return {};
  }
  const auto& receiver = code[0];
  const auto& index = code[1];
  const auto& move = code[2];
  const auto arguments = code.subspan(3);
  const auto& declaration = arguments[0];
  const auto& slot = arguments[1];
  const auto& read = arguments[2];
  const auto& element = arguments[3];
  const auto& returned = code.back();
  const auto& array = function.value_types[read.dst];
  const auto& index_type = function.value_types[index.dst];
  if (index.opcode != Opcode::GetField || index.lhs != 0 || index.index != 1 ||
      index.field_declaration || index.inline_value || index_type.kind != Kind::Int ||
      index_type.nullable || move.opcode != Opcode::Move || move.lhs != receiver.dst ||
      move.dst != read.lhs || declaration.opcode != Opcode::LoadInt ||
      declaration.dst != read.lhs + 1 || slot.opcode != Opcode::LoadInt ||
      slot.dst != read.lhs + 2 || !ir::IsBuiltinCall(read, Builtin::ReactiveReadComputedField) ||
      element.opcode != Opcode::GetIndex || element.lhs != read.dst || element.rhs != index.dst ||
      returned.dst != element.dst || array.kind != Kind::Array || array.nullable ||
      !IsNonNullableDouble(function.value_types[element.dst])) {
    return {};
  }
  const auto flow = ir::AnalyzeRegisterFlow(function, ir::AnalyzeRegisterAccesses(function, {}));
  auto plan =
      CapturedFieldRead(function, flow, read, NativeReactiveRead::Kind::ComputedArrayElement);
  if (plan.kind == NativeReactiveRead::Kind::None || flow.OriginDefinition(index.dst) != 1) {
    return {};
  }
  plan.operand_kind = NativeReactiveRead::OperandKind::Capture;
  plan.operand = index.index;
  return plan;
}

struct ReactiveReadInstructions final {
  std::optional<std::size_t> read;
  std::optional<std::size_t> addition;
  std::optional<std::size_t> operand_capture;
};

bool IsSingleReadInstruction(const ir::Instruction& instruction) {
  return (instruction.opcode == Opcode::CallIndirect && instruction.index == 0) ||
         ir::IsBuiltinCall(instruction, Builtin::ReactiveReadComputedField) ||
         ir::IsBuiltinCall(instruction, Builtin::ReactiveReadField);
}

ReactiveReadInstructions FindReactiveReadInstructions(std::span<const ir::Instruction> code) {
  ReactiveReadInstructions result;
  for (std::size_t index = 1; index + 1 < code.size(); ++index) {
    const auto& instruction = code[index];
    const auto opcode = instruction.opcode;
    if (opcode == Opcode::Move || IsReactiveReadLiteral(opcode)) {
      continue;
    }
    if (opcode == Opcode::AddDouble && !result.addition) {
      result.addition = index;
      continue;
    }
    if (opcode == Opcode::GetField && instruction.lhs == 0 && instruction.index != 0 &&
        !instruction.field_declaration && !instruction.inline_value && !result.operand_capture) {
      result.operand_capture = index;
      continue;
    }
    if (result.read || !IsSingleReadInstruction(instruction)) {
      return {};
    }
    result.read = index;
  }
  return result;
}

NativeReactiveRead SingleReactiveRead(const ir::Function& function) {
  const auto code = std::span(function.instructions);
  const auto [read, addition, operand_capture] = FindReactiveReadInstructions(code);
  if (!read) {
    return {};
  }
  const auto flow = ir::AnalyzeRegisterFlow(function, ir::AnalyzeRegisterAccesses(function, {}));
  const auto& accessed = code[*read];
  const auto returned = flow.OriginDefinition(code.back().dst);
  if (!returned) {
    return {};
  }
  const bool computed = ir::IsBuiltinCall(accessed, Builtin::ReactiveReadComputedField);
  const bool signal = ir::IsBuiltinCall(accessed, Builtin::ReactiveReadField);
  if (addition) {
    const auto& add = code[*addition];
    if (returned != addition ||
        (operand_capture && flow.OriginDefinition(add.rhs) != operand_capture)) {
      return {};
    }
    using ReadKind = NativeReactiveRead::Kind;
    auto kind = ReadKind::ReaderAdd;
    if (computed) {
      kind = ReadKind::ComputedAdd;
    } else if (signal) {
      kind = ReadKind::SignalAdd;
    }
    return ReactiveAddition(function, flow, accessed, add, kind);
  }
  if (operand_capture) {
    return {};
  }
  if (computed || signal) {
    return SimpleCapturedRead(
        function, flow, *read, *returned,
        signal ? NativeReactiveRead::Kind::Signal : NativeReactiveRead::Kind::ComputedField);
  }
  return flow.OriginDefinition(accessed.rhs) == 0 && IsReactiveReadLiteral(code[*returned].opcode)
             ? NativeReactiveRead{
                   .kind = NativeReactiveRead::Kind::ConstantAfterCall,
                   .declaration = {},
               }
             : NativeReactiveRead{};
}

constexpr std::size_t kRepeatedSumLoopStart = 4;
constexpr std::size_t kRepeatedSumSignalRead = 10;

bool HasReactiveReadShape(const ir::Function& function, std::span<const Opcode> shape) {
  return IsNonNullableDouble(function.return_type) &&
         std::ranges::equal(function.instructions, shape, {}, &ir::Instruction::opcode);
}

bool HasOnlyLoopCarriedDefinitions(std::span<const ir::RegisterDefinition> definitions,
                                   std::initializer_list<ir::RegisterId> carried) {
  for (const auto reg : carried) {
    if (definitions[reg].count != 2 || std::ranges::count(carried, reg) != 1) {
      return false;
    }
  }
  return std::cmp_equal(
      std::ranges::count_if(definitions,
                            [](const auto& definition) { return definition.count > 1; }),
      carried.size());
}

bool IsRepeatedSignalSumLoop(const ir::Function& function, const ir::RegisterFlow& flow) {
  const auto code = std::span(function.instructions);
  auto instruction = code.subspan(1).begin();
  const auto& zero = *instruction++;
  const auto& sum = *instruction++;
  const auto& index = *instruction++;
  const auto& limit = *instruction++;
  const auto& compare = *instruction++;
  const auto& exit = *instruction;
  instruction = code.subspan(kRepeatedSumSignalRead).begin();
  const auto& read = *instruction++;
  const auto& addition = *instruction++;
  const auto& total = *instruction++;
  const auto& one = *instruction++;
  const auto& advance = *instruction++;
  const auto& index_store = *instruction++;
  const auto& back = *instruction;
  return HasOnlyLoopCarriedDefinitions(flow.definitions, {sum.dst, index.dst}) &&
         std::bit_cast<std::uint64_t>(function.doubles[zero.index]) == 0 && sum.lhs == zero.dst &&
         index.immediate == 0 && limit.immediate > 0 &&
         std::cmp_less_equal(limit.immediate, NativeReactiveRead::kMaxSignalSumTerms) &&
         compare.lhs == index.dst && compare.rhs == limit.dst && exit.lhs == compare.dst &&
         exit.index == code.size() - 1 && ir::IsBuiltinCall(read, Builtin::ReactiveReadField) &&
         IsNonNullableDouble(function.value_types[read.dst]) && addition.lhs == sum.dst &&
         addition.rhs == read.dst && total.dst == sum.dst && total.lhs == addition.dst &&
         one.immediate == 1 && advance.lhs == index.dst && advance.rhs == one.dst &&
         index_store.dst == index.dst && index_store.lhs == advance.dst &&
         back.index == kRepeatedSumLoopStart && code.back().dst == sum.dst;
}

NativeReactiveRead RepeatedSignalSum(const ir::Function& function) {
  using O = Opcode;
  constexpr std::array shape{
      O::GetField,    O::LoadDouble, O::Move,    O::LoadInt, O::LoadInt,     O::LessInt,
      O::JumpIfFalse, O::Move,       O::LoadInt, O::LoadInt, O::BuiltinCall, O::AddDouble,
      O::Move,        O::LoadInt,    O::AddInt,  O::Move,    O::Jump,        O::Return,
  };
  const auto code = std::span(function.instructions);
  if (!HasReactiveReadShape(function, shape)) {
    return {};
  }
  const auto flow = ir::AnalyzeRegisterFlow(function, ir::AnalyzeRegisterAccesses(function, {}));
  if (!IsRepeatedSignalSumLoop(function, flow)) {
    return {};
  }
  auto plan = CapturedFieldRead(function, flow, code[kRepeatedSumSignalRead],
                                NativeReactiveRead::Kind::RepeatedSignalSum);
  if (plan.kind != NativeReactiveRead::Kind::None) {
    plan.operand = static_cast<std::uint64_t>(code[kRepeatedSumLoopStart].immediate);
  }
  return plan;
}

bool IsPlainReaderField(const ir::Class& owner, const ir::Instruction& field) {
  return !field.field_declaration && !field.inline_value &&
         owner.fields[field.index].reactivity == Reactivity::None;
}

bool IsCounterIncrement(std::span<const ir::Instruction> code, ir::RegisterId receiver) {
  const auto& count = code[0];
  const auto& one = code[1];
  const auto& add = code[2];
  const auto& store = code[3];
  return count.lhs == receiver && store.dst == receiver && store.index == count.index &&
         one.immediate == 1 && add.lhs == count.dst && add.rhs == one.dst && store.lhs == add.dst;
}

NativeReactiveRead CountedWatchRead(const ir::Program& program,
                                    const FieldTargets& fields,
                                    const ir::Function& function) {
  constexpr std::array suffix{
      Opcode::GetGlobal, Opcode::GetField,   Opcode::LoadInt, Opcode::AddInt,
      Opcode::SetField,  Opcode::LoadDouble, Opcode::Return,
  };
  const auto code = std::span(function.instructions);
  if ((code.size() != suffix.size() + 2 && code.size() != suffix.size() + 3) ||
      !IsNonNullableDouble(function.return_type)) {
    return {};
  }
  const auto prefix_size = code.size() - suffix.size();
  const auto& read = code[prefix_size - 1];
  const auto direct = read.opcode == Opcode::Call;
  if ((direct ? program.functions[read.index].parameter_count != 1
              : read.opcode != Opcode::CallIndirect || read.index != 0) ||
      (prefix_size == 3 && code[1].opcode != Opcode::Move) ||
      !std::ranges::equal(code.last(suffix.size()), suffix, {}, &ir::Instruction::opcode)) {
    return {};
  }
  const auto flow =
      ir::AnalyzeRegisterFlow(function, ir::AnalyzeRegisterAccesses(function, program.functions));
  if (flow.OriginDefinition(direct ? read.lhs : read.rhs) != 0 ||
      std::ranges::any_of(flow.definitions,
                          [](const auto& definition) { return definition.count > 1; })) {
    return {};
  }
  auto instruction = code.subspan(prefix_size).begin();
  const auto& global = *instruction++;
  const auto& count = *instruction++;
  instruction += 2;
  const auto& write = *instruction++;
  const auto& constant = *instruction++;
  const auto* owner = InlineReadOwner(fields, function.value_types[global.dst]);
  if (owner == nullptr || !IsPlainReaderField(*owner, count) ||
      !IsPlainReaderField(*owner, write) ||
      !IsCounterIncrement(code.subspan(prefix_size + 1, 4), global.dst) ||
      instruction->dst != constant.dst) {
    return {};
  }
  const NativeReactiveRead::CounterSlots counter{
      .object = global.index,
      .value = ir::PhysicalFieldOffset(*owner, count.index),
  };
  return {
      .kind = NativeReactiveRead::Kind::CountedWatchRead,
      .slot = direct ? read.index : runtime::kNoNativeIndex,
      .declaration = {},
      .operand = std::bit_cast<std::uint64_t>(counter),
  };
}

bool IsOrderedDoubleReaderSum(const ir::Function& function, std::span<const ir::Instruction> loop) {
  auto instruction = loop.begin();
  const auto& zero_sum = *instruction++;
  const auto& sum = *instruction++;
  const auto& readers = *instruction++;
  const auto& index = *instruction++;
  const auto& length = *instruction++;
  const auto& compare = *instruction++;
  const auto& exit = *instruction++;
  const auto& element = *instruction++;
  const auto& invoke = *instruction++;
  const auto& addition = *instruction++;
  const auto& total = *instruction++;
  const auto& one = *instruction++;
  const auto& advance = *instruction++;
  const auto& back = *instruction++;
  const auto& returned = *instruction;
  const auto* start = function.instructions.data();
  const auto& reader_type = function.value_types[element.dst];
  // 求和与索引是循环携带值。其他定义覆盖旧寄存器时不能用本描述重放 getter。
  const auto accesses = ir::AnalyzeRegisterAccesses(function, {});
  const auto definitions = ir::FindRegisterDefinitions(function, accesses);
  if (!HasOnlyLoopCarriedDefinitions(definitions, {sum.dst, index.dst})) {
    return false;
  }
  return std::bit_cast<std::uint64_t>(function.doubles[zero_sum.index]) == 0 &&
         sum.lhs == zero_sum.dst && index.immediate == 0 &&
         ir::IsBuiltinCall(length, Builtin::ArrayLength) && length.lhs == readers.dst &&
         compare.lhs == index.dst && compare.rhs == length.dst && exit.lhs == compare.dst &&
         std::cmp_equal(exit.index, std::distance(start, &returned)) &&
         element.lhs == readers.dst && element.rhs == index.dst && invoke.rhs == element.dst &&
         invoke.index == 0 && UsesCallableLayout(reader_type.kind) && !reader_type.nullable &&
         IsNonNullableDouble(function.value_types[invoke.dst]) && addition.lhs == sum.dst &&
         addition.rhs == invoke.dst && total.dst == sum.dst && total.lhs == addition.dst &&
         one.immediate == 1 && advance.lhs == index.dst && advance.rhs == one.dst &&
         advance.dst == index.dst && std::cmp_equal(back.index, std::distance(start, &compare)) &&
         returned.dst == sum.dst;
}

NativeReactiveRead CountedReaderSum(const FieldTargets& fields, const ir::Function& function) {
  using O = Opcode;
  constexpr std::array shape{
      O::GetField,    O::GetField, O::GetField,     O::LoadInt,   O::AddInt,      O::SetField,
      O::LoadDouble,  O::Move,     O::GetField,     O::LoadInt,   O::BuiltinCall, O::LessInt,
      O::JumpIfFalse, O::GetIndex, O::CallIndirect, O::AddDouble, O::Move,        O::LoadInt,
      O::AddInt,      O::Jump,     O::Return,
  };
  const auto code = std::span(function.instructions);
  if (!HasReactiveReadShape(function, shape)) {
    return {};
  }
  auto instruction = code.begin();
  const auto& capture = *instruction++;
  const auto& counter = *instruction++;
  const auto& count = *instruction++;
  instruction += 2;
  const auto& store = *instruction++;
  const auto loop = std::span(instruction, code.end());
  const auto& readers = loop[2];
  const auto* owner = InlineReadOwner(fields, function.value_types[capture.dst]);
  const auto* counter_owner = InlineReadOwner(fields, function.value_types[counter.dst]);
  if (owner == nullptr || counter_owner == nullptr || !IsPlainReaderField(*owner, counter) ||
      !IsPlainReaderField(*owner, readers) || !IsPlainReaderField(*counter_owner, count) ||
      !IsPlainReaderField(*counter_owner, store) || counter.lhs != capture.dst ||
      readers.lhs != capture.dst || !IsCounterIncrement(code.subspan(2, 4), counter.dst) ||
      owner->fields[counter.index].binding != frontend::BindingKind::Constant ||
      owner->fields[readers.index].binding != frontend::BindingKind::Constant) {
    return {};
  }
  if (!IsOrderedDoubleReaderSum(function, loop)) {
    return {};
  }
  const NativeReactiveRead::CounterSlots counter_slots{
      .object = ir::PhysicalFieldOffset(*owner, counter.index),
      .value = ir::PhysicalFieldOffset(*counter_owner, count.index),
  };
  return {
      .kind = NativeReactiveRead::Kind::CountedReaderSum,
      .slot = ir::PhysicalFieldOffset(*owner, readers.index),
      .declaration = {},
      .operand = std::bit_cast<std::uint64_t>(counter_slots),
  };
}

// 识别融合产生的单次有序加法归约。无法证明操作数、回边或 mapper 时保留完整循环。
NativeReactiveRead GlobalReaderSum(const ir::Program& program, const ir::Function& function) {
  using O = Opcode;
  constexpr std::array shape{
      O::GetGlobal,   O::Move,       O::NewInstance, O::Move,        O::BuiltinCall, O::Move,
      O::BuiltinCall, O::LoadDouble, O::Move,        O::Move,        O::LoadInt,     O::LoadInt,
      O::LoadInt,     O::LessInt,    O::JumpIfFalse, O::GetIndex,    O::Move,        O::Move,
      O::Move,        O::Call,       O::BuiltinCall, O::EqualInt,    O::JumpIfFalse, O::Move,
      O::AddDouble,   O::AddInt,     O::Jump,        O::NewInstance, O::LessInt,     O::JumpIfFalse,
      O::Move,        O::Move,       O::Move,        O::Move,        O::Move,        O::Call,
      O::Return,
  };
  const auto code = std::span(function.instructions);
  if (!HasReactiveReadShape(function, shape)) {
    return {};
  }
  auto instruction = code.begin();
  const auto& array = *instruction++;
  ++instruction;  // 源数组别名。
  const auto& make_mapper = *instruction++;
  ++instruction;  // mapper 别名。
  const auto& length = *instruction++;
  ++instruction;  // 修改检查使用的源数组别名。
  const auto& mutation = *instruction++;
  const auto& initial = *instruction++;
  const auto& start_result = *instruction++;
  const auto& start_first = *instruction++;
  const auto& zero = *instruction++;
  const auto& one = *instruction++;
  const auto& start_index = *instruction++;
  const auto& in_bounds = *instruction++;
  const auto& exit_loop = *instruction++;
  const auto& reader = *instruction++;
  instruction += 3;  // mapper 调用窗口依次装入闭包和当前 reader。
  const auto& mapper = *instruction++;
  const auto& check_mutation = *instruction++;
  const auto& first_test = *instruction++;
  const auto& skip_first = *instruction++;
  const auto& save_first = *instruction++;
  const auto& reduce = *instruction++;
  const auto& advance = *instruction++;
  const auto& repeat = *instruction++;
  const auto& make_reducer = *instruction++;
  const auto& nonempty = *instruction++;
  const auto& skip_reducer = *instruction++;
  ++instruction;  // reducer 的初始值别名。
  const auto& first_argument = *instruction++;
  instruction += 2;  // reducer 调用窗口前两槽。
  const auto& pass_first = *instruction++;
  const auto& call_reducer = *instruction++;
  const auto& returned = *instruction;

  const auto& reducer = program.functions[call_reducer.index];
  const auto global_flags = program.global_flags[array.index];
  if (!ir::IsNullaryDoubleParameterForwarder(program.functions[mapper.index]) ||
      !IsConstantGlobal(global_flags) || reducer.parameter_count != 3 ||
      reducer.instructions.size() != 2 || !ir::CanAnalyzeSynchronousFunction(reducer)) {
    return {};
  }
  const auto& addition = reducer.instructions.front();
  const auto& mapper_closure = program.classes[make_mapper.index].callable;
  const auto& reducer_closure = program.classes[make_reducer.index].callable;
  if (addition.opcode != O::AddDouble || addition.lhs != 1 || addition.rhs != 2 ||
      reducer.instructions.back().opcode != O::Return ||
      reducer.instructions.back().dst != addition.dst || !mapper_closure || !reducer_closure ||
      mapper_closure->function != mapper.index || reducer_closure->function != call_reducer.index ||
      mapper_closure->mode != CallableMode::Closure ||
      reducer_closure->mode != CallableMode::Closure) {
    return {};
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(function, program.functions);
  const auto flow = ir::AnalyzeRegisterFlow(function, accesses);
  const auto position = [&code](const ir::Instruction& target) {
    return static_cast<std::size_t>(std::distance(code.data(), &target));
  };
  const auto from = [&flow, &position](ir::RegisterId reg, const ir::Instruction& definition) {
    return flow.OriginDefinition(reg) == position(definition);
  };
  const auto initial_value = function.doubles[initial.index];
  const auto result = start_result.dst;
  const auto first = start_first.dst;
  const auto index = start_index.dst;
  if (!from(length.lhs, array) || !from(mutation.lhs, array) || !from(reader.lhs, array) ||
      !from(check_mutation.lhs, array) || !from(check_mutation.lhs + 1, mutation) ||
      !ir::IsBuiltinCall(length, Builtin::ArrayLength) ||
      !ir::IsBuiltinCall(mutation, Builtin::ArrayMutation) ||
      !ir::IsBuiltinCall(check_mutation, Builtin::ArrayCheckMutation) ||
      !from(mapper.lhs, make_mapper) || !from(mapper.lhs + 1, reader) ||
      exit_loop.index != position(make_reducer) || skip_first.index != position(reduce) ||
      repeat.index != position(in_bounds) || skip_reducer.index != position(returned) ||
      !from(start_result.lhs, initial) || !from(start_first.lhs, initial) || zero.immediate != 0 ||
      one.immediate != 1 || start_index.immediate != 0 || in_bounds.lhs != index ||
      in_bounds.rhs != length.dst || exit_loop.lhs != in_bounds.dst || reader.rhs != index ||
      first_test.lhs != index || first_test.rhs != zero.dst || skip_first.lhs != first_test.dst ||
      save_first.dst != first || save_first.lhs != mapper.dst || reduce.dst != result ||
      reduce.lhs != result || reduce.rhs != mapper.dst || advance.dst != index ||
      advance.lhs != index || advance.rhs != one.dst || nonempty.lhs != zero.dst ||
      nonempty.rhs != length.dst || skip_reducer.lhs != nonempty.dst ||
      !from(call_reducer.lhs, make_reducer) || !from(call_reducer.lhs + 1, initial) ||
      first_argument.lhs != first || pass_first.lhs != first_argument.dst ||
      call_reducer.lhs + 2 != pass_first.dst || returned.dst != result) {
    return {};
  }
  if (!HasOnlyLoopCarriedDefinitions(flow.definitions, {result, index, first})) {
    return {};
  }
  return {
      .kind = NativeReactiveRead::Kind::GlobalReaderSum,
      .slot = array.index,
      .declaration = {},
      .operand = std::bit_cast<std::uint64_t>(initial_value),
  };
}

NativeReactiveRead GlobalSignalSum(const ir::Program& program,
                                   const FieldTargets& fields,
                                   const ir::Function& function) {
  using O = Opcode;
  constexpr std::array shape{
      O::LoadDouble,  O::Move,     O::GetGlobal, O::LoadInt, O::BuiltinCall, O::LessInt,
      O::JumpIfFalse, O::GetIndex, O::Move,      O::LoadInt, O::LoadInt,     O::BuiltinCall,
      O::AddDouble,   O::Move,     O::LoadInt,   O::AddInt,  O::Jump,        O::Return,
  };
  const auto code = std::span(function.instructions);
  if (!HasReactiveReadShape(function, shape)) {
    return {};
  }
  auto instruction = code.begin();
  const auto& initial = *instruction++;
  const auto& sum = *instruction++;
  const auto& array = *instruction++;
  const auto& index = *instruction++;
  const auto& length = *instruction++;
  const auto loop_head = static_cast<std::size_t>(instruction - code.begin());
  const auto& compare = *instruction++;
  const auto& exit = *instruction++;
  const auto& element = *instruction++;
  const auto& receiver = *instruction++;
  const auto& declaration = *instruction++;
  const auto& slot = *instruction++;
  const auto& read = *instruction++;
  const auto& add = *instruction++;
  const auto& total = *instruction++;
  const auto& one = *instruction++;
  const auto& advance = *instruction++;
  const auto& repeat = *instruction++;
  const auto& returned = *instruction;

  using Kind = frontend::TypeDescriptor::Kind;
  const auto& array_type = function.value_types[array.dst];
  const auto& element_type = function.value_types[element.dst];
  const auto flags = program.global_flags[array.index];
  if (array_type.kind != Kind::Array || array_type.nullable ||
      element_type.value_layout != nullptr || InlineReadOwner(fields, element_type) == nullptr ||
      !IsConstantGlobal(flags) || !IsNonNullableDouble(function.value_types[read.dst])) {
    return {};
  }
  if (std::bit_cast<std::uint64_t>(function.doubles[initial.index]) != 0 ||
      sum.lhs != initial.dst || index.immediate != 0 ||
      !ir::IsBuiltinCall(length, Builtin::ArrayLength) || length.lhs != array.dst ||
      compare.lhs != index.dst || compare.rhs != length.dst || exit.lhs != compare.dst ||
      exit.index != code.size() - 1 || element.lhs != array.dst || element.rhs != index.dst ||
      receiver.lhs != element.dst || !ir::IsBuiltinCall(read, Builtin::ReactiveReadField) ||
      read.lhs != receiver.dst || declaration.dst != read.lhs + 1 || slot.dst != read.lhs + 2 ||
      add.lhs != sum.dst || add.rhs != read.dst || total.dst != sum.dst || total.lhs != add.dst ||
      one.immediate != 1 || advance.dst != index.dst || advance.lhs != index.dst ||
      advance.rhs != one.dst || repeat.index != loop_head || returned.dst != sum.dst) {
    return {};
  }
  const auto definitions = ir::FindRegisterDefinitions(
      function, ir::AnalyzeRegisterAccesses(function, program.functions));
  if (!HasOnlyLoopCarriedDefinitions(definitions, {sum.dst, index.dst})) {
    return {};
  }
  return {
      .kind = NativeReactiveRead::Kind::GlobalSignalSum,
      .slot = static_cast<std::uint32_t>(slot.immediate),
      .declaration = {.value = std::bit_cast<std::uint64_t>(declaration.immediate)},
      .operand = array.index,
  };
}

bool CanPlanReactiveRead(const ir::Program& program, const ir::Function& function) {
  const auto code = std::span(function.instructions);
  const auto& signature = function.signature;
  return program.native_mode == NativeProgramMode::Closed && function.parameter_count == 1 &&
         signature && signature->hidden_parameters == 1 && !signature->receiver &&
         signature->parameters.empty() && UsesCallableLayout(function.value_types.front().kind) &&
         ir::CanAnalyzeSynchronousFunction(function) && code.size() >= 3 &&
         code.back().opcode == Opcode::Return;
}

NativeReactiveRead PlanReactiveRead(const ir::Program& program,
                                    const FieldTargets& fields,
                                    const ir::Function& function) {
  if (!CanPlanReactiveRead(program, function)) {
    return {};
  }
  const auto code = std::span(function.instructions);
  const auto& capture = code.front();
  if (capture.opcode == Opcode::GetGlobal) {
    return GlobalReaderSum(program, function);
  }
  if (capture.opcode == Opcode::LoadDouble) {
    return GlobalSignalSum(program, fields, function);
  }
  if (!IsReceiverCapture(capture)) {
    return {};
  }
  if (const auto array_element = ComputedArrayElement(function);
      array_element.kind != NativeReactiveRead::Kind::None) {
    return array_element;
  }
  const auto forward = ForwardedReactiveRead(fields, function);
  if (forward.kind != NativeReactiveRead::Kind::None) {
    return forward;
  }
  const auto watch = CountedWatchRead(program, fields, function);
  if (watch.kind != NativeReactiveRead::Kind::None) {
    return watch;
  }
  const auto sum = CountedReaderSum(fields, function);
  if (sum.kind != NativeReactiveRead::Kind::None) {
    return sum;
  }
  const auto repeated = RepeatedSignalSum(function);
  return repeated.kind != NativeReactiveRead::Kind::None ? repeated : SingleReactiveRead(function);
}

std::uint32_t FunctionFlags(const ir::Function& function) {
  std::uint32_t flags = function.is_async ? runtime::kNativeAsyncFunction : 0;
  if (function.is_generated_constructor) {
    flags |= runtime::kNativeGeneratedConstructor;
  }
  if (function.visibility == frontend::Visibility::Private) {
    flags |= runtime::kNativePrivateFunction;
  }
  if (function.is_exported) {
    flags |= runtime::kNativeExportedFunction;
  }
  if (function.return_type.kind == frontend::TypeDescriptor::Kind::Enum) {
    flags |= runtime::kNativeEnumResult;
  }
  if (function.return_type.kind == frontend::TypeDescriptor::Kind::Class &&
      function.return_type.name == ir::kComputedCellName) {
    flags |= runtime::kNativeComputedStorageResult;
  }
  return flags;
}

}  // namespace

bool IsForwardedComputedGetter(const ir::Program& program,
                               const FieldTargets& fields,
                               std::size_t function) {
  const auto& getter = program.functions[function];
  return IsNonNullableDouble(getter.return_type) && CanPlanReactiveRead(program, getter) &&
         ForwardedReactiveRead(fields, getter).kind == NativeReactiveRead::Kind::ForwardedField;
}

class NativeImageBuilder final {
 public:
  explicit NativeImageBuilder(const ir::Program& program)
      : program_(&program),
        data_(std::make_shared<NativeImageData>()),
        fields_{.declarations = {}, .classes = IndexClasses(program.classes)} {
    for (const auto& declaration : program.declarations) {
      declarations_.emplace(declaration.identity, &declaration);
    }
  }

  std::shared_ptr<NativeImageData> Build();

 private:
  template <class T>
  runtime::NativeTable<T> Copy(std::span<const T> values) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (values.empty()) {
      return {};
    }
    auto* storage = data_->storage_.Allocate(values.size_bytes(), alignof(T));
    std::memcpy(storage, values.data(), values.size_bytes());
    return {.data = static_cast<const T*>(storage), .size = values.size()};
  }

  template <class T>
  runtime::NativeTable<T> Copy(const std::vector<T>& values) {
    return Copy(std::span(values));
  }

  template <class T>
  const T* Record(const T& value) {
    return Copy(std::span(&value, 1)).data;
  }

  runtime::NativeText Text(std::string_view text) {
    if (const auto found = texts_.find(text); found != texts_.end()) {
      return found->second;
    }
    const auto bytes = Copy(std::span(text));
    const runtime::NativeText result{.data = bytes.data, .size = bytes.size};
    texts_.emplace(result.text(), result);
    return result;
  }

  runtime::NativeTable<runtime::NativeText> Texts(const std::vector<std::string>& texts) {
    std::vector<runtime::NativeText> values;
    values.reserve(texts.size());
    for (const auto& text : texts) {
      values.push_back(Text(text));
    }
    return Copy(values);
  }

  runtime::NativeTable<runtime::NativeStringDescription> Strings(
      const std::vector<std::string>& texts) {
    std::vector<runtime::NativeStringDescription> values;
    values.reserve(texts.size());
    for (const auto& text : texts) {
      values.push_back(
          {.bytes = Text(text), .code_points = static_cast<std::uint32_t>(Utf8Length(text))});
    }
    return Copy(values);
  }

  runtime::NativeClassDescription Class(std::size_t index);
  runtime::NativeSignatureDescription Signature(const layout::Signature& source);
  runtime::NativeTable<runtime::NativeCallParameter> CallParameters(const CallSignature& source);
  runtime::NativeFunctionDescription Function(const ir::Function& function);
  void BuildFunctions(runtime::NativeImage& image);
  runtime::NativeAttributeValue AttributeField(const reflection::AttributeValue& field);
  const runtime::NativeFunctionDependencies* Dependencies(const ir::Function& function);
  runtime::NativeTable<runtime::NativeDependencyBlock> Blocks(const ir::Function& function);
  void Reflection();
  [[nodiscard]] DeclarationId LexicalClass(DeclarationId owner) const;

  const ir::Program* program_;
  std::shared_ptr<NativeImageData> data_;
  FieldTargets fields_;
  absl::flat_hash_map<DeclarationId, const ir::Declaration*> declarations_;
  absl::flat_hash_map<std::string_view, runtime::NativeText> texts_;
};

runtime::NativeClassDescription NativeImageBuilder::Class(std::size_t index) {
  const auto& type = program_->layouts.classes.at(index);
  const auto& source = program_->classes.at(index);
  auto targets = std::span(source.dispatch_targets);
  // selector 编号保持不变；不为声明较晚的方法或闭包保留前置空槽。
  while (!targets.empty() && targets.back() == kInvalidFunctionTarget) {
    targets = targets.first(targets.size() - 1U);
  }
  const auto first = std::ranges::find_if(
      targets, [](std::uint32_t target) { return target != kInvalidFunctionTarget; });
  const auto prefix = targets.empty() ? 0U : static_cast<std::size_t>(first - targets.begin());
  targets = targets.subspan(prefix);
  std::vector<runtime::NativeFieldDescription> fields;
  fields.reserve(source.fields.size());
  for (const auto& field : source.fields) {
    fields.push_back({
        .declaration = field.declaration,
        .type = field.type,
        .flags =
            (field.visibility == frontend::Visibility::Private ? runtime::kNativePrivateField
                                                               : 0U) |
            (field.binding == frontend::BindingKind::Constant ? runtime::kNativeConstantField
                                                              : 0U) |
            (field.reactivity == frontend::Reactivity::Signal ? runtime::kNativeSignalField : 0U) |
            (field.reactivity == frontend::Reactivity::Computed ? runtime::kNativeComputedField
                                                                : 0U) |
            (field.default_location ? runtime::kNativeFieldHasDefault : 0U),
        .initializer = field.initializer,
        .default_location = field.default_location.value_or(SourceLocation{}),
    });
  }
  return {
      .name = Text(type.name),
      .native_key = Text(type.native_key),
      .native_contract = Text(type.native_contract),
      .reference_fields = Copy(type.reference_fields),
      .interfaces = Copy(type.interfaces),
      .dispatch_targets = Copy(std::span<const std::uint32_t>(targets)),
      .first_selector = static_cast<std::uint32_t>(prefix),
      .field_count = type.field_count,
      .kind = static_cast<std::uint32_t>(type.kind),
      .callable_function = type.callable ? type.callable->function : runtime::kNoNativeIndex,
      .callable_mode = type.callable ? static_cast<std::uint32_t>(type.callable->mode) : 0,
      .callable_type = type.callable_type.value_or(runtime::kNoNativeIndex),
      .declaration = source.declaration,
      .fields = Copy(fields),
      .base_class = source.base_class,
      .constructor = source.constructor,
      .enum_members = Texts(source.enum_members),
      .value_slots = Copy(type.value_slots),
      .shared_callable_slot = type.shared_callable_slot.value_or(runtime::kNoNativeIndex),
  };
}

runtime::NativeSignatureDescription NativeImageBuilder::Signature(const layout::Signature& source) {
  const auto describe_optional = [](const auto& type) {
    return type ? Describe(*type) : runtime::NativeTypeDescription{};
  };
  std::vector<runtime::NativeSignatureParameter> parameters;
  parameters.reserve(source.parameters.size());
  for (const auto& parameter : source.parameters) {
    parameters.push_back({
        .type = Describe(parameter.type),
        .flags = ParameterFlags(parameter),
    });
  }
  const auto& result = source.result;
  const auto& narrowed = source.narrowed_parameter;
  const auto& false_narrowed = source.false_narrowed_parameter;
  return {
      .name = Text(source.name),
      .parameters = Copy(parameters),
      .result = describe_optional(result),
      .has_result = static_cast<std::uint32_t>(result.has_value()),
      .narrowed_parameter = describe_optional(narrowed),
      .has_narrowed_parameter = static_cast<std::uint32_t>(narrowed.has_value()),
      .false_narrowed_parameter = describe_optional(false_narrowed),
      .has_false_narrowed_parameter = static_cast<std::uint32_t>(false_narrowed.has_value()),
  };
}

DeclarationId NativeImageBuilder::LexicalClass(DeclarationId owner) const {
  auto declaration = declarations_.find(owner);
  while (declaration != declarations_.end()) {
    if (declaration->second->kind == DeclarationKind::Class) {
      return owner;
    }
    owner = declaration->second->owner;
    declaration = declarations_.find(owner);
  }
  return {};
}

runtime::NativeTable<runtime::NativeDependencyBlock> NativeImageBuilder::Blocks(
    const ir::Function& function) {
  const auto graph = ir::BuildFlowGraph(function);
  std::vector<runtime::NativeDependencyBlock> blocks;
  blocks.reserve(graph.blocks.size());
  for (const auto& block : graph.blocks) {
    std::vector<std::uint32_t> successors;
    successors.reserve(block.successors.size());
    for (const auto successor : block.successors) {
      successors.push_back(static_cast<std::uint32_t>(successor));
    }
    blocks.push_back({
        .begin = static_cast<std::uint32_t>(block.begin),
        .end = static_cast<std::uint32_t>(block.end),
        .successors = Copy(successors),
    });
  }
  return Copy(blocks);
}

const runtime::NativeFunctionDependencies* NativeImageBuilder::Dependencies(
    const ir::Function& function) {
  if (program_->native_mode != NativeProgramMode::Reloadable) {
    return nullptr;
  }
  std::vector<DeclarationId> fields;
  std::vector<DeclarationId> globals;
  std::vector<std::uint32_t> versions;
  std::vector<runtime::NativeConstructionDescription> constructions;
  std::vector<runtime::NativeBindingDependency> bindings;
  std::vector<std::uint32_t> field_positions;
  std::vector<std::uint32_t> global_positions;
  std::vector<std::uint32_t> version_positions;
  std::vector<std::uint32_t> construction_positions;
  std::vector<std::uint32_t> binding_positions;
  if (function.json_decode_plan) {
    for (const auto node : ir::JSONDecodeClosure(*program_, *function.json_decode_plan)) {
      const auto target = program_->json_decode_plans.at(node).constructor;
      if (target != kInvalidFunctionTarget) {
        versions.push_back(target);
        version_positions.push_back(static_cast<std::uint32_t>(function.instructions.size() - 2));
      }
    }
  }
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions.at(index);
    const auto position = static_cast<std::uint32_t>(index);
    if (instruction.field_declaration) {
      fields.push_back(*instruction.field_declaration);
      field_positions.push_back(position);
    }
    if (instruction.opcode == Opcode::GetGlobal || instruction.opcode == Opcode::SetGlobal) {
      globals.push_back(program_->global_declarations.at(instruction.index));
      global_positions.push_back(position);
    }
    if (instruction.opcode == Opcode::NewInstance) {
      const auto callable = program_->classes.at(instruction.index).callable;
      if (callable && callable->mode != CallableMode::VirtualMethod &&
          program_->functions.at(callable->function).identity.local != 0) {
        versions.push_back(callable->function);
        version_positions.push_back(position);
      }
    }
    if (const auto target = BindingTarget(*program_, instruction)) {
      bindings.push_back(
          {.target = *target, .receiver = instruction.binding_receiver.value_or(DeclarationId{})});
      binding_positions.push_back(position);
    }
    if (instruction.construction && instruction.construction->generated) {
      const auto& construction = *instruction.construction;
      constructions.push_back({.type = construction.type, .supplied = Copy(construction.supplied)});
      construction_positions.push_back(position);
    }
  }
  auto positions = std::move(field_positions);
  for (const auto* group :
       {&global_positions, &version_positions, &construction_positions, &binding_positions}) {
    positions.insert(positions.end(), group->begin(), group->end());
  }
  return Record(runtime::NativeFunctionDependencies{
      .fields = Copy(fields),
      .globals = Copy(globals),
      .versions = Copy(versions),
      .constructions = Copy(constructions),
      .lexical_class = LexicalClass(function.identity.declaration),
      .bindings = Copy(bindings),
      .types = Copy(function.type_dependencies),
      .positions = Copy(positions),
      .blocks = Blocks(function),
  });
}

runtime::NativeTable<runtime::NativeCallParameter> NativeImageBuilder::CallParameters(
    const CallSignature& source) {
  std::vector<runtime::NativeCallParameter> parameters;
  parameters.reserve(source.parameters.size());
  for (const auto& parameter : source.parameters) {
    parameters.push_back({
        .name = Text(parameter.name),
        .type = parameter.type,
        .flags = ParameterFlags(parameter) |
                 (parameter.has_default ? runtime::kNativeDefaultParameter : 0U),
    });
  }
  return Copy(parameters);
}

runtime::NativeFunctionDescription NativeImageBuilder::Function(const ir::Function& function) {
  runtime::NativeFunctionDescription result{
      .name = Text(function.name),
      .native_symbol = Text(function.native_symbol),
      .parameters = {},
      .locations = {},
      .parameter_count = function.parameter_count,
      .flags = FunctionFlags(function),
      .identity = function.identity,
      .dependencies = Dependencies(function),
  };
  const auto reactive_read = PlanReactiveRead(*program_, fields_, function);
  if (reactive_read.kind != NativeReactiveRead::Kind::None) {
    result.reactive_read = Record(reactive_read);
  }
  if (function.signature) {
    const auto& signature = *function.signature;
    result.flags |= runtime::kNativeTypedFunction;
    result.hidden_parameters = signature.hidden_parameters;
    result.receiver_type = signature.receiver.value_or(runtime::kNoNativeIndex);
    result.result_type = signature.result.value_or(runtime::kNoNativeIndex);
    result.parameters = CallParameters(signature);
  }
  std::vector<SourceLocation> locations;
  locations.reserve(function.instructions.size() + 1);
  if (!function.native_symbol.empty()) {
    locations.push_back(function.location);
  }
  for (const auto& instruction : function.instructions) {
    locations.push_back(instruction.location);
  }
  result.locations = Copy(locations);
  return result;
}

void NativeImageBuilder::BuildFunctions(runtime::NativeImage& image) {
  auto& functions = data_->functions_;
  functions.reserve(program_->functions.size());
  std::vector<std::uint32_t> imports;
  for (const auto& function : program_->functions) {
    if (!function.native_symbol.empty()) {
      imports.push_back(static_cast<std::uint32_t>(functions.size()));
    }
    functions.push_back(Function(function));
  }
  image.functions = {.data = functions.data(), .size = functions.size()};
  image.imported_functions = Copy(imports);
}

std::shared_ptr<NativeImageData> NativeImageBuilder::Build() {
  auto& image = data_->image_;
  const auto& layouts = program_->layouts;
  image.abi_identity = Text(runtime::kNativeBuildIdentity);
  image.target = Text(runtime::NativeTargetIdentity());
  image.interfaces = Texts(layouts.interfaces);
  std::vector<runtime::NativeClassDescription> classes;
  classes.reserve(program_->classes.size());
  for (std::size_t index = 0; index < program_->classes.size(); ++index) {
    classes.push_back(Class(index));
  }
  image.classes = Copy(classes);
  std::vector<runtime::NativeArrayDescription> arrays;
  arrays.reserve(layouts.arrays.size());
  for (const auto& array : layouts.arrays) {
    arrays.push_back({
        .name = Text(array.name),
        .element = Describe(array.element),
        .record_fields = array.record_fields,
    });
  }
  image.arrays = Copy(arrays);
  std::vector<runtime::NativeCollectionDescription> collections;
  collections.reserve(layouts.collections.size());
  for (const auto& collection : layouts.collections) {
    collections.push_back({
        .name = Text(collection.name),
        .key = Describe(collection.key),
        .value = collection.value ? Describe(*collection.value) : runtime::NativeTypeDescription{},
        .has_value = static_cast<std::uint32_t>(collection.value.has_value()),
    });
  }
  image.collections = Copy(collections);
  std::vector<runtime::NativeSignatureDescription> signatures;
  signatures.reserve(layouts.signatures.size());
  for (const auto& signature : layouts.signatures) {
    signatures.push_back(Signature(signature));
  }
  image.signatures = Copy(signatures);
  std::vector<runtime::NativeTypeDescription> types;
  types.reserve(layouts.types.size());
  for (const auto& type : layouts.types) {
    types.push_back(Describe(type));
  }
  image.types = Copy(types);
  image.array_types = Copy(layouts.array_types);
  image.collection_types = Copy(layouts.collection_types);
  image.strings = Strings(program_->strings);
  image.source_paths = Texts(program_->source_paths);
  BuildFunctions(image);
  std::vector<runtime::NativeMemberDescription> members;
  members.reserve(program_->members.size());
  for (const auto& member : program_->members) {
    members.push_back({
        .name = Text(member.name),
        .receiver_type = member.receiver_type,
        .target = member.target,
        .type = member.type.value_or(runtime::kNoNativeIndex),
        .setter = member.setter.value_or(runtime::kNoNativeIndex),
        .kind = static_cast<std::uint32_t>(member.kind),
        .read_only = member.is_read_only ? 1U : 0U,
    });
  }
  image.members = Copy(members);
  image.global_initializers = Copy(program_->global_initializers);
  image.revision = program_->revision;
  image.source_texts = Texts(program_->source_texts);
  std::vector<runtime::NativeDeclarationDescription> declarations;
  declarations.reserve(program_->declarations.size());
  for (const auto& declaration : program_->declarations) {
    declarations.push_back({
        .identity = declaration.identity,
        .owner = declaration.owner,
        .kind = static_cast<std::uint32_t>(declaration.kind),
        .name = Text(declaration.name),
        .type_parameters = Texts(declaration.type_parameters),
        .enum_members = Texts(declaration.enum_members),
        .generic_signature = Text(declaration.generic_signature),
        .definition = declaration.definition,
    });
  }
  image.declarations = Copy(declarations);
  image.interface_declarations = Copy(program_->interface_declarations);
  image.global_declarations = Copy(program_->global_declarations);
  image.selector_declarations = Copy(program_->selector_declarations);
  image.native_mode = static_cast<std::uint32_t>(program_->native_mode);
  image.global_flags = Copy(program_->global_flags);
  std::vector<runtime::NativeJSONDecodePlan> json_plans;
  const auto& plans = program_->json_decode_plans;
  for (const auto& plan : plans) {
    std::vector<runtime::NativeJSONDecodeParameter> parameters;
    std::uint32_t reference_parameters = 0;
    bool scalar_parameters = plan.kind == JSONDecodeKind::Class;
    parameters.reserve(plan.parameters.size());
    for (const auto& parameter : plan.parameters) {
      auto node = parameter.node;
      while (plans[node].kind == JSONDecodeKind::Nullable) {
        node = plans[node].element;
      }
      const auto kind = plans[node].kind;
      const auto [validation_mask, validation_tag] = ScalarValidationTag(kind);
      scalar_parameters = scalar_parameters && validation_mask != 0;
      reference_parameters += static_cast<std::uint32_t>(kind == JSONDecodeKind::String);
      parameters.push_back({
          .name = Text(parameter.name),
          .node = parameter.node,
          .optional = static_cast<std::uint8_t>(parameter.optional),
          .validation_mask = validation_mask,
          .validation_tag = validation_tag,
          .nullable = static_cast<std::uint8_t>(node != parameter.node),
      });
    }
    std::vector<std::uint32_t> lookup(std::bit_ceil(parameters.size() * 2));
    const auto mask = lookup.size() - 1;
    for (std::uint32_t index = 0; index < parameters.size(); ++index) {
      auto slot = JSONFieldHash(parameters[index].name.text()) & mask;
      while (lookup[slot] != 0) {
        slot = (slot + 1) & mask;
      }
      lookup[slot] = index + 1;
    }
    json_plans.push_back({
        .name = Text(plan.name),
        .parameters = Copy(parameters),
        .parameter_lookup = Copy(lookup),
        .kind = plan.kind,
        .type = plan.type,
        .element = plan.element,
        .constructor = plan.constructor,
        .scalar_parameters = static_cast<std::uint32_t>(scalar_parameters),
        .reference_parameters = reference_parameters,
    });
  }
  image.json_decode_plans = Copy(json_plans);
  Reflection();
  return std::move(data_);
}

runtime::NativeAttributeValue NativeImageBuilder::AttributeField(
    const reflection::AttributeValue& field) {
  runtime::NativeAttributeValue value{.type = field.type, .payload = 0, .text = {}};
  std::visit(
      [&](const auto& scalar) {
        using T = std::decay_t<decltype(scalar)>;
        if constexpr (std::is_same_v<T, std::string>) {
          value.kind = static_cast<std::uint32_t>(runtime::NativeAttributeValueKind::String);
          value.text = Text(scalar);
        } else if constexpr (std::is_same_v<T, double>) {
          value.kind = static_cast<std::uint32_t>(runtime::NativeAttributeValueKind::Double);
          value.payload = std::bit_cast<std::uint64_t>(scalar);
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
          value.kind = static_cast<std::uint32_t>(runtime::NativeAttributeValueKind::Integer);
          value.payload = std::bit_cast<std::uint64_t>(scalar);
        } else if constexpr (std::is_same_v<T, bool>) {
          value.kind = static_cast<std::uint32_t>(runtime::NativeAttributeValueKind::Boolean);
          value.payload = static_cast<std::uint64_t>(scalar);
        }
      },
      field.value);
  return value;
}

void NativeImageBuilder::Reflection() {
  const auto& layouts = program_->layouts;
  const auto argument_keys = [&](const auto& arguments) {
    std::vector<std::string> keys;
    keys.reserve(arguments.size());
    for (const auto argument : arguments) {
      keys.push_back(argument == runtime::kNoNativeIndex
                         ? "void"
                         : layout::TypeKey(layouts, layouts.types.at(argument)));
    }
    return keys;
  };
  using TypeOrder = std::tuple<std::string, std::string, std::vector<std::string>, std::size_t>;
  std::vector<TypeOrder> types;
  for (std::size_t index = 0; index < program_->reflection_types.size(); ++index) {
    const auto& type = program_->reflection_types.at(index);
    types.emplace_back(type.module, type.name, argument_keys(type.arguments), index);
  }
  std::ranges::sort(types);
  absl::flat_hash_map<std::uint32_t, std::size_t> type_order;
  std::vector<runtime::NativeReflectionType> reflection_types;
  for (const auto& order : types) {
    const auto& type = program_->reflection_types.at(std::get<3>(order));
    type_order.emplace(type.type, reflection_types.size());
    reflection_types.push_back({
        .type = type.type,
        .module = Text(type.module),
        .name = Text(type.name),
        .arguments = Copy(type.arguments),
        .base = type.base,
        .interfaces = Copy(type.interfaces),
        .flags = type.flags,
    });
  }
  data_->image_.reflection_types = Copy(reflection_types);
  using MemberOrder = std::tuple<std::string, std::vector<std::string>, std::size_t>;
  std::vector<MemberOrder> members;
  for (std::size_t index = 0; index < program_->reflection_members.size(); ++index) {
    const auto& member = program_->reflection_members.at(index);
    members.emplace_back(member.name, argument_keys(member.type_arguments), index);
  }
  std::ranges::sort(members);
  std::vector<runtime::NativeReflectionMember> reflection_members;
  for (const auto& order : members) {
    const auto& member = program_->reflection_members.at(std::get<2>(order));
    auto target = member.target;
    if (member.kind == reflection::MemberKind::Field && (member.flags & reflection::kStatic) == 0) {
      const auto& owner = program_->classes[program_->layouts.types[member.declaring_type].index];
      if (owner.kind != ir::Class::Kind::Struct) {
        target = ir::PhysicalFieldOffset(owner, target);
      }
    }
    reflection_members.push_back({
        .declaration = member.declaration,
        .declaring_type = member.declaring_type,
        .name = Text(member.name),
        .kind = static_cast<std::uint32_t>(member.kind),
        .flags = member.flags,
        .type = member.type,
        .target = target,
        .getter = member.getter,
        .setter = member.setter,
        .parameters = CallParameters(member.signature),
        .type_arguments = Copy(member.type_arguments),
    });
  }
  data_->image_.reflection_members = Copy(reflection_members);
  absl::flat_hash_map<DeclarationId, const MemberOrder*> attribute_targets;
  for (const auto& order : members) {
    const auto& member = program_->reflection_members.at(std::get<2>(order));
    attribute_targets.emplace(member.declaration, &order);
  }
  using AttributeOrder =
      std::tuple<std::size_t, std::string, std::vector<std::string>, std::size_t>;
  std::vector<AttributeOrder> annotation_order;
  for (std::size_t index = 0; index < program_->attributes.size(); ++index) {
    const auto& attribute = program_->attributes.at(index);
    if (const auto found = attribute_targets.find(attribute.target);
        found != attribute_targets.end()) {
      const auto& order = *found->second;
      const auto& member = program_->reflection_members.at(std::get<2>(order));
      annotation_order.emplace_back(type_order.at(member.declaring_type), member.name,
                                    std::get<1>(order), index);
    } else {
      annotation_order.emplace_back(types.size(), "", std::vector<std::string>{}, index);
    }
  }
  std::ranges::sort(annotation_order);
  std::vector<runtime::NativeAttribute> attributes;
  for (const auto& order : annotation_order) {
    const auto& attribute = program_->attributes.at(std::get<3>(order));
    std::vector<runtime::NativeAttributeValue> fields;
    fields.reserve(attribute.fields.size());
    for (const auto& field : attribute.fields) {
      fields.push_back(AttributeField(field));
    }
    attributes.push_back(
        {.target = attribute.target, .type = attribute.type, .fields = Copy(fields)});
  }
  data_->image_.attributes = Copy(attributes);
}

void NativeImageData::RequireReflectionReceiverLayout(std::size_t function) {
  functions_[function].flags |= runtime::kNativeReflectionReceiverLayout;
}

void NativeImageData::BindInlineScalarCallback(std::size_t function,
                                               runtime::NativeInlineScalarOperand operand) {
  auto& description = functions_[function];
  description.flags |= runtime::kNativeInlineScalarCallback;
  if (operand.from_cell) {
    description.flags |= runtime::kNativeScalarCallbackReadsCell;
  }
  description.scalar_operand = operand.bits;
  description.scalar_capture = operand.capture;
}

void NativeImageData::BindEntries(
    std::span<const runtime::NativeEntry> entries,
    std::span<const runtime::NativeNullaryEntry> nullary_entries,
    std::span<const runtime::NativeReflectionEntry> reflection_entries,
    std::span<const runtime::NativeTypedEntry> typed_entries,
    std::span<const runtime::NativeIntegerCallback> callbacks) {
  for (std::size_t index = 0; index < functions_.size(); ++index) {
    auto& function = functions_.at(index);
    function.entry = entries[index];
    function.nullary_entry = nullary_entries[index];
    function.reflection_entry = reflection_entries[index];
    function.typed_entry = typed_entries[index];
    function.integer_callback = callbacks[index];
  }
}

std::shared_ptr<NativeImageData> DescribeNativeImage(const ir::Program& program) {
  return NativeImageBuilder(program).Build();
}

}  // namespace vela::compiler::native
