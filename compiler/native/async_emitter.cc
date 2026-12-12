#include "compiler/native/compile_options.h"
#include "compiler/native/function_emitter.h"
#include "runtime/native/native_symbols.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <vector>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Casting.h>

#include "base/async_operation.h"
#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/integer_arithmetic.h"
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
    const auto& type = source_.value_types[instruction.dst];
    if (type.kind == Kind::Int && !type.nullable) {
      auto complete =
          module_.getOrInsertFunction(runtime::kNativeResumeIntegerSymbol, builder_.getVoidTy(),
                                      builder_.getPtrTy(), builder_.getInt64Ty());
      builder_.CreateCall(complete, {ResumeState(), Payload(instruction.dst)});
      Finish(Status(builder_, ExecutionStatus::Returned));
      return;
    }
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
  const auto& payload_type = source_.value_types[instruction.dst];
  const auto future_type = source_.signature ? source_.signature->result : std::nullopt;
  if (IsClosedLinkedProgram(program_.native_mode, placement_) &&
      source_.return_type.kind == Kind::Future && payload_type.kind == Kind::Int &&
      !payload_type.nullable && future_type) {
    // 直接消费签名的规范类型编号，避免再次按函数查类型及 NativeValue 编解码。
    // 分配仍可 GC；调用前的根、追踪帧、控制轮询和失败位置全部沿用普通返回契约。
    auto create = module_.getOrInsertFunction(runtime::kNativeIntegerFutureSymbol,
                                              builder_.getPtrTy(), builder_.getPtrTy(),
                                              builder_.getInt32Ty(), builder_.getInt64Ty());
    MarkHeapAllocation(*llvm::cast<llvm::Function>(create.getCallee()));
    auto* future = builder_.CreateCall(
        create, {body_->getArg(0), builder_.getInt32(*future_type), Payload(instruction.dst)});
    Check(builder_.CreateIsNotNull(future), ExecutionStatus::OutOfMemory);
    builder_.CreateStore(future, Output());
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

bool IsAsyncOperation(const ir::Instruction& instruction, AsyncOperation operation) {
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
  if (!IsAsyncOperation(cancel, AsyncOperation::TimerCancel) || uses[cancel.dst].count != 0 ||
      !CanCombineTimerInstruction(cancel, safepoints[index])) {
    return std::nullopt;
  }
  const auto start = flow.values.OriginDefinition(cancel.lhs);
  const auto& blocks = flow.graph.instruction_blocks;
  if (!start || *start >= index || blocks[*start] != blocks[index]) {
    return std::nullopt;
  }
  const auto& factory = code[*start];
  if (!IsAsyncOperation(factory, AsyncOperation::TimerAfter) || uses[factory.dst].count != 1 ||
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

bool IsTimerFactory(const ir::Instruction& instruction) {
  return IsAsyncOperation(instruction, AsyncOperation::TimerAfter) ||
         IsAsyncOperation(instruction, AsyncOperation::TimerPeriodic);
}

void PlanTimerHandles(const ir::Function& function,
                      const ir::FunctionFlow& flow,
                      std::span<const ir::RegisterUse> uses,
                      std::span<const std::uint8_t> safepoints,
                      std::span<AsyncAction> actions) {
  const auto& code = function.instructions;
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (IsTimerFactory(instruction) && uses[instruction.dst].count == 0) {
      const auto delay = flow.values.OriginDefinition(instruction.lhs);
      const auto& callback = function.value_types[instruction.lhs + 1];
      const auto immediate = IsAsyncOperation(instruction, AsyncOperation::TimerAfter) && delay &&
                             code[*delay].opcode == Opcode::LoadInt &&
                             code[*delay].immediate == 0 && callback.kind == Kind::Function;
      actions[index] = immediate ? AsyncAction::PostImmediateTimer : AsyncAction::DiscardTimer;
    }
    if (const auto factory = FindPrivatelyCancelledTimer(code, flow, uses, safepoints, index)) {
      // 注册和取消之间只有私有句柄复制；仍在注册位置执行这两个调度操作。
      std::ranges::fill(actions.subspan(*factory + 1, index - *factory), AsyncAction::SkipTimer);
      actions[*factory] = AsyncAction::CancelTimer;
    }
  }
}

bool IsPrivateThenChain(const ir::Function& function,
                        const ir::FunctionFlow& flow,
                        std::span<const ir::RegisterUse> uses,
                        std::size_t index) {
  const auto& code = function.instructions;
  const auto& then = code[index];
  const auto& values = flow.values;
  const auto callback = values.OriginDefinition(then.lhs + 1);
  const auto error = values.OriginDefinition(then.lhs + 2);
  if (!callback || code[*callback].opcode != Opcode::LoadConstantCallable || !error ||
      code[*error].opcode != Opcode::LoadNull || uses[then.dst].count != 1 ||
      uses[then.lhs].count != 1 || values.definitions[then.lhs].count != 1) {
    return false;
  }
  const auto& graph = flow.graph;
  const auto& blocks = graph.instruction_blocks;
  const auto& body = graph.blocks[blocks[index]];
  const auto latch = body.end - 1;
  const auto preheader = ir::FindTwoBlockLoopPreheader(code, graph, latch);
  if (!preheader || body.end == code.size() || code[body.end].opcode != Opcode::Await) {
    return false;
  }
  // 循环携带的局部值只能传给本次 then，退出后由紧邻的 await 消费。
  const auto task = code[body.end].lhs;
  const auto& writes = values.definitions[task];
  if (writes.count != 2 || !writes.first || blocks[*writes.first] != *preheader ||
      writes.last != index + 1 || uses[task].count != 2 || code[index + 1].opcode != Opcode::Move ||
      code[index + 1].lhs != then.dst) {
    return false;
  }
  const auto receiver = values.definitions[then.lhs].first;
  if (!receiver || *receiver < body.begin || *receiver >= index ||
      code[*receiver].opcode != Opcode::Move || code[*receiver].lhs != task) {
    return false;
  }
  const auto& initial = code[*writes.first];
  if (initial.opcode != Opcode::Move) {
    return false;
  }
  const auto binding = values.OriginDefinition(initial.lhs);
  if (!binding || !ir::IsBuiltinCall(code[*binding], Builtin::BindRuntimeType)) {
    return false;
  }
  const auto source = values.OriginDefinition(code[*binding].lhs);
  if (!source || code[*source].opcode != Opcode::NewFuture || code[*source].rhs != 0) {
    return false;
  }
  const auto& payload = function.value_types[code[*source].lhs];
  if (payload.kind != frontend::TypeDescriptor::Kind::Int || payload.nullable) {
    return false;
  }
  // 只接受无其他用户调用、异步操作和额外控制流的单一回边。
  for (auto position = code[latch].index; position < latch; ++position) {
    if (position == index || position == body.begin - 1) {
      continue;
    }
    switch (code[position].opcode) {
      case Opcode::LoadInt:
      case Opcode::LoadNull:
      case Opcode::LoadConstantCallable:
      case Opcode::Move:
      case Opcode::LessInt:
      case Opcode::AddInt:
        break;
      default:
        return false;
    }
  }
  return true;
}

void PlanDirectSleepAwaits(const layout::Program& layouts,
                           std::span<const ir::Instruction> code,
                           const ir::FunctionFlow& flow,
                           std::span<const ir::RegisterUse> uses,
                           std::span<const std::uint8_t> safepoints,
                           std::span<AsyncAction> actions) {
  const auto& blocks = flow.graph.instruction_blocks;
  for (std::size_t index = 1; index < code.size(); ++index) {
    const auto& await = code[index];
    const auto& binding = code[index - 1];
    if (await.opcode != Opcode::Await || !ir::IsBuiltinCall(binding, Builtin::BindRuntimeType) ||
        binding.dst != await.lhs || safepoints[index] != 0) {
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
        !IsPrivateSleepBinding(layouts, code[*type])) {
      continue;
    }
    // sleep 的 Future<void> 仅经编译器生成的类型绑定进入同一块中的 await。
    const auto is_private = [&](std::size_t position) {
      const auto& instruction = code[position];
      const auto reg = instruction.dst;
      const auto& use = uses[reg];
      return CanCombineTimerInstruction(instruction, safepoints[position]) &&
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
    std::ranges::fill(actions.subspan(*sleep_index, index - *sleep_index), AsyncAction::SkipSleep);
    actions[index] = AsyncAction::SuspendSleep;
  }
}

}  // namespace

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

namespace {

bool HasManagedAwaitResult(const ir::Program& program, const ir::Function& function) {
  const auto& signature = function.signature;
  if (!function.is_async || !function.handlers.empty() || !signature || !signature->result) {
    return false;
  }
  const auto& layouts = program.layouts;
  const auto& result = layouts.types[*signature->result];
  if (result.kind != layout::Type::Kind::Future || result.nullable) {
    return false;
  }
  const auto& payload = layouts.signatures[result.index].result;
  return payload && payload->kind == layout::Type::Kind::Int && !payload->nullable;
}

std::optional<std::size_t> FindSingleManagedAwait(const ir::Program& program,
                                                  const ir::Function& function) {
  if (!HasManagedAwaitResult(program, function)) {
    return std::nullopt;
  }
  std::optional<std::size_t> await;
  const auto& code = function.instructions;
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (ir::IsBackJump(instruction, index)) {
      return std::nullopt;
    }
    if (instruction.opcode == Opcode::Await) {
      const auto& input = function.value_types[instruction.lhs];
      if (await || input.kind != Kind::Future || input.nullable) {
        return std::nullopt;
      }
      await = index;
    }
  }
  return await;
}

bool CanBorrowAwaitParameter(const ir::Program& program,
                             const ir::Function& callee,
                             ir::RegisterId parameter) {
  const auto await = FindSingleManagedAwait(program, callee);
  if (!await) {
    return false;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(callee, program.functions);
  const auto flow = ir::AnalyzeRegisterFlow(callee, accesses);
  const auto& code = callee.instructions;
  if (flow.origins[code[*await].lhs] != parameter) {
    return false;
  }
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (index == *await ||
        (instruction.opcode == Opcode::Move && flow.origins[instruction.dst] == parameter)) {
      continue;
    }
    bool observed = false;
    ir::ForEachUse(instruction, accesses[index],
                   [&](ir::RegisterId reg) { observed |= flow.origins[reg] == parameter; });
    if (observed) {
      return false;
    }
  }
  return true;
}

std::optional<std::int64_t> FindConstantResume(const ir::Function& function,
                                               std::size_t await,
                                               std::span<const std::size_t> rematerialized) {
  const auto code = std::span(function.instructions);
  const auto tail = code.subspan(await + 1);
  if (tail.empty() || tail.back().opcode != Opcode::Return) {
    return std::nullopt;
  }
  std::vector<std::optional<std::int64_t>> values(function.register_count);
  for (const auto position : rematerialized) {
    const auto& literal = code[position];
    if (literal.opcode == Opcode::LoadInt) {
      values[literal.dst] = literal.immediate;
    }
  }
  for (const auto& instruction : tail.first(tail.size() - 1)) {
    auto& result = values[instruction.dst];
    switch (instruction.opcode) {
      case Opcode::LoadInt:
        result = instruction.immediate;
        break;
      case Opcode::Move: {
        const auto& type = function.value_types[instruction.dst];
        if (type.kind != Kind::Int || type.nullable) {
          return std::nullopt;
        }
        result = values[instruction.lhs];
        break;
      }
      case Opcode::AddInt:
      case Opcode::SubInt:
      case Opcode::MulInt:
      case Opcode::DivInt: {
        const auto left = values[instruction.lhs];
        const auto right = values[instruction.rhs];
        if (!left || !right) {
          return std::nullopt;
        }
        const auto computed = EvaluateIntegerArithmetic(instruction.opcode, *left, *right);
        if (!computed) {
          return std::nullopt;
        }
        result = *computed;
        break;
      }
      default:
        return std::nullopt;
    }
  }
  return values[tail.back().dst];
}

void PlanCompleterFutureViews(const ir::Program& program,
                              const ir::Function& function,
                              const ir::FunctionFlow& flow,
                              std::span<AsyncAction> actions) {
  const auto& code = function.instructions;
  const auto all_uses = ir::FindOriginUses(function, flow);
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (!IsAsyncOperation(instruction, AsyncOperation::CompleterFuture) ||
        flow.values.OriginDefinition(instruction.dst) != index) {
      continue;
    }
    const auto& uses = all_uses[index];
    const auto consumer = std::ranges::find_if(uses, [&](const auto& use) {
      return code[use.instruction].opcode != Opcode::Move ||
             flow.values.OriginDefinition(code[use.instruction].dst) != index;
    });
    if (consumer == uses.end() || std::next(consumer) != uses.end()) {
      continue;
    }
    const auto& call = code[consumer->instruction];
    if (call.opcode != Opcode::Call || consumer->reg < call.lhs) {
      continue;
    }
    const auto& callee = program.functions[call.index];
    const auto parameter = consumer->reg - call.lhs;
    if (parameter < callee.parameter_count && CanBorrowAwaitParameter(program, callee, parameter)) {
      actions[index] = AsyncAction::BorrowFuture;
    }
  }
}

}  // namespace

