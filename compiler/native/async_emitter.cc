#include "compiler/native/compile_options.h"
#include "compiler/native/function_emitter.h"
#include "runtime/native/native_symbols.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <utility>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

#include "base/async_operation.h"
#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_async.h"
#include "runtime/value/value.h"

namespace vela::compiler::native {

llvm::Value* FunctionEmitter::Output() {
  return body_->getArg(static_cast<unsigned>(body_->arg_size() - 1));
}

void FunctionEmitter::StoreAsyncResult() {
  auto* result = builder_.CreateLoad(NativeRecordType(module_.getContext()), result_);
  builder_.CreateStore(DecodeValue(builder_, result, source_.return_type), Output());
  Finish(Status(builder_, ExecutionStatus::Returned));
}

void FunctionEmitter::EmitAsyncFailure(llvm::Value* status) {
  if (IsResuming()) {
    // 激活已持有结果 Future，恢复失败由该激活直接完成，无需分配错误 Future。
    Finish(status);
    return;
  }
  auto pending = module_.getOrInsertFunction(runtime::kNativeHasExceptionSymbol,
                                             builder_.getInt8Ty(), builder_.getPtrTy());
  auto* has_exception = builder_.CreateCall(pending, {body_->getArg(0)});
  auto* complete = llvm::BasicBlock::Create(module_.getContext(), "async.error", body_);
  auto* abort = llvm::BasicBlock::Create(module_.getContext(), "async.abort", body_);
  builder_.CreateCondBr(builder_.CreateICmpNE(has_exception, builder_.getInt8(0)), complete, abort);
  builder_.SetInsertPoint(abort);
  Finish(status);
  builder_.SetInsertPoint(complete);
  auto helper =
      module_.getOrInsertFunction(runtime::kNativeAsyncErrorSymbol, builder_.getInt8Ty(),
                                  builder_.getPtrTy(), builder_.getInt32Ty(), builder_.getPtrTy());
  auto* completed = builder_.CreateCall(
      helper,
      {body_->getArg(0), builder_.getInt32(static_cast<std::uint32_t>(function_index_)), result_});
  auto* returned = llvm::BasicBlock::Create(module_.getContext(), "async.failed.future", body_);
  auto* failed =
      llvm::BasicBlock::Create(module_.getContext(), "async.error.allocation.failed", body_);
  builder_.CreateCondBr(
      builder_.CreateICmpEQ(completed, Status(builder_, ExecutionStatus::Returned)), returned,
      failed);
  builder_.SetInsertPoint(failed);
  Finish(completed);
  builder_.SetInsertPoint(returned);
  StoreAsyncResult();
}

void FunctionEmitter::EmitAsyncReturn(const ir::Instruction& instruction) {
  if (IsResuming()) {
    auto helper = module_.getOrInsertFunction(
        runtime::kNativeResumeReturnSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
        builder_.getPtrTy(), builder_.getInt32Ty(), builder_.getPtrTy());
    auto* status = builder_.CreateCall(
        helper, {
                    body_->getArg(0),
                    ResumeState(),
                    builder_.getInt32(static_cast<std::uint32_t>(function_index_)),
                    Pack(Encode(instruction.dst), 0),
                });
    CheckStatus(status);
    Finish(Status(builder_, ExecutionStatus::Returned));
    return;
  }
  auto helper = module_.getOrInsertFunction(runtime::kNativeAsyncReturnSymbol, builder_.getInt8Ty(),
                                            builder_.getPtrTy(), builder_.getInt32Ty(),
                                            builder_.getPtrTy(), builder_.getPtrTy());
  auto* payload = Pack(Encode(instruction.dst), 0);
  auto* status = builder_.CreateCall(
      helper, {
                  body_->getArg(0),
                  builder_.getInt32(static_cast<std::uint32_t>(function_index_)),
                  payload,
                  result_,
              });
  CheckStatus(status);
  StoreAsyncResult();
}

namespace {

bool IsTimerOperation(const ir::Instruction& instruction, AsyncOperation operation) {
  return instruction.opcode == Opcode::AsyncCall &&
         instruction.index == static_cast<std::uint32_t>(operation);
}

bool CanCombineTimerInstruction(const ir::Instruction& instruction, std::uint8_t safepoint) {
  return safepoint == 0 && !instruction.construction && !instruction.completes_construction &&
         !instruction.no_normal_return;
}

bool IsPrivateSleepBinding(const layout::Program& layouts, const ir::Instruction& type_operand) {
  if (type_operand.opcode != Opcode::LoadInt || type_operand.immediate < 0 ||
      std::cmp_greater_equal(type_operand.immediate, layouts.types.size())) {
    return false;
  }
  const auto& type = layouts.types[static_cast<std::size_t>(type_operand.immediate)];
  return type.kind == layout::Type::Kind::Future && !type.nullable &&
         !layouts.signatures[type.index].result;
}

std::optional<std::size_t> FindPrivatelyCancelledTimer(std::span<const ir::Instruction> code,
                                                       const ir::FunctionFlow& flow,
                                                       std::span<const ir::RegisterUse> uses,
                                                       std::span<const std::uint8_t> safepoints,
                                                       std::size_t index) {
  const auto& cancel = code[index];
  if (!IsTimerOperation(cancel, AsyncOperation::TimerCancel) || uses[cancel.dst].count != 0 ||
      !CanCombineTimerInstruction(cancel, safepoints[index])) {
    return std::nullopt;
  }
  const auto start = flow.values.OriginDefinition(cancel.lhs);
  const auto& blocks = flow.graph.instruction_blocks;
  if (!start || *start >= index || blocks[*start] != blocks[index]) {
    return std::nullopt;
  }
  const auto& factory = code[*start];
  if (!IsTimerOperation(factory, AsyncOperation::TimerAfter) || uses[factory.dst].count != 1 ||
      !CanCombineTimerInstruction(factory, safepoints[*start])) {
    return std::nullopt;
  }
  const auto copies = std::views::iota(*start + 1, index);
  const auto only_private_copies = std::ranges::all_of(copies, [&](std::size_t position) {
    const auto& copy = code[position];
    return copy.opcode == Opcode::Move && uses[copy.dst].count == 1 &&
           flow.values.OriginDefinition(copy.dst) == start &&
           CanCombineTimerInstruction(copy, safepoints[position]);
  });
  return only_private_copies ? start : std::nullopt;
}

}  // namespace

void FunctionEmitter::PlanTimerHandles() {
  if (!roots_.bounded_polls || !IsClosedLinkedProgram(program_.native_mode, placement_)) {
    return;
  }
  const auto is_timer_factory = [](const ir::Instruction& instruction) {
    return IsTimerOperation(instruction, AsyncOperation::TimerAfter) ||
           IsTimerOperation(instruction, AsyncOperation::TimerPeriodic);
  };
  const auto& code = source_.instructions;
  if (std::ranges::none_of(code, is_timer_factory)) {
    return;
  }
  const auto flow = ir::AnalyzeFunctionFlow(source_, program_.functions);
  const auto uses = ir::FindRegisterUses(source_, flow.accesses);
  timer_handle_actions_.resize(code.size(), TimerHandleAction::Publish);
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (is_timer_factory(instruction) && uses[instruction.dst].count == 0) {
      const auto delay = flow.values.OriginDefinition(instruction.lhs);
      const auto& callback = source_.value_types[instruction.lhs + 1];
      const auto immediate = IsTimerOperation(instruction, AsyncOperation::TimerAfter) && delay &&
                             code[*delay].opcode == Opcode::LoadInt &&
                             code[*delay].immediate == 0 && callback.kind == Kind::Function;
      timer_handle_actions_[index] =
          immediate ? TimerHandleAction::PostImmediate : TimerHandleAction::Discard;
    }
    if (const auto factory =
            FindPrivatelyCancelledTimer(code, flow, uses, roots_.safepoints, index)) {
      // 注册和取消之间只有私有句柄复制；仍在注册位置执行这两个调度操作。
      auto actions = std::span(timer_handle_actions_).subspan(*factory + 1, index - *factory);
      std::ranges::fill(actions, TimerHandleAction::Skip);
      timer_handle_actions_[*factory] = TimerHandleAction::Cancel;
    }
  }
}

