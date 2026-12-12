#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Support/Casting.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>
#include "base/callable.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/reactivity.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/closure_update_specializer.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/function_emitter.h"
#include "compiler/native/integer_loop_optimizer.h"
#include "compiler/native/invariant_call_optimizer.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_roots.h"
#include "compiler/native/native_values.h"
#include "compiler/native/struct_values.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/native/native_symbols.h"
#include "runtime/value/object.h"
namespace vela::compiler::native {
llvm::Value* FunctionEmitter::StructReceiverPlace(const ir::StructReceiver& place) {
  switch (place.kind) {
    case ir::StructReceiver::Kind::Local: {
      if (place.receiver == 0 && struct_receiver_ != nullptr) {
        return struct_receiver_;
      }
      if (IsRecovering() || source_.value_types.at(place.receiver).kind == Kind::Dynamic) {
        return BoxSlotStructPlace(builder_, slots_.at(place.receiver), place.type);
      }
      const auto root = roots_.slots.find(place.receiver);
      auto* address =
          root == roots_.slots.end()
              ? static_cast<llvm::Value*>(llvm::ConstantPointerNull::get(builder_.getPtrTy()))
              : RootAddress(root->second);
      return LocalStructPlace(builder_, slots_.at(place.receiver), address, place.type);
    }
    case ir::StructReceiver::Kind::Index:
      if (source_.value_types.at(place.receiver).kind == Kind::ReactiveList) {
        return ReactiveListStructPlace(builder_, program_, Reference(place.receiver),
                                       Payload(place.index), place.type);
      }
      return ArrayStructPlace(builder_, Reference(place.receiver), Payload(place.index),
                              place.type);
    case ir::StructReceiver::Kind::Global:
      return program_.native_mode == NativeProgramMode::Closed
                 ? BoxSlotStructPlace(builder_, GlobalValueAddress(place.slot), place.type)
                 : GlobalStructPlace(builder_, ProgramData(), place.slot, place.type);
    case ir::StructReceiver::Kind::Field: {
      const auto& receiver_type = source_.value_types.at(place.receiver);
      const auto* owner = field_targets_.FindClass(receiver_type);
      const auto slot = owner == nullptr ? place.slot : ir::PhysicalFieldOffset(*owner, place.slot);
      if (place.reactivity == Reactivity::Signal) {
        return ReactiveStructPlace(builder_, program_, Reference(place.receiver), place.type, slot,
                                   place.declaration.value_or(DeclarationId{}));
      }
      return owner != nullptr && owner->kind == ir::Class::Kind::CaptureCell
                 ? CapturedStructPlace(builder_, Reference(place.receiver), place.type)
                 : ObjectFieldStructPlace(builder_, Reference(place.receiver), place.type, slot,
                                          place.declaration);
    }
  }
  std::unreachable();
}

llvm::Value* FunctionEmitter::StructCallReceiver(const ir::Instruction& instruction,
                                                 ir::RegisterId reg,
                                                 const SourceType& type) {
  if (instruction.struct_receiver) {
    const auto& place = *instruction.struct_receiver;
    auto* descriptor = StructReceiverPlace(place);
    auto owner = place.type;
    for (const auto field : place.fields) {
      if (owner.nullable) {
        descriptor = RequiredStructPlace(builder_, descriptor, owner);
        owner.nullable = false;
      }
      descriptor = ProjectStructPlace(builder_, descriptor, owner, field);
      owner = owner.value_layout->fields.at(field);
    }
    if (owner.nullable) {
      descriptor = RequiredStructPlace(builder_, descriptor, owner);
    }
    return descriptor;
  }
  const auto& source_type = source_.value_types.at(reg);
  if (source_type.value_layout == nullptr) {
    return BoxedStructPlace(builder_, Reference(reg), type);
  }
  auto* value = ConvertValue(Load(reg), source_type, type);
  Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
  auto* storage = allocation.CreateAlloca(ValueType(module_.getContext(), type));
  builder_.CreateStore(value, storage);
  return LocalStructPlace(builder_, storage, llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                          type);
}

FunctionEmitter::CallSelection FunctionEmitter::SelectCallEntry(CallableTarget target,
                                                                std::size_t instruction) const {
  const auto callee = target.function;
  const auto& function = program_.functions[callee];
  const auto baseline_inline =
      tier_ == NativeCodeTier::Baseline && generated_[function_index_].recovery == nullptr;
  if (tier_ == NativeCodeTier::Baseline && IsNamedBaselineCall(function, program_.native_mode) &&
      (!baseline_inline ||
       !CanInlineBaselineCall(function, program_.native_mode, NativeDebugging::Safepoints) ||
       !std::ranges::contains(calls_.dependencies[function_index_], callee))) {
    // 优化帧的恢复存储按声明调用规划；独立基线帧才使用新增的有界调用暂存区。
    return {CallEntry::Body, nullptr};
  }
  const BorrowedCall* borrowed = nullptr;
  if (!escape_.borrowed_calls.empty()) {
    const auto& call = escape_.borrowed_calls[instruction];
    if (call) {
      borrowed = &*call;
    }
  }
  if (borrowed != nullptr) {
    // borrowed 入口接收标量字段地址记录；普通叶入口要求完整对象，二者不能互换。
    if (borrowed->update_callback) {
      return {CallEntry::Borrowed, borrowed};
    }
    return {generated_[target.function].borrowed_leaf != nullptr ? CallEntry::BorrowedLeaf
                                                                 : CallEntry::Borrowed,
            borrowed};
  }
  if (tier_ == NativeCodeTier::Optimized &&
      calls_.IsEntrySlotRequired({.caller = function_index_, .callee = callee})) {
    return {CallEntry::Slot, nullptr};
  }
  // 命名基线调用只消费计划内的函数体依赖；发布守卫在进入内联片段前重新验证版本。
  if (generated_[callee].leaf != nullptr &&
      (program_.native_mode == NativeProgramMode::Closed || tier_ == NativeCodeTier::Optimized ||
       (baseline_inline &&
        CanInlineBaselineCall(function, program_.native_mode, NativeDebugging::Safepoints)))) {
    return {CallEntry::Leaf, nullptr};
  }
  if ((HasRecovery() || baseline_inline) && generated_[callee].scalar_field_body != nullptr) {
    return {CallEntry::ScalarField, nullptr};
  }
  return {CallEntry::Body, nullptr};
}

llvm::Value* FunctionEmitter::EmitScalarFieldCall(const ir::Instruction& instruction,
                                                  CallableTarget selected,
                                                  std::span<llvm::Value* const> arguments) {
  using runtime::NativeMemoryLayout;
  auto& context = module_.getContext();
  const auto& callee = program_.functions[selected.function];
  const auto& target = generated_[selected.function];
  auto* inspect = llvm::BasicBlock::Create(context, "call.field.inspect", body_);
  auto* observable = llvm::BasicBlock::Create(context, "call.field.observable", body_);
  auto* merge = llvm::BasicBlock::Create(context, "call.field.done", body_);
  // 成功片段不分配或观察；只有完整调用、守卫恢复及失败物化才保存根和恢复位置。
  auto* poll = builder_.CreateCondBr(
      builder_.CreateAnd(builder_.CreateICmpEQ(LoadSafepointRequests(), builder_.getInt8(0)),
                         HasStackCapacity(kMaximumNativeStackBytes)),
      inspect, observable);
  if (roots_.bounded_polls) {
    poll->setMetadata(kNativeBoundedPollMetadata, llvm::MDNode::get(context, {}));
  }
  builder_.SetInsertPoint(inspect);
  const auto& signature = callee.signature;
  if (!signature || !signature->receiver) {
    std::unreachable();
  }
  const auto receiver_type = *signature->receiver;
  const auto owner = program_.layouts.types[receiver_type].index;
  auto* table = builder_.CreateLoad(
      builder_.getPtrTy(),
      ByteAddress(ProgramData(), NativeMemoryLayout::kProgramDirectFieldLayouts));
  MarkInvariant(*table);
  auto* expected = builder_.CreateLoad(
      builder_.getPtrTy(), builder_.CreateConstGEP1_64(builder_.getPtrTy(), table, owner));
  MarkInvariant(*expected);
  GuardReadyFields({.object = arguments[1], .expected = expected},
                   tier_ == NativeCodeTier::Baseline ? observable : nullptr);
  auto* computed = builder_.CreateCall(target.scalar_field_body, arguments);
  auto* failed = llvm::BasicBlock::Create(context, "call.field.failed", body_);
  auto* returned = llvm::BasicBlock::Create(context, "call.field.returned", body_);
  builder_.CreateCondBr(
      builder_.CreateICmpEQ(computed, Status(builder_, ExecutionStatus::Returned)), returned,
      failed, llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(failed);
  PrepareObservableCall();
  auto* position = builder_.CreateLoad(builder_.getInt64Ty(), arguments.back());
  auto* failure =
      EmitLeafFailure(builder_, {
                                    .status = computed,
                                    .position = position,
                                    .roots = llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                                    .count = 0,
                                });
  MarkGuardFailure(*llvm::cast<llvm::Instruction>(failure));
  Fail(failure);
  builder_.SetInsertPoint(returned);
  builder_.CreateBr(merge);
  auto* fast_return = builder_.GetInsertBlock();
  builder_.SetInsertPoint(observable);
  PrepareObservableCall();
  // 观察路径保留完整被调帧，且不把完整状态机再次内联进无请求片段。
  llvm::Value* called = nullptr;
  if (tier_ == NativeCodeTier::Baseline) {
    MarkGuardFailure(*EmitNamedBaselineCall(instruction, selected));
    if (callee.return_type.kind != Kind::Void && callee.return_type.kind != Kind::Never) {
      builder_.CreateStore(ConvertValue(Load(instruction.dst), source_.value_types[instruction.dst],
                                        callee.return_type),
                           arguments.back());
    }
    called = Status(builder_, ExecutionStatus::Returned);
  } else {
    auto* call = builder_.CreateCall(target.body, arguments);
    call->addFnAttr(llvm::Attribute::NoInline);
    MarkGuardFailure(*call);
    called = call;
  }
  builder_.CreateBr(merge);
  auto* observed_return = builder_.GetInsertBlock();
  builder_.SetInsertPoint(merge);
  auto* status = builder_.CreatePHI(builder_.getInt8Ty(), 2);
  status->addIncoming(computed, fast_return);
  status->addIncoming(called, observed_return);
  return status;
}

void FunctionEmitter::MarkClosedInvariantCall(llvm::CondBrInst& branch) const {
  if (program_.native_mode == NativeProgramMode::Closed && roots_.bounded_polls) {
    MarkInvariantCall(branch);
  }
}

void FunctionEmitter::CheckInlinedCallDepth() {
  auto* depth = builder_.CreateAdd(entry_depth_, builder_.getInt64(1));
  Check(HasStackBudget(depth), ExecutionStatus::StackOverflow);
}

std::optional<CallableTarget> FunctionEmitter::CallTarget(std::size_t index) const {
  const auto& instruction = source_.instructions.at(index);
  if (instruction.opcode == Opcode::Call) {
    return CallableTarget{.function = instruction.index};
  }
  return direct_calls_.empty() ? std::nullopt : direct_calls_.at(index);
}

llvm::BasicBlock* FunctionEmitter::EmitIntrinsicCall(const ir::Instruction& instruction,
                                                     std::uint32_t target) {
  const auto& callee = program_.functions.at(target);
  llvm::BasicBlock* intrinsic_done = nullptr;
  const auto intrinsic = generated_[target].math_intrinsic;
  if (intrinsic != runtime::NativeFunction::Intrinsic::None) {
    std::vector<llvm::Value*> operands;
    operands.reserve(callee.parameter_count);
    for (std::size_t index = 0; index < callee.parameter_count; ++index) {
      operands.push_back(Payload(static_cast<ir::RegisterId>(instruction.lhs + index)));
    }
    auto* matches = IntrinsicCondition(*imports_.at(target), operands.front(), intrinsic);
    if (program_.native_mode == NativeProgramMode::Reloadable || roots_.debug_values) {
      matches = builder_.CreateAnd(
          matches, builder_.CreateICmpEQ(LoadSafepointRequests(), builder_.getInt8(0)));
    }
    auto& context = module_.getContext();
    auto* calculate = llvm::BasicBlock::Create(context, "call.math", body_);
    auto* bound = llvm::BasicBlock::Create(context, "call.binding", body_);
    intrinsic_done = llvm::BasicBlock::Create(context, "call.math.done", body_);
    auto* branch = builder_.CreateCondBr(matches, calculate, bound);
    MarkClosedInvariantCall(*branch);
    builder_.SetInsertPoint(calculate);
    Store(instruction.dst, EmitMathIntrinsic(intrinsic, operands), callee.return_type);
    builder_.CreateBr(intrinsic_done);
    builder_.SetInsertPoint(bound);
    PrepareInlineRuntimeCall();
  }
  return intrinsic_done;
}

llvm::Value* FunctionEmitter::BoundCallReceiver(ir::RegisterId callable,
                                                const ir::Function& callee) {
  // 目标来自当前函数中单次定义的 callable；第一个字段是已保根的固定 receiver。
  auto* receiver =
      LoadMemory(builder_.getPtrTy(), ByteAddress(Reference(callable), sizeof(runtime::HeapObject)),
                 MemoryRegion::FieldPayloads);
  return callee.struct_receiver ? BoxedStructPlace(builder_, receiver, callee.value_types.front())
                                : receiver;
}

std::vector<llvm::Value*> FunctionEmitter::CallArguments(const ir::Instruction& instruction,
                                                         CallableTarget selected,
                                                         const BorrowedCall* borrowed,
                                                         const ir::StructReceiver* array_receiver) {
  const auto& callee = program_.functions.at(selected.function);
  std::vector<llvm::Value*> arguments{body_->getArg(0)};
  const auto closure = selected.mode == CallableMode::Closure;
  const auto bound = selected.mode == CallableMode::BoundMethod;
  const auto implicit_receiver_count = static_cast<std::size_t>(closure || bound);
  for (std::size_t index = 0; index < callee.parameter_count; ++index) {
    if (index == 0 && borrowed != nullptr) {
      arguments.push_back(records_.at(instruction_index_));
      continue;
    }
    if (bound && index == 0) {
      arguments.push_back(BoundCallReceiver(instruction.rhs, callee));
      continue;
    }
    const auto reg =
        closure && index == 0
            ? instruction.rhs
            : static_cast<ir::RegisterId>(instruction.lhs + index - implicit_receiver_count);
    const auto& source_type = source_.value_types.at(reg);
    const auto& target_type = callee.value_types.at(index);
    if (index == 0 && callee.struct_receiver) {
      arguments.push_back(
          array_receiver == nullptr ? StructCallReceiver(instruction, reg, target_type) : nullptr);
      continue;
    }
    auto* value = Load(reg);
    const auto erases_struct =
        source_type.value_layout != nullptr && target_type.value_layout == nullptr;
    if (erases_struct) {
      // 后续实参装箱可能收集；擦除后的实参在进入被调帧前由暂存区保根。
      auto* encoded = EncodeChecked(value, source_type);
      Pack(encoded, index);
      arguments.push_back(DecodeValue(builder_, encoded, target_type));
    } else {
      arguments.push_back(ConvertValue(value, source_type, target_type));
    }
  }
  if (!callee.native_symbol.empty()) {
    arguments.push_back(imports_.at(selected.function));
  }
  if (borrowed != nullptr) {
    // 调用者已发布自己的帧；借用入口沿用该深度快照，避免字段写入使深度读取失去循环不变性。
    arguments.push_back(builder_.CreateAdd(entry_depth_, builder_.getInt64(1)));
  }
  // 帧计划按所有调用的最大返回形状预留暂存区，包含超过 Value ABI 的结构体。
  arguments.push_back(result_);
  return arguments;
}

void FunctionEmitter::StoreCallResult(ir::RegisterId reg,
                                      const SourceType& type,
                                      llvm::Value* address) {
  if (type.kind == Kind::Never) {
    return;
  }
  if (type.kind == Kind::Void) {
    Store(reg, builder_.getFalse(), type);
  } else {
    auto* value = builder_.CreateLoad(ValueType(module_.getContext(), type), address);
    AssumeNonNull(builder_, value, type);
    Store(reg, value, type);
  }
}

void FunctionEmitter::EmitLeafCall(const ir::Instruction& instruction,
                                   CallableTarget selected,
                                   std::span<llvm::Value*> arguments,
                                   const ir::StructReceiver* array_receiver) {
  auto target = generated_[selected.function];
  const auto borrowed =
      SelectCallEntry(selected, instruction_index_).entry == CallEntry::BorrowedLeaf;
  if (borrowed) {
    target.body = target.borrowed;
    target.leaf = target.borrowed_leaf;
    target.leaf_guard = nullptr;
    target.budgeted_recursion = false;
  }
  const auto& callee = program_.functions.at(selected.function);
  auto* result = arguments.back();
  auto& context = module_.getContext();
  auto* leaf = llvm::BasicBlock::Create(context, "call.leaf", body_);
  auto* observable = llvm::BasicBlock::Create(context, "call.observable", body_);
  auto* merge = llvm::BasicBlock::Create(context, "call.done", body_);
  auto* failed = llvm::BasicBlock::Create(context, "call.leaf.failed", body_);
  auto* returned = llvm::BasicBlock::Create(context, "call.leaf.returned", body_);
  std::vector<llvm::Value*> leaf_arguments(arguments.begin(), arguments.end());
  const LeafEntryLayout layout(callee.parameter_count);
  // 调用者已经建立自己的逻辑帧；叶入口直接消费其深度，避免在循环中重新读取执行状态。
  if (!borrowed) {
    leaf_arguments.insert(leaf_arguments.begin() + layout.depth,
                          builder_.CreateAdd(entry_depth_, builder_.getInt64(1)));
  }
  // 调试器及控制请求需要真正的被调用帧；无请求时只执行有界叶片段。
  llvm::Value* ready = builder_.CreateICmpEQ(LoadSafepointRequests(), builder_.getInt8(0));
  if (target.budgeted_recursion) {
    // 纯计算最多展开固定深度；一次预留逻辑和物理栈预算，内层不维护可观察帧。
    auto* depth = builder_.CreateAdd(entry_depth_, builder_.getInt64(kRecursiveLeafDepth + 1));
    ready = builder_.CreateAnd(
        ready, HasStackBudget(depth, kMaximumNativeStackBytes * kRecursiveLeafDepth));
  } else {
    // 每个叶体检查自己的逻辑深度；调用点一次预留整个有界调用链的物理容量。
    const auto frames = target.leaf_forwarding_position ? 2U : 1U;
    ready = builder_.CreateAnd(ready, HasStackCapacity(kMaximumNativeStackBytes * frames));
  }
  if (target.leaf_guard != nullptr) {
    ready = builder_.CreateAnd(ready, builder_.CreateCall(target.leaf_guard, leaf_arguments));
  }
  auto* branch = builder_.CreateCondBr(builder_.CreateNot(ready), observable, leaf,
                                       llvm::MDBuilder(context).createUnlikelyBranchWeights());
  if (target.leaf_guard == nullptr && !target.budgeted_recursion) {
    // 有界叶调用沿用循环的轮询预算；异常分支仍建立完整调用链。
    branch->setMetadata(kNativeBoundedPollMetadata, llvm::MDNode::get(context, {}));
  }
  builder_.SetInsertPoint(leaf);
  if (array_receiver != nullptr) {
    // 叶路径的位置描述符不传给可观察调用，内联后可以完全消除。
    leaf_arguments[1] = StructReceiverPlace(*array_receiver);
  }
  if (target.budgeted_recursion) {
    leaf_arguments.insert(leaf_arguments.begin() + layout.budget,
                          builder_.getInt32(kRecursiveLeafDepth));
  }
  auto* computed = builder_.CreateCall(target.leaf, leaf_arguments);
  builder_.CreateCondBr(
      builder_.CreateICmpEQ(computed, Status(builder_, ExecutionStatus::Returned)), returned,
      failed, llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(failed);
  if (target.budgeted_recursion) {
    // 只重放无状态的纯计算；预算耗尽和算术失败都由完整入口建立真实错误调用链。
    builder_.CreateBr(observable);
  } else {
    PrepareObservableCall();
    auto* position = builder_.CreateLoad(builder_.getInt64Ty(), result);
    llvm::Value* materialized = nullptr;
    if (const auto forwarding = target.leaf_forwarding_position) {
      auto helper = module_.getOrInsertFunction(
          runtime::kNativeForwardedLeafFailureSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
          builder_.getInt8Ty(), builder_.getInt64Ty(), builder_.getInt64Ty());
      materialized = builder_.CreateCall(
          helper, {body_->getArg(0), computed, position, builder_.getInt64(*forwarding)});
    } else {
      materialized = EmitLeafFailure(
          builder_, {
                        .status = computed,
                        .position = position,
                        .roots = llvm::ConstantPointerNull::get(builder_.getPtrTy()),
                        .count = 0,
                    });
    }
    Fail(materialized);
  }
  builder_.SetInsertPoint(returned);
  StoreCallResult(instruction.dst, callee.return_type, result);
  builder_.CreateBr(merge);
  builder_.SetInsertPoint(observable);
  PrepareObservableCall();
  if (tier_ == NativeCodeTier::Baseline && IsNamedBaselineCall(callee, program_.native_mode)) {
    MarkGuardFailure(*EmitNamedBaselineCall(instruction, selected));
  } else {
    if (array_receiver != nullptr) {
      arguments[1] = StructReceiverPlace(*array_receiver);
    }
    auto* called = builder_.CreateCall(target.body, arguments);
    if (borrowed || callee.struct_receiver || target.leaf_forwarding_position) {
      // 保持观察路径独立，避免把栈登记、借用状态或接收位置物化内联到可分块的循环。
      called->addFnAttr(llvm::Attribute::NoInline);
      MarkGuardFailure(*called);
    }
    CheckStatus(called);
    StoreCallResult(instruction.dst, callee.return_type, result);
  }
  PollAfterRuntimeCall();
  builder_.CreateBr(merge);
  builder_.SetInsertPoint(merge);
}

void FunctionEmitter::EmitForwardedLeafCall(const ir::Instruction& instruction,
                                            CallableTarget selected) {
  const auto& callee = program_.functions[selected.function];
  auto arguments = CallArguments(instruction, selected, nullptr);
  auto* result = leaf_result_;
  arguments.back() = result;
  const LeafEntryLayout layout(callee.parameter_count);
  arguments.insert(arguments.begin() + layout.depth,
                   builder_.CreateAdd(entry_depth_, builder_.getInt64(1)));
  auto* status = builder_.CreateCall(generated_[selected.function].leaf, arguments);
  auto& context = module_.getContext();
  auto* failed = llvm::BasicBlock::Create(context, "leaf.forward.failed", body_);
  auto* returned = llvm::BasicBlock::Create(context, "leaf.forward.returned", body_);
  builder_.CreateCondBr(builder_.CreateICmpEQ(status, Status(builder_, ExecutionStatus::Returned)),
                        returned, failed, llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(failed);
  // 结果槽保存内层的失败位置。上层在冷路径登记两帧，保留已经执行的捕获写入。
  auto* position = LoadMemory(builder_.getInt64Ty(), result, MemoryRegion::Values);
  StoreMemory(position, Output(), MemoryRegion::Values);
  Finish(status);
  builder_.SetInsertPoint(returned);
  StoreCallResult(instruction.dst, callee.return_type, result);
}

bool FunctionEmitter::CanInlineForwardedComputedRead(const ir::Instruction& instruction) const {
  return roots_.bounded_polls && instruction.opcode == Opcode::Call &&
         generated_[instruction.index].can_inline_forwarded_computed_read;
}

llvm::Value* FunctionEmitter::CheckedCallableIndex(llvm::Value* callable,
                                                   llvm::BasicBlock* general) {
  using runtime::NativeMemoryLayout;
  auto* pointer = builder_.getPtrTy();
  auto* environment =
      LoadMemory(pointer, ByteAddress(callable, NativeMemoryLayout::kObjectNativePayload),
                 MemoryRegion::HeapHeader);
  auto* instance =
      LoadMemory(pointer, ByteAddress(body_->getArg(0), NativeMemoryLayout::kExecutionInstance),
                 MemoryRegion::Execution);
  auto* state = LoadMemory(pointer, ByteAddress(instance, NativeMemoryLayout::kInstanceAnchor),
                           MemoryRegion::Execution);
  auto* inspect = llvm::BasicBlock::Create(module_.getContext(), "closure.inspect", body_);
  builder_.CreateCondBr(builder_.CreateICmpEQ(environment, state), inspect, general,
                        llvm::MDBuilder(module_.getContext()).createLikelyBranchWeights());
  builder_.SetInsertPoint(inspect);
  return LoadMemory(builder_.getInt32Ty(), ByteAddress(callable, NativeMemoryLayout::kObjectLength),
                    MemoryRegion::HeapHeader);
}

void FunctionEmitter::EmitForwardedComputedRead(const ir::Instruction& instruction) {
  using runtime::NativeMemoryLayout;
  auto* pointer = builder_.getPtrTy();
  auto* reader = Reference(instruction.lhs + 1);
  auto& context = module_.getContext();
  auto* inspect = llvm::BasicBlock::Create(context, "forward.read.inspect", body_);
  auto* read = llvm::BasicBlock::Create(context, "forward.read.fixed", body_);
  auto* ready = llvm::BasicBlock::Create(context, "forward.read.ready", body_);
  auto* call = llvm::BasicBlock::Create(context, "forward.read.call", body_);
  auto* done = llvm::BasicBlock::Create(context, "forward.read.done", body_);
  builder_.CreateCondBr(builder_.CreateIsNotNull(reader), inspect, call);
  builder_.SetInsertPoint(inspect);
  auto* function = CheckedCallableIndex(reader, call);
  auto* selected = builder_.CreateSwitch(function, call);
  builder_.SetInsertPoint(read);
  auto* slot = builder_.CreatePHI(builder_.getInt32Ty(), 0);
  for (const auto& group : generated_[function_index_].computed_readers) {
    auto* target = llvm::BasicBlock::Create(context, "forward.read.slot", body_);
    builder_.SetInsertPoint(target);
    builder_.CreateBr(read);
    slot->addIncoming(builder_.getInt32(group.slot), target);
    for (const auto index : group.functions) {
      selected->addCase(builder_.getInt32(index), target);
    }
  }
  builder_.SetInsertPoint(read);
  // 调用域和编号已绑定捕获字段的类型，封闭映像的字段载荷可直接定址。
  auto* owner = LoadMemory(pointer, ByteAddress(reader, sizeof(runtime::HeapObject)),
                           MemoryRegion::CallableCaptures);
  auto* load = llvm::BasicBlock::Create(context, "closure.read.cell", body_);
  builder_.CreateCondBr(builder_.CreateIsNotNull(owner), load, call);
  builder_.SetInsertPoint(load);
  auto* fields = ByteAddress(owner, NativeMemoryLayout::kInlineObjectFields);
  auto* cell = LoadMemory(pointer, builder_.CreateInBoundsGEP(pointer, fields, slot),
                          MemoryRegion::FieldPayloads);
  auto entry = module_.getOrInsertFunction(runtime::kNativeTryReadOrderedDoubleSymbol,
                                           builder_.getInt8Ty(), pointer, pointer, pointer);
  auto* hit = builder_.CreateCall(entry, {body_->getArg(0), cell, result_});
  builder_.CreateCondBr(builder_.CreateICmpNE(hit, builder_.getInt8(0)), ready, call,
                        llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(ready);
  StoreCallResult(instruction.dst, source_.value_types[instruction.dst], result_);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(call);
  // 请求观察、冷缓存和任意 reader 进入真实 mapper，保留两层脚本帧及错误位置。
  if (!IsBoundaryPollRequired(instruction_index_)) {
    Poll();
  }
  PrepareObservableCall();
  EmitCall(instruction, {.function = instruction.index});
  const auto next = instruction_index_ + 1;
  if (!IsBoundaryPollRequired(next)) {
    PollAtNextInstruction();
  }
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
}

llvm::CallInst* FunctionEmitter::EmitNamedBaselineCall(const ir::Instruction& instruction,
                                                       CallableTarget selected) {
  const auto& callee = program_.functions.at(selected.function);
  llvm::Value* receiver_place = nullptr;
  for (std::size_t index = 0; index < callee.parameter_count; ++index) {
    const auto reg = static_cast<ir::RegisterId>(instruction.lhs + index);
    const auto& type = callee.value_types.at(index);
    if (index == 0 && callee.struct_receiver) {
      receiver_place = StructCallReceiver(instruction, reg, type);
      Pack(llvm::Constant::getNullValue(NativeRecordType(module_.getContext())), index);
      continue;
    }
    auto* value = ConvertValue(Load(reg), source_.value_types.at(reg), type);
    Pack(EncodeChecked(value, type), index);
  }
  llvm::Value* arguments = arguments_;
  if (receiver_place != nullptr) {
    // 根区保持普通值；内部位置描述符只进入不被 GC 扫描的同步实参副本。
    Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
    auto* records = NativeRecordType(module_.getContext());
    arguments = allocation.CreateAlloca(llvm::ArrayType::get(records, callee.parameter_count));
    for (std::size_t index = 1; index < callee.parameter_count; ++index) {
      builder_.CreateStore(
          builder_.CreateLoad(records, builder_.CreateConstGEP1_64(records, arguments_, index)),
          builder_.CreateConstGEP1_64(records, arguments, index));
    }
    auto* encoded = llvm::Constant::getNullValue(records);
    llvm::Value* receiver = builder_.CreateInsertValue(
        encoded, builder_.CreatePtrToInt(receiver_place, builder_.getInt64Ty()), 0);
    receiver = builder_.CreateInsertValue(
        receiver,
        builder_.getInt8(static_cast<std::uint8_t>(runtime::NativeValueKind::StructPlace)), 1);
    builder_.CreateStore(receiver, arguments);
  }
  const auto virtual_call = instruction.opcode == Opcode::CallVirtual;
  const auto declaration = virtual_call ? program_.selector_declarations.at(instruction.index)
                                        : callee.identity.declaration;
  const auto symbol =
      virtual_call ? runtime::kNativeCallVirtualV3Symbol : runtime::kNativeCallDeclarationSymbol;
  auto helper = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), builder_.getPtrTy(),
                                            builder_.getInt64Ty(), builder_.getPtrTy(),
                                            builder_.getInt64Ty(), builder_.getPtrTy());
  auto* call = builder_.CreateCall(helper, {
                                               body_->getArg(0),
                                               builder_.getInt64(declaration.value),
                                               arguments,
                                               builder_.getInt64(callee.parameter_count),
                                               result_,
                                           });
  CompleteCall(call, instruction.dst);
  return call;
}

llvm::BasicBlock* FunctionEmitter::GuardBaselineCall(const ir::Instruction& instruction,
                                                     CallableTarget selected) {
  auto& context = module_.getContext();
  auto* current = llvm::BasicBlock::Create(context, "call.current", body_);
  auto* latest = llvm::BasicBlock::Create(context, "call.latest", body_);
  auto* done = llvm::BasicBlock::Create(context, "call.version.done", body_);
  auto* published = LoadMemory(
      builder_.getInt8Ty(),
      ByteAddress(ProgramData(), runtime::NativeMemoryLayout::kProgramCurrentPublication),
      MemoryRegion::Execution);
  builder_.CreateCondBr(builder_.CreateICmpNE(published, builder_.getInt8(0)), current, latest,
                        llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(latest);
  PrepareObservableCall();
  MarkGuardFailure(*EmitNamedBaselineCall(instruction, selected));
  PollAfterRuntimeCall();
  builder_.CreateBr(done);
  builder_.SetInsertPoint(current);
  return done;
}

llvm::CallInst* FunctionEmitter::CreateDirectCall(const ir::Instruction& instruction,
                                                  llvm::Function& target,
                                                  std::span<llvm::Value* const> arguments) {
  auto* call = builder_.CreateCall(&target, {arguments.data(), arguments.size()});
  if (IsClosedLinkedProgram(program_.native_mode, placement_) &&
      instruction.opcode == Opcode::Call && !direct_calls_.empty()) {
    if (const auto callback = direct_calls_[instruction_index_]) {
      call->setMetadata(kClosureUpdateTargetMetadata,
                        llvm::MDNode::get(module_.getContext(),
                                          llvm::ValueAsMetadata::get(
                                              generated_[callback->function].nullary_entry)));
    }
  }
  return call;
}

std::span<const CallableTarget> FunctionEmitter::ClosedNullaryTargets(
    std::size_t instruction_index) const {
  const auto found = closed_nullary_targets_.find(instruction_index);
  return found == closed_nullary_targets_.end() ? std::span<const CallableTarget>{} : found->second;
}

void FunctionEmitter::EmitClosedNullaryCall(const ir::Instruction& instruction,
                                            std::span<const CallableTarget> targets) {
  auto& context = module_.getContext();
  auto* fallback = llvm::BasicBlock::Create(context, "closure.general", body_);
  auto* done = llvm::BasicBlock::Create(context, "closure.done", body_);
  auto* callable = CheckedReference(instruction.rhs);
  // 只有当前实例内、编号明确的闭包使用 typed 入口；跨实例与其他 callable 仍走域验证。
  auto* function = CheckedCallableIndex(callable, fallback);
  constexpr auto kMaximumTypedClosureTargets = kMaximumInlineInstructions / 8;
  if (targets.size() > kMaximumTypedClosureTargets) {
    // 仅候选编号进入同一个 typed 调用块，避免按整个程序大小复制稀疏指针表。
    auto* selected =
        builder_.CreateSwitch(function, fallback, static_cast<unsigned>(targets.size()));
    auto* ready = llvm::BasicBlock::Create(context, "closure.typed", body_);
    builder_.SetInsertPoint(ready);
    auto* entry = builder_.CreatePHI(builder_.getPtrTy(), static_cast<unsigned>(targets.size()));
    for (const auto target : targets) {
      auto* branch = llvm::BasicBlock::Create(context, "closure.select", body_);
      selected->addCase(builder_.getInt32(target.function), branch);
      builder_.SetInsertPoint(branch);
      builder_.CreateBr(ready);
      entry->addIncoming(generated_[target.function].body, branch);
    }
    builder_.SetInsertPoint(ready);
    PrepareObservableCall();
    const auto target = targets.front();
    const auto arguments = CallArguments(instruction, target, nullptr);
    auto* signature = generated_[target.function].body->getFunctionType();
    CheckStatus(builder_.CreateCall(signature, entry, arguments));
    StoreCallResult(instruction.dst, program_.functions[target.function].return_type,
                    arguments.back());
    builder_.CreateBr(done);
  } else {
    auto* selected =
        builder_.CreateSwitch(function, fallback, static_cast<unsigned>(targets.size()));
    for (const auto target : targets) {
      auto* branch = llvm::BasicBlock::Create(context, "closure.typed", body_);
      selected->addCase(builder_.getInt32(target.function), branch);
      builder_.SetInsertPoint(branch);
      if (!IsLeafCall(target, instruction_index_)) {
        PrepareObservableCall();
      }
      EmitCall(instruction, target);
      builder_.CreateBr(done);
    }
  }
  builder_.SetInsertPoint(fallback);
  PrepareObservableCall();
  auto helper =
      module_.getOrInsertFunction(runtime::kNativeCallNullarySymbol, builder_.getInt8Ty(),
                                  builder_.getPtrTy(), builder_.getPtrTy(), builder_.getPtrTy());
  CompleteCall(builder_.CreateCall(helper, {body_->getArg(0), callable, result_}), instruction.dst);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
}

llvm::Value* FunctionEmitter::EmitBodyCall(const ir::Instruction& instruction,
                                           CallableTarget selected,
                                           const CallSelection& selection,
                                           std::span<llvm::Value* const> arguments) {
  const auto& target = generated_[selected.function];
  if (selection.borrowed != nullptr) {
    const auto& update = selection.borrowed->update_callback;
    if (update) {
      // 包装与回调均保留独立逻辑帧；临时 callable 身份由字段地址表替代。
      std::vector<llvm::Type*> parameters;
      parameters.reserve(arguments.size());
      for (auto* argument : arguments) {
        parameters.push_back(argument->getType());
      }
      auto* type = llvm::FunctionType::get(builder_.getInt8Ty(), parameters, false);
      const auto name =
          target.body->getName().str() + ".borrowed.update." + std::to_string(*update);
      auto* body = llvm::cast<llvm::Function>(module_.getOrInsertFunction(name, type).getCallee());
      body->setMetadata(
          kBorrowedUpdateTargetMetadata,
          llvm::MDNode::get(module_.getContext(),
                            {
                                llvm::ConstantAsMetadata::get(builder_.getInt32(selected.function)),
                                llvm::ConstantAsMetadata::get(builder_.getInt32(*update)),
                            }));
      return builder_.CreateCall(body, arguments);
    }
  }
  auto* body = selection.entry == CallEntry::Borrowed ? target.borrowed : target.body;
  auto* call = CreateDirectCall(instruction, *body, arguments);
  if (frame_storage_plan_ && frame_storage_plan_->byte_view == instruction_index_) {
    // 调用点独占视图的生存期，内联构造可共享帧状态并消除常量实参的解包。
    call->addFnAttr(llvm::Attribute::AlwaysInline);
  }
  return call;
}

void FunctionEmitter::EmitCall(const ir::Instruction& instruction, CallableTarget selected) {
  if (kind_ == NativeEntryKind::HostLeaf) {
    EmitHostLeafCall(instruction, selected);
    return;
  }
  if ((kind_ == NativeEntryKind::Leaf || kind_ == NativeEntryKind::BorrowedLeaf) &&
      generated_[function_index_].leaf_forwarding_position) {
    EmitForwardedLeafCall(instruction, selected);
    return;
  }
  const auto& callee = program_.functions.at(selected.function);
  const auto& target = generated_[selected.function];
  if (kind_ == NativeEntryKind::Leaf && target.budgeted_recursion &&
      selected.function == function_index_) {
    auto arguments = CallArguments(instruction, selected, nullptr);
    const LeafEntryLayout layout(source_.parameter_count);
    auto* budget = body_->getArg(layout.budget);
    arguments.insert(arguments.begin() + layout.depth, entry_depth_);
    arguments.insert(arguments.begin() + layout.budget,
                     builder_.CreateNUWSub(budget, builder_.getInt32(1)));
    CheckStatus(builder_.CreateCall(target.leaf, arguments));
    StoreCallResult(instruction.dst, callee.return_type, result_);
    return;
  }
  // 即使被调用方使用延迟叶入口，调用者也必须占用深度预算并保留失败时的调用链。
  PrepareTraceFrame();
  auto* intrinsic_done = EmitIntrinsicCall(instruction, selected.function);
  llvm::BasicBlock* baseline_done = nullptr;
  if (tier_ == NativeCodeTier::Baseline && IsNamedBaselineCall(callee, program_.native_mode)) {
    if (!IsLeafCall(selected, instruction_index_)) {
      EmitNamedBaselineCall(instruction, selected);
      return;
    }
    baseline_done = GuardBaselineCall(instruction, selected);
  }
  const auto selection = SelectCallEntry(selected, instruction_index_);
  const auto call_entry = selection.entry;
  const auto leaf_call = call_entry == CallEntry::Leaf || call_entry == CallEntry::BorrowedLeaf;
  const auto* place = instruction.struct_receiver.get();
  const auto* array_receiver =
      leaf_call && target.leaf_guard == nullptr && callee.struct_receiver && place != nullptr &&
              place->kind == ir::StructReceiver::Kind::Index &&
              source_.value_types.at(place->receiver).kind == Kind::Array &&
              place->fields.empty() && !place->type.nullable
          ? place
          : nullptr;
  auto arguments = CallArguments(instruction, selected, selection.borrowed, array_receiver);
  auto* result = leaf_call || call_entry == CallEntry::ScalarField ? leaf_result_ : result_;
  arguments.back() = result;
  auto* import_done = EmitInlineImportCall(instruction, selected, arguments);
  llvm::Value* status = nullptr;
  if (call_entry == CallEntry::Slot) {
    // 槽属于本次发布的不可变映像；复用的机器码从执行实例读取新目标。
    // 旧帧在安全点恢复到基线后按声明调用，因此不借此进入旧快照的命名目标。
    using runtime::NativeFunctionDescription;
    using runtime::NativeImage;
    auto* functions = builder_.CreateLoad(builder_.getPtrTy(),
                                          ByteAddress(image_, offsetof(NativeImage, functions)));
    const auto offset = (sizeof(NativeFunctionDescription) * selected.function) +
                        offsetof(NativeFunctionDescription, typed_entry);
    auto* entry = builder_.CreateLoad(builder_.getPtrTy(), ByteAddress(functions, offset),
                                      "call.typed.entry");
    status = builder_.CreateCall(target.body->getFunctionType(), entry, arguments);
  } else if (leaf_call) {
    EmitLeafCall(instruction, selected, arguments, array_receiver);
  } else if (call_entry == CallEntry::ScalarField) {
    status = EmitScalarFieldCall(instruction, selected, arguments);
  } else {
    status = EmitBodyCall(instruction, selected, selection, arguments);
  }
  if (selection.borrowed != nullptr && !leaf_call) {
    // 被调用方可能在抛错前修改引用字段；错误封套分配前刷新调用者根。
    // 有界借用叶只写标量，调用前保存的引用根在完整片段内仍然有效。
    StoreRoots(instruction_index_);
  }
  if (!leaf_call) {
    CheckStatus(status);
    StoreCallResult(instruction.dst, callee.return_type, result);
  }
  CacheInitializedGlobals(selected.function);
  if (baseline_done != nullptr) {
    builder_.CreateBr(baseline_done);
    builder_.SetInsertPoint(baseline_done);
  }
  if (import_done != nullptr) {
    builder_.CreateBr(import_done);
    builder_.SetInsertPoint(import_done);
  }
  if (intrinsic_done != nullptr) {
    PollAfterRuntimeCall();
    builder_.CreateBr(intrinsic_done);
    builder_.SetInsertPoint(intrinsic_done);
  }
}

}  // namespace vela::compiler::native