AsyncEmissionPlan PlanAsyncOperations(const ir::Program& program,
                                      const ir::Function& function,
                                      std::span<const std::uint8_t> safepoints) {
  AsyncEmissionPlan plan;
  plan.managed_await = FindSingleManagedAwait(program, function);
  const auto& code = function.instructions;
  const auto can_suspend = function.is_async && function.handlers.empty();
  bool timers = false;
  bool views = false;
  bool then = false;
  bool sleep = false;
  for (const auto& instruction : code) {
    timers |= IsTimerFactory(instruction);
    views |= IsAsyncOperation(instruction, AsyncOperation::CompleterFuture);
    if (can_suspend) {
      then |= IsAsyncOperation(instruction, AsyncOperation::Then);
      sleep |= instruction.opcode == Opcode::SleepFuture;
    }
  }
  if (!timers && !views && !then && !sleep) {
    return plan;
  }
  // 同一条指令至多参与一种改写。各入口共享分析，仅初始入口消费 then 链和直接挂起。
  auto& actions = plan.actions;
  actions.resize(code.size(), AsyncAction::Ordinary);
  const auto flow = ir::AnalyzeFunctionFlow(function, program.functions);
  if (views) {
    PlanCompleterFutureViews(program, function, flow, actions);
  }
  if (!timers && !then && !sleep) {
    return plan;
  }
  const auto uses = ir::FindRegisterUses(function, flow.accesses);
  if (timers) {
    PlanTimerHandles(function, flow, uses, safepoints, actions);
  }
  if (sleep) {
    PlanDirectSleepAwaits(program.layouts, code, flow, uses, safepoints, actions);
  }
  if (then) {
    for (std::size_t index = 0; index < code.size(); ++index) {
      if (IsAsyncOperation(code[index], AsyncOperation::Then) &&
          IsPrivateThenChain(function, flow, uses, index)) {
        actions[index] = AsyncAction::ChainThen;
      }
    }
  }
  return plan;
}