void FunctionEmitter::PlanDirectSleepAwaits() {
  if (kind_ != NativeEntryKind::Initial || !source_.is_async || !roots_.bounded_polls ||
      !IsClosedLinkedProgram(program_.native_mode, placement_) || !source_.handlers.empty()) {
    return;
  }
  const auto& code = source_.instructions;
  if (std::ranges::none_of(code, [](const auto& instruction) {
        return instruction.opcode == Opcode::SleepFuture;
      })) {
    return;
  }
  const auto flow = ir::AnalyzeFunctionFlow(source_, program_.functions);
  const auto uses = ir::FindRegisterUses(source_, flow.accesses);
  const auto& blocks = flow.graph.instruction_blocks;
  direct_sleep_awaits_.resize(code.size(), SleepAwaitAction::Ordinary);
  for (std::size_t index = 1; index < code.size(); ++index) {
    const auto& await = code[index];
    const auto& binding = code[index - 1];
    if (await.opcode != Opcode::Await || !ir::IsBuiltinCall(binding, Builtin::BindRuntimeType) ||
        binding.dst != await.lhs || roots_.safepoints[index] != 0) {
      continue;
    }
    const auto sleep_index = flow.values.OriginDefinition(binding.lhs);
    if (!sleep_index || *sleep_index >= index - 1 || blocks[*sleep_index] != blocks[index] ||
        code[*sleep_index].opcode != Opcode::SleepFuture) {
      continue;
    }
    const auto delay = flow.values.OriginDefinition(code[*sleep_index].lhs);
    const auto type = flow.values.OriginDefinition(binding.lhs + 1);
    if (!delay || code[*delay].opcode != Opcode::LoadInt || code[*delay].immediate != 0 || !type ||
        !IsPrivateSleepBinding(program_.layouts, code[*type])) {
      continue;
    }
    // sleep 的 Future<void> 仅经编译器生成的类型绑定进入同一块中的 await。
    const auto is_private = [&](std::size_t position) {
      const auto& instruction = code[position];
      const auto reg = instruction.dst;
      const auto& use = uses[reg];
      return CanCombineTimerInstruction(instruction, roots_.safepoints[position]) &&
             flow.values.definitions[reg].count == 1 &&
             (use.count == 0 ||
              (use.count == 1 && use.last_instruction > position && use.last_instruction <= index));
    };
    const auto bindings = std::views::iota(*sleep_index + 1, index - 1);
    if (!is_private(*sleep_index) || !is_private(index - 1) ||
        !std::ranges::all_of(bindings, [&](std::size_t position) {
          const auto opcode = code[position].opcode;
          return (opcode == Opcode::LoadInt || opcode == Opcode::Move) && is_private(position);
        })) {
      continue;
    }
    auto actions = std::span(direct_sleep_awaits_).subspan(*sleep_index, index - *sleep_index);
    std::ranges::fill(actions, SleepAwaitAction::Skip);
    direct_sleep_awaits_[index] = SleepAwaitAction::Suspend;
  }
}

