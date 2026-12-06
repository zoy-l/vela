#include "compiler/native/function_emitter.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

#include <llvm/IR/BasicBlock.h>

#include "base/builtin.h"
#include "base/opcode.h"
#include "base/type_kind.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"

namespace vela::compiler::native {
namespace {

constexpr std::size_t kMaximumReadLoopInstructions = 64;
constexpr std::size_t kMinimumReadLoopInstructions = 10;
constexpr std::size_t kMaximumLoopUpdateInstructions = 6;

struct LoopUpdate final {
  const ir::Instruction* operation;
  ir::RegisterId target;
};

std::optional<LoopUpdate> MatchUpdate(std::span<const ir::Instruction> code,
                                      std::size_t& position,
                                      Opcode opcode) {
  const auto& assignment = code[position--];
  const auto& operation = assignment.opcode == Opcode::Move ? code[position--] : assignment;
  if (operation.opcode != opcode ||
      (assignment.opcode == Opcode::Move && assignment.lhs != operation.dst)) {
    return std::nullopt;
  }
  return LoopUpdate{.operation = &operation, .target = assignment.dst};
}

bool IsStableReadInstruction(const ir::Instruction& instruction) {
  switch (instruction.opcode) {
    case Opcode::GetField:
      // 闭包值槽不可重绑。可变捕获还需读取另一个对象，不能提升到首次迭代。
      return instruction.lhs == 0 && !instruction.field_declaration && !instruction.inline_value;
    case Opcode::LoadInt:
    case Opcode::LoadBool:
    case Opcode::LoadDouble:
    case Opcode::Move:
    case Opcode::ModInt:
    case Opcode::BitAndInt:
    case Opcode::EqualInt:
    case Opcode::NotEqualInt:
    case Opcode::LessInt:
    case Opcode::Jump:
    case Opcode::JumpIfFalse:
      return true;
    case Opcode::BuiltinCall:
      return ir::IsBuiltinCall(instruction, Builtin::ReactiveReadField) ||
             ir::IsBuiltinCall(instruction, Builtin::ReactiveReadComputedField) ||
             ir::IsBuiltinCall(instruction, Builtin::NumericToInt);
    default:
      return false;
  }
}

struct ReadLoopBody final {
  std::size_t begin;
  std::size_t end;
  ir::RegisterId induction;
  ir::RegisterId sum;
  ir::RegisterId sum_operand;
};

bool HasFrozenReactiveOperands(const ir::Program& program,
                               const ir::Function& function,
                               const ir::RegisterFlow& flow,
                               const ir::Instruction& instruction) {
  const bool signal = ir::IsBuiltinCall(instruction, Builtin::ReactiveReadField);
  if (!signal && !ir::IsBuiltinCall(instruction, Builtin::ReactiveReadComputedField)) {
    return true;
  }
  const auto& type = function.value_types[instruction.lhs];
  if (type.kind != Kind::Class || type.nullable || type.value_layout != nullptr ||
      type.name == ir::kSignalCellName) {
    return false;
  }
  const auto offset = flow.OriginDefinition(instruction.lhs + 2);
  return offset && function.instructions[*offset].opcode == Opcode::LoadInt &&
         std::ranges::any_of(program.classes, [&type](const ir::Class& owner) {
           return owner.name == type.name && owner.kind == ir::Class::Kind::Instance &&
                  !owner.callable;
         });
}

bool HasStableOperands(const ir::Instruction& instruction,
                       const ir::RegisterAccess& access,
                       const ir::RegisterFlow& flow,
                       ReadLoopBody body,
                       std::size_t index) {
  bool stable = true;
  ir::ForEachUse(instruction, access, [&](ir::RegisterId reg) {
    const auto& definitions = flow.definitions[reg];
    stable &= reg != body.induction && reg != body.sum && reg != body.sum_operand &&
              (!definitions.last || *definitions.last < index);
  });
  ir::ForEachDefinition(instruction, access, [&](ir::RegisterId reg) {
    const auto& definitions = flow.definitions[reg];
    stable &= reg != 0 && reg != body.induction && reg != body.sum && reg != body.sum_operand &&
              *definitions.first >= body.begin;
  });
  return stable;
}

bool IsStableReadBody(const ir::Program& program,
                      const ir::Function& function,
                      std::span<const ir::RegisterAccess> accesses,
                      const ir::RegisterFlow& flow,
                      ReadLoopBody body) {
  // 每条路径最多调用一个 computed。第一次读取得到当前缓存，后续迭代没有其他调用
  // 能先使该缓存失效。正常路径的分支全向前，且必须到达同一加法。
  const auto code = std::span(function.instructions);
  std::array<unsigned, kMaximumReadLoopInstructions> computed_reads{};
  for (auto index = body.begin; index < body.end; ++index) {
    const auto& instruction = code[index];
    if (!IsStableReadInstruction(instruction) ||
        !HasStableOperands(instruction, accesses[index], flow, body, index) ||
        !HasFrozenReactiveOperands(program, function, flow, instruction)) {
      return false;
    }
    const auto reads =
        computed_reads[index] +
        static_cast<unsigned>(ir::IsBuiltinCall(instruction, Builtin::ReactiveReadComputedField));
    if (reads > 1) {
      return false;
    }
    if (IsJumpOpcode(instruction.opcode)) {
      const auto target = instruction.index;
      if (target <= index || target > body.end) {
        return false;
      }
      computed_reads[target] = std::max(computed_reads[target], reads);
      if (instruction.opcode == Opcode::Jump) {
        continue;
      }
    }
    computed_reads[index + 1] = std::max(computed_reads[index + 1], reads);
  }
  return computed_reads[body.end] == 1;
}

}  // namespace

void FunctionEmitter::PlanRepeatedReactiveLoop() {
  const auto code = std::span(source_.instructions);
  if (!IsClosedLinkedProgram(program_.native_mode, placement_) || roots_.debug_values ||
      source_.parameter_count != 1 || !UsesCallableLayout(source_.value_types[0].kind) ||
      !source_.signature || source_.signature->hidden_parameters != 1 ||
      source_.signature->receiver || !source_.signature->parameters.empty() ||
      source_.return_type.kind != Kind::Double || source_.return_type.nullable ||
      !ir::CanAnalyzeSynchronousFunction(source_) || code.size() < kMinimumReadLoopInstructions ||
      code.size() > kMaximumReadLoopInstructions || code.back().opcode != Opcode::Return ||
      std::ranges::any_of(escape_.mutable_borrowed_field_slots,
                          [](auto slot) { return slot != 0; })) {
    return;
  }
  const auto backedge = code.size() - 2;
  const auto& back = code[backedge];
  if (back.opcode != Opcode::Jump || back.index >= backedge - kMaximumLoopUpdateInstructions ||
      back.index == 0 || std::ranges::any_of(code.first(back.index), [](const auto& instruction) {
        return IsJumpOpcode(instruction.opcode) || instruction.opcode == Opcode::Return;
      })) {
    return;
  }
  auto position = backedge - 1;
  const auto advance = MatchUpdate(code, position, Opcode::AddInt);
  const auto& one = code[position--];
  const auto sum_write = position;
  const auto sum = MatchUpdate(code, position, Opcode::AddDouble);
  if (!advance || !sum || one.opcode != Opcode::LoadInt || one.immediate != 1 ||
      one.dst != advance->operation->rhs || advance->operation->lhs != advance->target ||
      code.back().dst != sum->target) {
    return;
  }
  const auto compare =
      back.index + static_cast<unsigned>(code[back.index].opcode == Opcode::LoadInt);
  const auto exit = compare + 1;
  const auto& condition = code[compare];
  const auto& test = code[exit];
  if (condition.opcode != Opcode::LessInt || condition.lhs != advance->target ||
      test.opcode != Opcode::JumpIfFalse || test.lhs != condition.dst ||
      test.index != code.size() - 1 || exit >= position) {
    return;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(source_, program_.functions);
  const auto flow = ir::AnalyzeRegisterFlow(source_, accesses);
  const auto& induction = flow.definitions[advance->target];
  const auto& accumulated = flow.definitions[sum->target];
  const auto limit = flow.OriginDefinition(condition.rhs);
  const auto term = sum->operation->rhs;
  const auto& term_type = source_.value_types[term];
  const auto sum_operation = position + 1;
  auto read_start = exit + 1;
  const auto sum_operand = sum->operation->lhs;
  if (sum_operand != sum->target) {
    const auto& snapshot = code[read_start++];
    if (snapshot.opcode != Opcode::Move || snapshot.dst != sum_operand ||
        snapshot.lhs != sum->target || flow.definitions[sum_operand].count != 1) {
      return;
    }
  }
  if (induction.count != 2 || !induction.first || *induction.first >= back.index ||
      accumulated.count != 2 || !accumulated.first || *accumulated.first >= back.index ||
      accumulated.last != sum_write || term_type.kind != Kind::Double || term_type.nullable ||
      term == sum->target || term == sum_operand || flow.definitions[term].last >= sum_operation ||
      !limit || *limit > compare || code[*limit].opcode != Opcode::LoadInt) {
    return;
  }
  const auto& start = code[*induction.first];
  const auto count = code[*limit].immediate;
  if (start.opcode != Opcode::LoadInt || start.immediate != 0 || count <= 1 ||
      !std::cmp_less_equal(count, runtime::NativeReactiveRead::kMaxSignalSumTerms) ||
      !IsStableReadBody(program_, source_, accesses, flow,
                        {
                            .begin = read_start,
                            .end = sum_operation,
                            .induction = advance->target,
                            .sum = sum->target,
                            .sum_operand = sum_operand,
                        })) {
    return;
  }
  repeated_reactive_loop_ = {
      .exit_test = exit,
      .backedge = backedge,
      .index = advance->target,
      .sum = sum->target,
      .term = term,
      .iterations = static_cast<std::uint32_t>(count),
  };
}

void FunctionEmitter::CaptureReactiveLoopEpoch() {
  reactive_loop_epoch_ = LoadMemory(
      builder_.getInt64Ty(),
      ByteAddress(ControlState(), offsetof(runtime::NativeControlState, observation_epoch)),
      MemoryRegion::Execution);
}

void FunctionEmitter::EmitReactiveLoopBackedge(const RepeatedReactiveLoop& plan) {
  auto* control = ControlState();
  auto* epoch =
      LoadMemory(builder_.getInt64Ty(),
                 ByteAddress(control, offsetof(runtime::NativeControlState, observation_epoch)),
                 MemoryRegion::Execution);
  auto* scopes =
      LoadMemory(builder_.getInt64Ty(),
                 ByteAddress(control, offsetof(runtime::NativeControlState, reactive_scopes)),
                 MemoryRegion::Execution);
  auto* repeat = llvm::BasicBlock::Create(module_.getContext(), "reactive.repeat", body_);
  auto* first = builder_.CreateICmpEQ(Payload(plan.index), builder_.getInt64(1));
  auto* reactive_scope = builder_.CreateICmpNE(scopes, builder_.getInt64(0));
  auto* unobserved = builder_.CreateICmpEQ(epoch, reactive_loop_epoch_);
  auto* no_requests = builder_.CreateICmpEQ(LoadSafepointRequests(), builder_.getInt8(0));
  auto* ready = builder_.CreateAnd(builder_.CreateAnd(first, reactive_scope),
                                   builder_.CreateAnd(unobserved, no_requests));
  builder_.CreateCondBr(ready, repeat, blocks_[source_.instructions[plan.backedge].index]);
  builder_.SetInsertPoint(repeat);
  // 首次迭代已经完成真实读取、依赖登记和错误检查。后续加法保持 binary64 顺序。
  auto* sum = Payload(plan.sum);
  auto* term = Payload(plan.term);
  for (std::uint32_t iteration = 1; iteration < plan.iterations; ++iteration) {
    sum = builder_.CreateFAdd(sum, term);
  }
  Store(plan.sum, sum, source_.value_types[plan.sum]);
  builder_.CreateBr(blocks_.at(source_.instructions[plan.exit_test].index));
}

}  // namespace vela::compiler::native