void FunctionEmitter::EmitManagedAwait(const ir::Instruction& instruction, std::size_t saved) {
  using runtime::NativeAwaitCompletion;
  const auto value = saved == 0 ? FindConstantResume(source_, instruction_index_,
                                                     roots_.rematerialized[instruction_index_])
                                : std::nullopt;
  const auto completion =
      value ? NativeAwaitCompletion::ConstantInteger : NativeAwaitCompletion::Resume;
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt32Ty();
  auto* wide = builder_.getInt64Ty();
  auto* type = llvm::StructType::get(module_.getContext(), {pointer, wide, word, word, wide, wide});
  auto* configured = llvm::ConstantStruct::get(
      type, {
                generated_[function_index_].resume,
                builder_.getInt64(TracePosition()),
                builder_.getInt32(static_cast<std::uint32_t>(saved)),
                builder_.getInt32(static_cast<std::uint32_t>(completion)),
                builder_.getInt64(static_cast<std::uint64_t>(value.value_or(0))),
                builder_.getInt64(kMaximumNativeStackBytes),
            });
  auto* plan = new llvm::GlobalVariable(module_, type, true, llvm::GlobalValue::PrivateLinkage,
                                        configured, "await.plan");
  auto helper =
      module_.getOrInsertFunction(runtime::kNativeSuspendManagedSymbol, builder_.getInt8Ty(),
                                  pointer, pointer, pointer, pointer, pointer);
  auto* input = Reference(instruction.lhs);
  CheckStatus(builder_.CreateCall(helper, {body_->getArg(0), plan, input, arguments_, result_}));
  builder_.CreateStore(builder_.CreateLoad(pointer, result_), Output());
  Finish(Status(builder_, ExecutionStatus::Returned));
}