bool FunctionEmitter::TryEmitSleepIntegerField(llvm::Value* function, llvm::Value* origin) {
  const auto& signature = source_.signature;
  if (!signature || !signature->result) {
    return false;
  }
  const auto& layouts = program_.layouts;
  const auto& output = layouts.types[*signature->result];
  if (output.kind != layout::Type::Kind::Future || output.nullable) {
    return false;
  }
  const auto& payload = layouts.signatures[output.index].result;
  if (!payload || payload->kind != layout::Type::Kind::Int || payload->nullable) {
    return false;
  }
  const auto tail = std::span(source_.instructions).subspan(instruction_index_ + 1);
  if (tail.size() != 2 || tail[0].opcode != Opcode::GetField || tail[1].opcode != Opcode::Return ||
      tail[1].dst != tail[0].dst || tail[0].inline_value || tail[0].field_declaration) {
    return false;
  }
  const auto& field = tail[0];
  const auto& value = source_.value_types[field.dst];
  const auto& receiver = source_.value_types[field.lhs];
  const auto& saved = roots_.suspended[instruction_index_];
  if (value.kind != Kind::Int || value.nullable || receiver.kind != Kind::Class ||
      receiver.nullable || receiver.name != ir::kCaptureCellName || field.index != 0 ||
      saved.size() != 1 || saved.front() != field.lhs) {
    return false;
  }
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt32Ty();
  auto helper = module_.getOrInsertFunction(runtime::kNativeSuspendSleepIntegerFieldSymbol,
                                            builder_.getInt8Ty(), pointer, word, pointer, word,
                                            pointer, pointer);
  auto* status = builder_.CreateCall(helper, {
                                                 body_->getArg(0),
                                                 function,
                                                 generated_[function_index_].resume,
                                                 origin,
                                                 Reference(field.lhs),
                                                 result_,
                                             });
  CheckStatus(status);
  StoreAsyncResult();
  return true;
}

void FunctionEmitter::EmitAwait(const ir::Instruction& instruction) {
  auto* function = builder_.getInt32(static_cast<std::uint32_t>(function_index_));
  auto* origin = builder_.getInt32(static_cast<std::uint32_t>(origins_[instruction_index_]));
  const auto direct_sleep = !direct_sleep_awaits_.empty() &&
                            direct_sleep_awaits_[instruction_index_] == SleepAwaitAction::Suspend;
  if (direct_sleep && TryEmitSleepIntegerField(function, origin)) {
    return;
  }
  const auto& saved = roots_.suspended.at(instruction_index_);
  for (std::size_t slot = 0; slot < saved.size(); ++slot) {
    Pack(Encode(saved.at(slot)), slot);
  }
  if (direct_sleep) {
    auto helper = module_.getOrInsertFunction(
        runtime::kNativeSuspendSleepSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
        builder_.getInt32Ty(), builder_.getPtrTy(), builder_.getInt32Ty(), builder_.getPtrTy(),
        builder_.getInt64Ty(), builder_.getPtrTy(), builder_.getInt64Ty());
    auto* status = builder_.CreateCall(helper, {
                                                   body_->getArg(0),
                                                   function,
                                                   generated_[function_index_].resume,
                                                   origin,
                                                   arguments_,
                                                   builder_.getInt64(saved.size()),
                                                   result_,
                                                   builder_.getInt64(suspension_capacity_),
                                               });
    CheckStatus(status);
    StoreAsyncResult();
    return;
  }
  auto* source = Pack(Encode(instruction.lhs), saved.size());
  if (IsResuming()) {
    auto helper = module_.getOrInsertFunction(
        runtime::kNativeResuspendSymbol, builder_.getVoidTy(), builder_.getPtrTy(),
        builder_.getInt32Ty(), builder_.getPtrTy(), builder_.getPtrTy(), builder_.getInt64Ty());
    builder_.CreateCall(helper, {
                                    ResumeState(),
                                    origin,
                                    source,
                                    arguments_,
                                    builder_.getInt64(saved.size()),
                                });
    Finish(Status(builder_, ExecutionStatus::Returned));
    return;
  }
  const auto next = instruction_index_ + 1;
  if (IsClosedLinkedProgram(program_.native_mode, placement_) && source_.handlers.empty() &&
      roots_.bounded_polls && saved.empty() && IsScalar(source_.value_types[instruction.lhs]) &&
      next < source_.instructions.size() && source_.instructions[next].opcode == Opcode::Return &&
      source_.instructions[next].dst == instruction.dst) {
    auto helper = module_.getOrInsertFunction(
        runtime::kNativeScalarAwaitReturnSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
        builder_.getInt32Ty(), builder_.getPtrTy(), builder_.getInt32Ty(), builder_.getPtrTy(),
        builder_.getPtrTy());
    CheckStatus(builder_.CreateCall(helper, {
                                                body_->getArg(0),
                                                function,
                                                generated_[function_index_].resume,
                                                origin,
                                                source,
                                                result_,
                                            }));
    StoreAsyncResult();
    return;
  }
  auto helper = module_.getOrInsertFunction(
      runtime::kNativeSuspendSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
      builder_.getInt32Ty(), builder_.getPtrTy(), builder_.getInt32Ty(), builder_.getPtrTy(),
      builder_.getPtrTy(), builder_.getInt64Ty(), builder_.getInt64Ty(), builder_.getPtrTy());
  auto* status = builder_.CreateCall(helper, {
                                                 body_->getArg(0),
                                                 function,
                                                 generated_[function_index_].resume,
                                                 origin,
                                                 source,
                                                 arguments_,
                                                 builder_.getInt64(saved.size()),
                                                 builder_.getInt64(suspension_capacity_),
                                                 result_,
                                             });
  CheckStatus(status);
  StoreAsyncResult();
}