void FunctionEmitter::EmitAwait(const ir::Instruction& instruction) {
  auto* function = builder_.getInt32(static_cast<std::uint32_t>(function_index_));
  auto* origin = builder_.getInt32(static_cast<std::uint32_t>(origins_[instruction_index_]));
  const auto direct_sleep =
      kind_ == NativeEntryKind::Initial && async_action() == AsyncAction::SuspendSleep;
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
  if (!IsResuming() && async_.managed_await == instruction_index_) {
    EmitManagedAwait(instruction, saved.size());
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

void FunctionEmitter::EmitResumeValue(const ir::Instruction& instruction, llvm::Value* state) {
  auto* pointer = builder_.getPtrTy();
  auto emit_outcome = [&] {
    auto outcome = module_.getOrInsertFunction(runtime::kNativeResumeOutcomeSymbol,
                                               builder_.getInt8Ty(), pointer, pointer, pointer);
    CheckStatus(builder_.CreateCall(outcome, {body_->getArg(0), state, result_}));
    Unpack(instruction.dst);
  };
  if (async_.managed_await != instruction_index_) {
    emit_outcome();
    return;
  }
  auto& context = module_.getContext();
  auto* frame =
      builder_.CreateLoad(pointer, ByteAddress(state, offsetof(runtime::NativeResumeState, frame)));
  auto* failure = builder_.CreateLoad(
      pointer, ByteAddress(state, offsetof(runtime::NativeResumeState, failure)));
  auto* direct = llvm::BasicBlock::Create(context, "resume.value", body_);
  auto* observed = llvm::BasicBlock::Create(context, "resume.outcome", body_);
  auto* completed = llvm::BasicBlock::Create(context, "resume.ready", body_);
  builder_.CreateCondBr(
      builder_.CreateAnd(builder_.CreateIsNull(frame), builder_.CreateIsNull(failure)), direct,
      observed);
  builder_.SetInsertPoint(observed);
  emit_outcome();
  builder_.CreateBr(completed);
  builder_.SetInsertPoint(direct);
  const auto& type = source_.value_types[instruction.dst];
  auto* value = builder_.CreateLoad(
      NativeRecordType(context), ByteAddress(state, offsetof(runtime::NativeResumeState, value)));
  Store(instruction.dst, DecodeValue(builder_, value, type), type);
  builder_.CreateBr(completed);
  builder_.SetInsertPoint(completed);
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
    EmitResumeValue(source, state);
    builder_.CreateBr(blocks_.at(index + 1));
  }
}

void FunctionEmitter::EmitTypedCancellationToken(const ir::Instruction& instruction,
                                                 AsyncOperation operation) {
  auto* pointer = builder_.getPtrTy();
  const auto& result_type = source_.value_types[instruction.dst];
  if (operation == AsyncOperation::NewCancellationToken) {
    auto create =
        module_.getOrInsertFunction(runtime::kNativeNewCancellationTokenSymbol, pointer, pointer);
    MarkHeapAllocation(*llvm::cast<llvm::Function>(create.getCallee()));
    auto* object = builder_.CreateCall(create, {body_->getArg(0)});
    Check(builder_.CreateIsNotNull(object), ExecutionStatus::OutOfMemory);
    Store(instruction.dst, object, result_type);
    return;
  }
  auto* object = CheckedReference(instruction.lhs);
  if (operation == AsyncOperation::CancellationCancel) {
    const auto cancel = module_.getOrInsertFunction(runtime::kNativeCancelTokenSymbol,
                                                    builder_.getVoidTy(), pointer);
    builder_.CreateCall(cancel, {object});
    Store(instruction.dst, builder_.getFalse(), result_type);
    return;
  }
  const auto cancelled = module_.getOrInsertFunction(runtime::kNativeTokenIsCancelledSymbol,
                                                     builder_.getInt8Ty(), pointer);
  StoreBoolean(instruction.dst, builder_.CreateCall(cancelled, {object}));
}

void FunctionEmitter::EmitTypedCompleter(const ir::Instruction& instruction,
                                         AsyncOperation operation) {
  auto* context = body_->getArg(0);
  auto* pointer = builder_.getPtrTy();
  if (operation == AsyncOperation::CompleterComplete) {
    auto* producer = Reference(instruction.lhs);
    CheckReference(producer);
    const auto complete =
        module_.getOrInsertFunction(runtime::kNativeCompleteIntegerSymbol, builder_.getInt8Ty(),
                                    pointer, builder_.getInt64Ty());
    CheckStatus(builder_.CreateCall(complete, {producer, Payload(instruction.lhs + 1)}));
    Store(instruction.dst, builder_.getFalse(), source_.value_types[instruction.dst]);
    return;
  }
  llvm::CallInst* created = nullptr;
  if (operation == AsyncOperation::NewCompleter) {
    const auto create = module_.getOrInsertFunction(runtime::kNativeNewCompleterSymbol, pointer,
                                                    pointer, builder_.getInt32Ty());
    const auto type = static_cast<std::uint32_t>(instruction.immediate);
    created = builder_.CreateCall(create, {context, builder_.getInt32(type)});
  } else {
    auto* producer = Reference(instruction.lhs);
    CheckReference(producer);
    if (async_action() == AsyncAction::BorrowFuture) {
      // 唯一的观察是已知函数内的 await，直接传递 producer 的托管引用。
      Store(instruction.dst, producer, source_.value_types[instruction.dst]);
      return;
    }
    const auto future = module_.getOrInsertFunction(runtime::kNativeCompleterFutureSymbol, pointer,
                                                    pointer, pointer);
    created = builder_.CreateCall(future, {context, producer});
  }
  Check(builder_.CreateIsNotNull(created), ExecutionStatus::OutOfMemory);
  Store(instruction.dst, created, source_.value_types[instruction.dst]);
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
      const auto action = async_action();
      if (operation == AsyncOperation::Then) {
        const auto first = instruction.lhs;
        auto* type = builder_.getInt32(static_cast<std::uint32_t>(instruction.immediate));
        auto* error = builder_.CreateTrunc(Payload(first + 3), word);
        auto* receiver = Reference(first);
        auto* callback = Reference(first + 1);
        if (kind_ == NativeEntryKind::Initial && action == AsyncAction::ChainThen) {
          const auto chain =
              module_.getOrInsertFunction(runtime::kNativeChainThenSymbol, status_type, pointer,
                                          pointer, pointer, word, word, pointer);
          CheckStatus(
              builder_.CreateCall(chain, {context, receiver, callback, error, type, result_}));
        } else {
          const auto then =
              module_.getOrInsertFunction(runtime::kNativeFutureThenSymbol, status_type, pointer,
                                          pointer, pointer, pointer, word, word, pointer);
          CheckStatus(builder_.CreateCall(
              then, {context, receiver, callback, Reference(first + 2), error, type, result_}));
        }
        Store(instruction.dst, builder_.CreateLoad(pointer, result_),
              source_.value_types[instruction.dst]);
        return;
      }
      if (operation == AsyncOperation::NewCancellationToken ||
          ((operation == AsyncOperation::CancellationCancel ||
            operation == AsyncOperation::CancellationIsCancelled) &&
           source_.value_types[instruction.lhs].kind == Kind::CancellationToken)) {
        EmitTypedCancellationToken(instruction, operation);
        return;
      }
      if (operation == AsyncOperation::NewCompleter ||
          operation == AsyncOperation::CompleterFuture ||
          (operation == AsyncOperation::CompleterComplete &&
           source_.value_types[instruction.lhs + 1].kind == Kind::Int &&
           !source_.value_types[instruction.lhs + 1].nullable)) {
        EmitTypedCompleter(instruction, operation);
        return;
      }
      if (action == AsyncAction::PostImmediateTimer) {
        auto helper = module_.getOrInsertFunction(runtime::kNativePostImmediateTimerSymbol,
                                                  status_type, pointer, pointer);
        CheckStatus(builder_.CreateCall(helper, {context, Reference(instruction.lhs + 1)}));
        return;
      }
      PackArguments(instruction.lhs, AsyncArity(operation));
      if (action == AsyncAction::CancelTimer) {
        auto helper = module_.getOrInsertFunction(runtime::kNativeScheduleCancelledTimerSymbol,
                                                  status_type, pointer, pointer);
        CheckStatus(builder_.CreateCall(helper, {context, arguments_}));
        return;
      }
      auto helper = module_.getOrInsertFunction(runtime::kNativeAsyncCallSymbol, status_type,
                                                pointer, word, pointer, pointer);
      if (action == AsyncAction::DiscardTimer) {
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