void FunctionEmitter::EmitResumeDispatch() {
  auto* state = ResumeState();
  auto* instruction = builder_.CreateLoad(
      builder_.getInt32Ty(), ByteAddress(state, offsetof(runtime::NativeResumeState, instruction)));
  auto* saved_values = builder_.CreateLoad(
      builder_.getPtrTy(), ByteAddress(state, offsetof(runtime::NativeResumeState, saved)));
  auto* dispatch = ResumeDispatch(instruction);
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    const auto& source = source_.instructions.at(index);
    if (source.opcode != Opcode::Await) {
      continue;
    }
    instruction_index_ = index;
    auto* restore = llvm::BasicBlock::Create(module_.getContext(), "resume", body_);
    dispatch->addCase(builder_.getInt32(static_cast<std::uint32_t>(origins_[index])), restore);
    builder_.SetInsertPoint(restore);
    SetPosition();
    for (const auto position : roots_.rematerialized.at(index)) {
      // 仅单一定义的立即数会进入此列表，不需要保存、分配或错误分支。
      EmitConstant(source_.instructions.at(position));
    }
    const auto& saved = roots_.suspended.at(index);
    for (std::size_t slot = 0; slot < saved.size(); ++slot) {
      const auto reg = saved.at(slot);
      const auto& type = source_.value_types.at(reg);
      auto* value = builder_.CreateLoad(NativeRecordType(module_.getContext()),
                                        ByteAddress(saved_values, slot * sizeof(runtime::Value)));
      Store(reg, DecodeValue(builder_, value, type), type);
      if (const auto root_slot = roots_.slots.find(reg); root_slot != roots_.slots.end()) {
        StoreRootValue(reg, RootAddress(root_slot->second));
      }
    }
    // 活动引用先进入当前帧根，再清空挂起快照；错误恢复也可能触发 GC。
    auto outcome =
        module_.getOrInsertFunction(runtime::kNativeResumeOutcomeSymbol, builder_.getInt8Ty(),
                                    builder_.getPtrTy(), builder_.getPtrTy(), builder_.getPtrTy());
    CheckStatus(builder_.CreateCall(outcome, {body_->getArg(0), state, result_}));
    Unpack(source.dst);
    builder_.CreateBr(blocks_.at(index + 1));
  }
}

void FunctionEmitter::EmitAsyncInstruction(const ir::Instruction& instruction) {
  auto* context = body_->getArg(0);
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt32Ty();
  auto* status_type = builder_.getInt8Ty();
  auto* const index = builder_.getInt32(instruction.index);
  llvm::Value* status = nullptr;
  switch (instruction.opcode) {
    case Opcode::NewFuture: {
      auto helper = module_.getOrInsertFunction(runtime::kNativeNewFutureSymbol, status_type,
                                                pointer, pointer, status_type, pointer);
      status = builder_.CreateCall(helper,
                                   {
                                       context,
                                       Pack(Encode(instruction.lhs), 0),
                                       builder_.getInt8(static_cast<std::uint8_t>(instruction.rhs)),
                                       result_,
                                   });
      break;
    }
    case Opcode::AsyncCall: {
      const auto operation = static_cast<AsyncOperation>(instruction.index);
      const auto action = timer_handle_actions_.empty() ? TimerHandleAction::Publish
                                                        : timer_handle_actions_[instruction_index_];
      if (action == TimerHandleAction::PostImmediate) {
        auto helper = module_.getOrInsertFunction(runtime::kNativePostImmediateTimerSymbol,
                                                  status_type, pointer, pointer);
        CheckStatus(builder_.CreateCall(helper, {context, Reference(instruction.lhs + 1)}));
        return;
      }
      PackArguments(instruction.lhs, AsyncArity(operation));
      if (action == TimerHandleAction::Cancel) {
        auto helper = module_.getOrInsertFunction(runtime::kNativeScheduleCancelledTimerSymbol,
                                                  status_type, pointer, pointer);
        CheckStatus(builder_.CreateCall(helper, {context, arguments_}));
        return;
      }
      auto helper = module_.getOrInsertFunction(runtime::kNativeAsyncCallSymbol, status_type,
                                                pointer, word, pointer, pointer);
      if (action == TimerHandleAction::Discard) {
        // 定时器仍进入真实事件队列；只有无人读取的托管句柄无需发布。
        CheckStatus(builder_.CreateCall(
            helper, {context, index, arguments_, llvm::ConstantPointerNull::get(pointer)}));
        return;
      }
      status = builder_.CreateCall(helper, {context, index, arguments_, result_});
      break;
    }
    case Opcode::SleepFuture: {
      auto helper = module_.getOrInsertFunction(runtime::kNativeSleepSymbol, status_type, pointer,
                                                builder_.getInt64Ty(), pointer);
      status = builder_.CreateCall(helper, {context, Payload(instruction.lhs), result_});
      break;
    }
    default:
      std::unreachable();
  }
  CompleteCall(status, instruction.dst);
}

}  // namespace vela::compiler::native
