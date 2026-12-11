#include "base/builtin.h"
#include "compiler/native/array_analysis.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/function_emitter.h"
#include "runtime/native/native_symbols.h"

#include <absl/container/flat_hash_map.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Casting.h>

#include "base/execution_limits.h"
#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/field_access.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "compiler/native/stack_emitter.h"
#include "compiler/native/struct_values.h"
#include "runtime/heap/heap.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_deoptimization.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/value/value.h"

namespace vela::compiler::native {

std::size_t FunctionEmitter::PlanAuxiliaryStorage() {
  if (!auxiliary_bytes_) {
    const auto array_bytes = PlanFixedArrayStorage();
    auxiliary_bytes_ =
        array_bytes + PlanJsonViewStorage() +
        (placement_ == NativeCodePlacement::Linked
             ? PlanStringViewStorage() + collection_storage_.bytes + PlanPrivateAsciiStorage()
             : 0);
  }
  return *auxiliary_bytes_;
}

llvm::Value* FunctionEmitter::AllocateAuxiliary(std::size_t bytes) {
  auto* address = ByteAddress(auxiliary_storage_, auxiliary_offset_);
  const auto alignment = runtime::kNativeFrameAlignment;
  auxiliary_offset_ += ((bytes + alignment - 1) / alignment) * alignment;
  return address;
}

llvm::Value* FunctionEmitter::HasStackCapacity(std::uint64_t reserved_bytes) {
  using runtime::NativeMemoryLayout;
  auto* word = builder_.getInt64Ty();
  if (entry_stack_limit_ == nullptr) {
    // 每个执行上下文的预算终身不变；新段使用独立上下文，保留循环提升契约。
    const llvm::IRBuilderBase::InsertPointGuard insertion(builder_);
    builder_.SetInsertPoint(&body_->getEntryBlock(), body_->getEntryBlock().getFirstInsertionPt());
    entry_stack_limit_ =
        LoadMemory(word,
                   ByteAddress(body_->getArg(0), kind_ == NativeEntryKind::HostLeaf
                                                     ? NativeMemoryLayout::kHostStackLimit
                                                     : NativeMemoryLayout::kExecutionStackLimit),
                   MemoryRegion::Execution);
    MarkInvariant(*llvm::cast<llvm::LoadInst>(entry_stack_limit_));
    entry_stack_position_ = builder_.CreateIntrinsic(llvm::Intrinsic::frameaddress,
                                                     {builder_.getPtrTy()}, {builder_.getInt32(0)});
  }
  return builder_.CreateICmpUGT(
      builder_.CreatePtrToInt(entry_stack_position_, word),
      builder_.CreateAdd(entry_stack_limit_, builder_.getInt64(reserved_bytes)));
}

llvm::Value* FunctionEmitter::HasStackBudget(llvm::Value* depth, std::uint64_t reserved_bytes) {
  return builder_.CreateAnd(builder_.CreateICmpULT(depth, builder_.getInt64(kMaxCallFrames)),
                            HasStackCapacity(reserved_bytes));
}

bool FunctionEmitter::CanUseLeafEntry() const {
  if (kind_ == NativeEntryKind::HostLeaf || kind_ == NativeEntryKind::ScalarField) {
    return CanUseSynchronousStackFrame();
  }
  const auto unmanaged_result = kind_ == NativeEntryKind::BorrowedLeaf &&
                                source_.return_type.value_layout != nullptr &&
                                ManagedSlotCount(source_.return_type) == 0;
  if (!CanUseSynchronousStackFrame() ||
      (program_.native_mode == NativeProgramMode::Reloadable && !IsLeafFragment()) ||
      (!IsScalar(source_.return_type) && !unmanaged_result)) {
    return false;
  }
  // 普通入口的控制 Poll 可调用宿主、收集或请求停止，需要完整逻辑帧和根链。
  // 专门的有界 Leaf 在调用方检查控制请求，不能把普通 Closed 入口也当成该证明。
  if (!IsLeafFragment() &&
      std::ranges::any_of(roots_.safepoints, [](std::uint8_t flags) { return flags != 0; })) {
    return false;
  }
  return std::ranges::all_of(source_.instructions, [&](const ir::Instruction& instruction) {
    // 标量 return 不装箱；字段和数组读写可保留副作用，但不能进入用户代码或分配。
    if (instruction.opcode == Opcode::Return) {
      return true;
    }
    if (kind_ == NativeEntryKind::Leaf && generated_[function_index_].budgeted_recursion &&
        instruction.opcode == Opcode::Call && instruction.index == function_index_) {
      return true;
    }
    if ((kind_ == NativeEntryKind::Leaf || kind_ == NativeEntryKind::BorrowedLeaf) &&
        instruction.opcode == Opcode::Call &&
        generated_[function_index_].leaf_forwarding_position) {
      return true;
    }
    if (instruction.opcode == Opcode::GetGlobal) {
      // 惰性初始化器可能 GC；仅在没有活动引用时沿用延迟逻辑帧入口。
      return roots_.count == 0;
    }
    const auto effects = ir::AnalyzeEffects(source_, instruction);
    return !effects.MayCollectOnSuccess();
  });
}

bool FunctionEmitter::CanUseSynchronousStackFrame() const {
  return !roots_.debug_values && ir::CanAnalyzeSynchronousFunction(source_) &&
         frame_bytes_ <= kMaximumNativeStackBytes;
}

bool FunctionEmitter::CanDeferRoots() const {
  if (leaf_entry_ || roots_.count == 0 || kind_ != NativeEntryKind::Initial ||
      !IsClosedLinkedProgram(program_.native_mode, placement_) || !CanUseSynchronousStackFrame()) {
    return false;
  }
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    if (!CanExecuteWithoutCollection(index)) {
      return false;
    }
  }
  return true;
}

bool FunctionEmitter::CanDelayRootRegistration() const {
  const auto closed = IsClosedLinkedProgram(program_.native_mode, placement_);
  if ((tier_ != NativeCodeTier::Optimized && !closed) || kind_ != NativeEntryKind::Initial ||
      !roots_.bounded_polls || !CanUseSynchronousStackFrame()) {
    return false;
  }
  // 只读定型搜索的冷分支和循环轮询都经过 PrepareTraceFrame，首次观察时才登记。
  // 入口即短路的搜索无需清零并挂上一个从未被观察的根链。
  bool has_back_jump = false;
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    const auto& instruction = source_.instructions[index];
    if (closed && instruction.opcode == Opcode::BuiltinCall &&
        IsGuardedArrayScan(static_cast<Builtin>(instruction.index))) {
      return true;
    }
    if (ir::IsBackJump(instruction, index)) {
      if (!closed) {
        return false;
      }
      has_back_jump = true;
    }
  }
  return !has_back_jump;
}

bool FunctionEmitter::CanExecuteWithoutCollection(std::size_t index) const {
  const auto& instruction = source_.instructions[index];
  if (roots_.safepoints[index] != 0 || instruction.construction ||
      instruction.completes_construction) {
    return false;
  }
  switch (instruction.opcode) {
    case Opcode::Call:
      // 保留逻辑帧的托管自递归复用已证明的栈布局；其他入口仍可能分配帧资源。
      return instruction.index == function_index_ &&
             (escape_.borrowed_calls.empty() || !escape_.borrowed_calls[index].has_value());
    case Opcode::GetGlobal:
      return IsGlobalInitialized(index);
    case Opcode::GetField:
    case Opcode::SetField:
      return !instruction.field_declaration.has_value() &&
             !ir::AnalyzeEffects(source_, instruction).MayCollectOnSuccess();
    case Opcode::SetGlobal:
      return !ir::AnalyzeEffects(source_, instruction).MayCollectOnSuccess();
    case Opcode::Return:
      return IsSynchronousTypedReturn(instruction);
    case Opcode::Jump:
    case Opcode::JumpIfFalse:
    case Opcode::JumpIfNull:
      return true;
    case Opcode::EqualValue:
    case Opcode::NotEqualValue: {
      const auto& left = source_.value_types[instruction.lhs];
      const auto& right = source_.value_types[instruction.rhs];
      return left.kind == Kind::Null || right.kind == Kind::Null ||
             (IsScalar(left) && IsScalar(right));
    }
    case Opcode::BuiltinCall:
    case Opcode::EqualString:
    case Opcode::NotEqualString:
      return false;
    default: {
      const auto effects = ir::AnalyzeEffects(source_, instruction);
      return !effects.MayCollectOnSuccess() && !effects.reads_state && !effects.writes_state &&
             !effects.changes_control;
    }
  }
}

llvm::PHINode* FunctionEmitter::EmitFrameBudget() {
  using runtime::NativeMemoryLayout;
  auto& context = module_.getContext();
  auto* execution = body_->getArg(0);
  auto* word = builder_.getInt64Ty();
  auto* failed = llvm::BasicBlock::Create(context, "enter.failed", body_);
  Builder failure(failed);
  auto* error = failure.CreatePHI(builder_.getInt8Ty(), 0);
  const auto entry_position = runtime::EncodeNativeTracePosition(
      {.function = static_cast<std::uint32_t>(function_index_), .instruction = 0});
  if (kind_ == NativeEntryKind::HostLeaf) {
    auto* base = failure.CreateLoad(
        failure.getInt64Ty(),
        failure.CreateConstGEP1_64(failure.getInt8Ty(), execution, NativeMemoryLayout::kHostDepth));
    auto* depth = body_->getArg(HostEntryLayout(source_.parameter_count).depth);
    auto* count = failure.CreateSelect(failure.CreateICmpEQ(depth, base), failure.getInt32(0),
                                       failure.getInt32(1));
    RecordHostFailure(failure, count, entry_position);
  }
  if (IsLeafFragment() || kind_ == NativeEntryKind::ScalarField) {
    auto* position =
        failure.CreateStore(failure.getInt64(entry_position),
                            body_->getArg(static_cast<unsigned>(body_->arg_size() - 1)));
    position->setMetadata(llvm::LLVMContext::MD_tbaa,
                          NativeMemoryTag(context, MemoryRegion::Values));
  }
  failure.CreateRet(error);
  // execution 及固定栈状态由真实入口验证；每次内部调用仍检查动态栈预算。
  llvm::Value* depth = nullptr;
  if (kind_ == NativeEntryKind::HostLeaf) {
    depth = body_->getArg(HostEntryLayout(source_.parameter_count).depth);
  } else if (IsLeafFragment() || kind_ == NativeEntryKind::Borrowed) {
    depth = body_->getArg(LeafEntryLayout(source_.parameter_count).depth);
  } else {
    depth = LoadMemory(word, ByteAddress(execution, NativeMemoryLayout::kExecutionDepth),
                       MemoryRegion::Execution);
  }
  entry_depth_ = depth;
  auto* available = llvm::BasicBlock::Create(context, "depth.available", body_);
  llvm::Value* budget = nullptr;
  if (IsLeafFragment()) {
    // 调用点为整段叶执行预留物理空间；叶体不再重复读取物理预算。
    budget = generated_[function_index_].budgeted_recursion
                 ? builder_.getTrue()
                 : builder_.CreateICmpULT(depth, builder_.getInt64(kMaxCallFrames));
  } else {
    budget =
        HasStackBudget(depth, kind_ == NativeEntryKind::HostLeaf ? 0 : kMaximumNativeStackBytes);
  }
  if (kind_ == NativeEntryKind::HostLeaf || IsLeafFragment() ||
      kind_ == NativeEntryKind::ScalarField) {
    // 有界入口不分配栈段；调用点或包装已验证物理空间，失败位置仍返回调用者。
    error->addIncoming(Status(builder_, ExecutionStatus::StackOverflow), builder_.GetInsertBlock());
    builder_.CreateCondBr(budget, available, failed,
                          llvm::MDBuilder(context).createLikelyBranchWeights());
  } else {
    auto* unavailable = llvm::BasicBlock::Create(context, "depth.unavailable", body_);
    auto* grow = llvm::BasicBlock::Create(context, "stack.grow", body_);
    builder_.CreateCondBr(budget, available, unavailable,
                          llvm::MDBuilder(context).createLikelyBranchWeights());
    builder_.SetInsertPoint(unavailable);
    error->addIncoming(Status(builder_, ExecutionStatus::StackOverflow), unavailable);
    // 逻辑深度仍是语言限制；只有物理空间不足才扩展，不重放已执行的用户指令。
    builder_.CreateCondBr(builder_.CreateICmpULT(depth, builder_.getInt64(kMaxCallFrames)), grow,
                          failed);
    builder_.SetInsertPoint(grow);
    EmitStackGrowth(module_, *body_, builder_, NativeStackContext::Execution);
  }
  builder_.SetInsertPoint(available);
  return error;
}

void FunctionEmitter::EmitFrameEntry() {
  using runtime::NativeMemoryLayout;
  using runtime::NativeTraceFrame;
  auto& context = module_.getContext();
  auto* execution = body_->getArg(0);
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt64Ty();
  auto* initialize = llvm::BasicBlock::Create(context, "initialize", body_);
  auto* error = EmitFrameBudget();
  builder_.CreateBr(initialize);
  builder_.SetInsertPoint(initialize);

  auto allocate = [&](std::size_t bytes, std::size_t alignment) {
    Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
    auto* storage = allocation.CreateAlloca(llvm::ArrayType::get(builder_.getInt8Ty(), bytes));
    storage->setAlignment(llvm::Align(alignment));
    return storage;
  };
  llvm::Value* resources = nullptr;
  llvm::Value* stack_roots_head = nullptr;
  llvm::Value* previous_stack_roots = nullptr;
  const bool on_stack = frame_bytes_ <= kMaximumNativeStackBytes;
  delayed_root_registration_ = !source_.is_async && CanDelayRootRegistration();
  if (IsRecovering()) {
    // 优化帧已预留基线存储，并持有根区间直到恢复返回；此处不分配资源或重复登记根。
  } else if ((leaf_entry_ || deferred_roots_) && roots_.count != 0) {
    // 成功路径没有 GC 安全点；失败分支只写活动前缀，由异常入口临时登记。
    root_slots_ = allocate(roots_.count * sizeof(runtime::Value), alignof(runtime::Value));
  } else if (on_stack && roots_.count != 0) {
    root_slots_ = allocate(roots_.count * sizeof(runtime::Value), alignof(runtime::Value));
    using runtime::NativeStackRoots;
    auto* frame = allocate(sizeof(NativeStackRoots), alignof(NativeStackRoots));
    auto* head = builder_.CreateLoad(
        pointer, ByteAddress(execution, NativeMemoryLayout::kExecutionStackRoots));
    MarkInvariant(*head);
    stack_roots_head_ = head;
    stack_roots_frame_ = frame;
    if (!delayed_root_registration_) {
      previous_stack_roots = LinkStackRoots();
      stack_roots_head = head;
    }
  } else if (!on_stack) {
    resources = allocate(sizeof(runtime::NativeFrame), alignof(runtime::NativeFrame));
    auto* access =
        allocate(sizeof(runtime::NativeFrameAccess), alignof(runtime::NativeFrameAccess));
    auto storage =
        module_.getOrInsertFunction(runtime::kNativeFrameStorageSymbol, builder_.getInt8Ty(),
                                    pointer, word, word, pointer, pointer);
    auto* entered = builder_.CreateCall(storage, {
                                                     execution,
                                                     builder_.getInt64(roots_.count),
                                                     builder_.getInt64(storage_bytes_),
                                                     resources,
                                                     access,
                                                 });
    auto* allocated = llvm::BasicBlock::Create(context, "storage.ready", body_);
    error->addIncoming(entered, builder_.GetInsertBlock());
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(entered, Status(builder_, ExecutionStatus::Returned)), allocated,
        error->getParent());
    builder_.SetInsertPoint(allocated);
    root_slots_ =
        builder_.CreateLoad(pointer, ByteAddress(access, NativeMemoryLayout::kFrameRoots));
    frame_storage_ =
        builder_.CreateLoad(pointer, ByteAddress(access, NativeMemoryLayout::kFrameStorage));
  }
  cleanup_ = llvm::BasicBlock::Create(context, "cleanup", body_);
  Builder cleanup(cleanup_);
  status_ = cleanup.CreatePHI(builder_.getInt8Ty(), 0, "status");
  if (frame_storage_plan_) {
    released_storage_ = cleanup.CreatePHI(pointer, 0, "released.storage");
    released_storage_epoch_ = cleanup.CreatePHI(cleanup.getInt64Ty(), 0, "released.storage.epoch");
  }
  if (construction_depth_ != nullptr) {
    ExitInitializations(cleanup, cleanup.CreateLoad(cleanup.getInt32Ty(), construction_depth_));
    cleanup.CreateStore(cleanup.getInt32(0), construction_depth_);
  }
  if (!leaf_entry_) {
    auto* frame = allocate(sizeof(NativeTraceFrame), alignof(NativeTraceFrame));
    EmitTraceFrame(frame, cleanup, entry_depth_);
  }
  if (stack_roots_head != nullptr) {
    auto* restore_roots = cleanup.CreateStore(previous_stack_roots, stack_roots_head);
    restore_roots->setMetadata(llvm::LLVMContext::MD_tbaa, MemoryTag(MemoryRegion::StackRoots));
  } else if (resources != nullptr) {
    auto release = module_.getOrInsertFunction(runtime::kNativeFrameReleaseSymbol,
                                               cleanup.getVoidTy(), pointer);
    cleanup.CreateCall(release, {resources});
  }
  if (frame_storage_plan_) {
    auto symbol = runtime::kNativeReleaseFrameArraySymbol;
    switch (frame_storage_plan_->lifetime) {
      case FrameStorageLifetime::LastAllocation:
        break;
      case FrameStorageLifetime::RootedResult:
        symbol = runtime::kNativeReleaseArrayResultSymbol;
        break;
      case FrameStorageLifetime::ByteStorage:
        symbol = runtime::kNativeReleaseFrameBytesSymbol;
        break;
    }
    auto release = module_.getOrInsertFunction(symbol, cleanup.getVoidTy(), pointer, pointer,
                                               cleanup.getInt64Ty());
    cleanup.CreateCall(release, {execution, released_storage_, released_storage_epoch_});
  }
  cleanup.CreateRet(status_);
}

void FunctionEmitter::EmitTraceFrame(llvm::Value* frame, Builder& cleanup, llvm::Value* depth) {
  using runtime::NativeTraceFrame;
  trace_frame_ = frame;
  if (!delayed_root_registration_) {
    InitializeTraceFrame(frame);
  }
  Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
  trace_initialized_ = allocation.CreateAlloca(builder_.getInt1Ty());
  builder_.CreateStore(builder_.getFalse(), trace_initialized_);
  instruction_slot_ = ByteAddress(
      frame, offsetof(NativeTraceFrame, position) + offsetof(runtime::TracePosition, instruction));
  auto& context = module_.getContext();
  auto* restore = llvm::BasicBlock::Create(context, "frame.restore", body_);
  auto* restored = llvm::BasicBlock::Create(context, "frame.restored", body_);
  cleanup.CreateCondBr(cleanup.CreateLoad(cleanup.getInt1Ty(), trace_initialized_), restore,
                       restored);
  cleanup.SetInsertPoint(restore);
  auto* previous = cleanup.CreateLoad(
      cleanup.getPtrTy(),
      cleanup.CreateConstGEP1_64(cleanup.getInt8Ty(), frame, offsetof(NativeTraceFrame, previous)));
  StoreExecutionState(cleanup, previous, depth);
  if (delayed_root_registration_ && stack_roots_frame_ != nullptr) {
    auto* previous_roots = cleanup.CreateLoad(
        cleanup.getPtrTy(),
        cleanup.CreateConstGEP1_64(cleanup.getInt8Ty(), stack_roots_frame_,
                                   offsetof(runtime::NativeStackRoots, previous)));
    cleanup.CreateStore(previous_roots, stack_roots_head_)
        ->setMetadata(llvm::LLVMContext::MD_tbaa, MemoryTag(MemoryRegion::StackRoots));
  }
  cleanup.CreateBr(restored);
  cleanup.SetInsertPoint(restored);
}

void FunctionEmitter::ClearErasedArguments() {
  builder_.CreateMemSet(arguments_, builder_.getInt8(0),
                        temporary_count_ * sizeof(runtime::NativeValue),
                        llvm::Align(alignof(runtime::NativeValue)));
}

void FunctionEmitter::PrepareErasedArguments(const ir::Instruction& instruction) {
  if (erased_arguments_ && HasErasedArguments(instruction)) {
    ClearErasedArguments();
  }
}

bool FunctionEmitter::HasErasedArguments(const ir::Instruction& instruction) const {
  // 调用点已验证字段布局和就绪状态；片段只传递标量及纯标量内联值，不装箱。
  if (kind_ == NativeEntryKind::ScalarField || instruction.inline_value ||
      ir::HasInlineArraySearchKey(source_, instruction)) {
    return false;
  }
  const auto is_struct = [&](ir::RegisterId reg) {
    return source_.value_types.at(reg).value_layout != nullptr;
  };
  switch (instruction.opcode) {
    case Opcode::Call: {
      const auto& callee = program_.functions.at(instruction.index);
      for (ir::RegisterId index = 0; index < callee.parameter_count; ++index) {
        if (is_struct(instruction.lhs + index) &&
            (program_.native_mode == NativeProgramMode::Reloadable ||
             callee.value_types.at(index).value_layout == nullptr)) {
          return true;
        }
      }
      return false;
    }
    case Opcode::CallIndirect:
    case Opcode::CallVirtual:
    case Opcode::BuiltinCall:
    case Opcode::AsyncCall:
    case Opcode::StringInterpolate:
      for (ir::RegisterId index = 0; index < ir::CallArgumentCount(instruction); ++index) {
        if (is_struct(instruction.lhs + index)) {
          return true;
        }
      }
      return false;
    case Opcode::Await:
      return std::ranges::any_of(roots_.suspended, [&](const auto& saved) {
        return std::ranges::any_of(saved, is_struct);
      });
    case Opcode::EqualValue:
    case Opcode::NotEqualValue:
      return ir::AnalyzeEffects(source_, instruction).MayCollectOnSuccess();
    case Opcode::SetField: {
      if (!is_struct(instruction.lhs)) {
        return false;
      }
      if (instruction.field_declaration ||
          source_.value_types.at(instruction.dst).kind != Kind::Class) {
        return true;
      }
      const auto storage = field_targets_.Describe(source_, instruction);
      return storage.owner == nullptr || !storage.HasInlineValue();
    }
    case Opcode::SetGlobal:
    case Opcode::Print:
    case Opcode::NewFuture:
    case Opcode::IsType:
    case Opcode::CheckedCast:
    case Opcode::ExceptionValue:
    case Opcode::Throw:
    case Opcode::Rethrow:
      return is_struct(instruction.lhs);
    default:
      return false;
  }
}

void FunctionEmitter::InitializeErasedRoots() {
  if (erased_root_count_ == 0) {
    return;
  }
  Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
  auto* ranges = allocation.CreateAlloca(
      llvm::ArrayType::get(builder_.getInt8Ty(), erased_root_count_ * sizeof(runtime::RootRange)));
  ranges->setAlignment(llvm::Align(alignof(runtime::RootRange)));
  auto attach = module_.getOrInsertFunction(
      runtime::kNativeRootsAttachSymbol, builder_.getVoidTy(), builder_.getPtrTy(),
      builder_.getPtrTy(), builder_.getInt64Ty(), builder_.getInt64Ty(), builder_.getPtrTy());
  auto leave = module_.getOrInsertFunction(runtime::kNativeRootsExitSymbol, builder_.getVoidTy(),
                                           builder_.getPtrTy());
  Builder release(&*cleanup_->getFirstNonPHIIt());
  std::size_t range_index = 0;
  const auto retain = [&](llvm::Value* values, std::size_t count, std::size_t stride) {
    auto* range = ByteAddress(ranges, range_index++ * sizeof(runtime::RootRange));
    builder_.CreateCall(attach, {
                                    body_->getArg(0),
                                    values,
                                    builder_.getInt64(count),
                                    builder_.getInt64(stride),
                                    range,
                                });
    release.CreateCall(leave, {range});
  };
  const auto clear = [&](llvm::Value* values, std::size_t bytes) {
    builder_.CreateMemSet(values, builder_.getInt8(0), bytes,
                          llvm::Align(alignof(runtime::NativeValue)));
  };
  // 普通根保存内联叶字段；这些区间单独持有擦除后产生的对象身份。
  // 参数逐个装箱、调试快照及恢复快照均可能在填充途中再次分配。
  if (erased_arguments_) {
    ClearErasedArguments();
    retain(arguments_, temporary_count_, sizeof(runtime::NativeValue));
  }
  if (debug_values_ != nullptr) {
    clear(debug_values_, source_.register_count * sizeof(runtime::NativeDebugValue));
    retain(debug_values_, source_.register_count, sizeof(runtime::NativeDebugValue));
  }
  if (IsRecovering()) {
    auto* values = builder_.CreateLoad(
        builder_.getPtrTy(),
        ByteAddress(body_->getArg(1), offsetof(runtime::NativeCheckpoint, values)));
    retain(values, source_.register_count, sizeof(runtime::NativeValue));
  } else if (checkpoint_values_ != nullptr) {
    clear(checkpoint_values_, source_.register_count * sizeof(runtime::NativeValue));
    retain(checkpoint_values_, source_.register_count, sizeof(runtime::NativeValue));
  }
}

llvm::Value* FunctionEmitter::LinkStackRoots() {
  using runtime::NativeStackRoots;
  auto* frame = stack_roots_frame_;
  auto* previous = LoadMemory(builder_.getPtrTy(), stack_roots_head_, MemoryRegion::StackRoots);
  // 同步执行和每次 async 原生片段按栈序退出，共用 Heap 的 LIFO 根链。
  // 首次挂链前清空全部槽，随后每个实际 GC 边界只保存其活动值。
  static_assert(static_cast<std::uint8_t>(runtime::ValueKind::Null) == 0);
  builder_.CreateMemSet(root_slots_, builder_.getInt8(0), roots_.count * sizeof(runtime::Value),
                        llvm::Align(alignof(runtime::Value)));
  builder_.CreateStore(root_slots_, ByteAddress(frame, offsetof(NativeStackRoots, values)));
  builder_.CreateStore(builder_.getInt64(roots_.count),
                       ByteAddress(frame, offsetof(NativeStackRoots, count)));
  builder_.CreateStore(previous, ByteAddress(frame, offsetof(NativeStackRoots, previous)));
  StoreMemory(frame, stack_roots_head_, MemoryRegion::StackRoots);
  return previous;
}

void FunctionEmitter::InitializeTraceFrame(llvm::Value* frame) {
  using runtime::NativeTraceFrame;
  StoreMemory(image_, ByteAddress(frame, offsetof(NativeTraceFrame, image)),
              MemoryRegion::Execution);
  auto* null_pointer = llvm::ConstantPointerNull::get(builder_.getPtrTy());
  StoreMemory(null_pointer, ByteAddress(frame, offsetof(NativeTraceFrame, checkpoint)),
              MemoryRegion::Execution);
  StoreMemory(null_pointer, ByteAddress(frame, offsetof(NativeTraceFrame, debug_values)),
              MemoryRegion::Execution);
  StoreMemory(builder_.getInt64(0), ByteAddress(frame, offsetof(NativeTraceFrame, debug_count)),
              MemoryRegion::Execution);
  StoreMemory(builder_.getInt32(static_cast<std::uint32_t>(function_index_)),
              ByteAddress(frame, offsetof(NativeTraceFrame, position) +
                                     offsetof(runtime::TracePosition, function)),
              MemoryRegion::Execution);
  InitializeDebugValues();
}

void FunctionEmitter::StoreExecutionState(Builder& builder,
                                          llvm::Value* frame,
                                          llvm::Value* depth) {
  using runtime::NativeMemoryLayout;
  auto* execution = body_->getArg(0);
  auto* tag = MemoryTag(MemoryRegion::Execution);
  auto* frame_store =
      builder.CreateStore(frame, builder.CreateConstGEP1_64(builder.getInt8Ty(), execution,
                                                            NativeMemoryLayout::kExecutionFrame));
  frame_store->setMetadata(llvm::LLVMContext::MD_tbaa, tag);
  auto* depth_store =
      builder.CreateStore(depth, builder.CreateConstGEP1_64(builder.getInt8Ty(), execution,
                                                            NativeMemoryLayout::kExecutionDepth));
  depth_store->setMetadata(llvm::LLVMContext::MD_tbaa, tag);
}

void FunctionEmitter::PrepareTraceFrame() {
  if (kind_ == NativeEntryKind::HostLeaf) {
    return;
  }
  using runtime::NativeMemoryLayout;
  using runtime::NativeTraceFrame;
  auto& context = module_.getContext();
  auto* initialize = llvm::BasicBlock::Create(context, "frame.initialize", body_);
  auto* ready = llvm::BasicBlock::Create(context, "frame.ready", body_);
  builder_.CreateCondBr(builder_.CreateLoad(builder_.getInt1Ty(), trace_initialized_), ready,
                        initialize);
  builder_.SetInsertPoint(initialize);
  // 入口始终检查栈预算；只有可观察边界才链接逻辑帧。纯返回分支不写执行栈，
  // 嵌套调用、异常、调试和恢复仍看到完整调用链，且一次调用最多登记一次。
  auto* execution = body_->getArg(0);
  auto* frame_address = ByteAddress(execution, NativeMemoryLayout::kExecutionFrame);
  auto* pointer = builder_.getPtrTy();
  auto* previous = LoadMemory(pointer, frame_address, MemoryRegion::Execution);
  auto* frame = trace_frame_;
  if (delayed_root_registration_) {
    InitializeTraceFrame(frame);
    if (stack_roots_frame_ != nullptr) {
      LinkStackRoots();
    }
  }
  StoreMemory(previous, ByteAddress(frame, offsetof(NativeTraceFrame, previous)),
              MemoryRegion::Execution);
  auto* next_depth = builder_.CreateAdd(entry_depth_, builder_.getInt64(1));
  StoreExecutionState(builder_, frame, next_depth);
  builder_.CreateStore(builder_.getTrue(), trace_initialized_);
  builder_.CreateBr(ready);
  builder_.SetInsertPoint(ready);
}

void FunctionEmitter::CacheImports() {
  bool inline_import = false;
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    const auto target = CallTarget(index);
    if (!target || imports_.contains(target->function)) {
      continue;
    }
    const auto& callee = program_.functions.at(target->function);
    if (callee.native_symbol.empty()) {
      continue;
    }
    // 绑定随实例创建后不可变；闭包临时切换实例会在返回时恢复，作用域内可复用。
    imports_.emplace(target->function,
                     LoadImport(builder_, body_->getArg(0), target->function, placement_));
    inline_import = inline_import || CanInlineImportCall(callee);
  }
  if (inline_import) {
    using runtime::NativeTraceFrame;
    Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
    auto* frame = allocation.CreateAlloca(
        llvm::ArrayType::get(builder_.getInt8Ty(), sizeof(NativeTraceFrame)), nullptr,
        "import.frame");
    frame->setAlignment(llvm::Align(alignof(NativeTraceFrame)));
    import_frame_ = frame;
    // 封闭调用没有宿主检查点和调试槽；同一调用者内的宿主调用顺序借用此帧。
    // 重入会构造新的调用者帧，不能覆盖仍在执行的外层宿主帧。
    InitializeTraceFrame(frame);
    builder_.CreateStore(trace_frame_, ByteAddress(frame, offsetof(NativeTraceFrame, previous)));
  }
}

void FunctionEmitter::CacheFields() {
  if (std::ranges::none_of(source_.instructions, [](const auto& instruction) {
        return (instruction.opcode == Opcode::GetField || instruction.opcode == Opcode::SetField) &&
               instruction.field_declaration.has_value();
      })) {
    return;
  }
  if (tier_ != NativeCodeTier::Optimized) {
    auto caches =
        module_.getOrInsertFunction(runtime::kNativeFieldCachesSymbol, builder_.getPtrTy(),
                                    builder_.getPtrTy(), builder_.getInt32Ty());
    field_caches_ = builder_.CreateCall(
        caches, {body_->getArg(0), builder_.getInt32(static_cast<std::uint32_t>(function_index_))});
    return;
  }
  absl::flat_hash_map<ir::ClassId, llvm::Value*> classes;
  auto* program = ProgramData();
  auto* table = builder_.CreateLoad(
      builder_.getPtrTy(),
      ByteAddress(program, runtime::NativeMemoryLayout::kProgramDirectFieldLayouts));
  MarkInvariant(*table);
  for (const auto& instruction : source_.instructions) {
    if ((instruction.opcode != Opcode::GetField && instruction.opcode != Opcode::SetField) ||
        !instruction.field_declaration) {
      continue;
    }
    const auto declaration = *instruction.field_declaration;
    if (field_layouts_.contains(declaration)) {
      continue;
    }
    const auto target = field_targets_.declarations.at(declaration);
    const auto [owner, inserted] = classes.try_emplace(target.owner, nullptr);
    if (inserted) {
      auto* address = builder_.CreateConstGEP1_64(builder_.getPtrTy(), table, target.owner);
      auto* layout = builder_.CreateLoad(builder_.getPtrTy(), address);
      // 具体函数版本的布局表不可变；对象迁移只改变对象的 layout 和字段块。
      MarkInvariant(*layout);
      owner->second = layout;
    }
    field_layouts_.emplace(declaration,
                           DirectField{
                               .layout = owner->second,
                               .slot = target.slot,
                               .count = program_.layouts.classes.at(target.owner).field_count,
                           });
  }
}

llvm::Value* FunctionEmitter::InitializationsAddress(Builder& builder) {
  return builder.CreateConstGEP1_64(builder.getInt8Ty(), ControlState(),
                                    offsetof(runtime::NativeControlState, initializations));
}

void FunctionEmitter::BeginConstruction() {
  auto* address = InitializationsAddress(builder_);
  auto* active = builder_.CreateLoad(builder_.getInt64Ty(), address);
  builder_.CreateStore(builder_.CreateAdd(active, builder_.getInt64(1)), address);
  auto* depth = builder_.CreateLoad(builder_.getInt32Ty(), construction_depth_);
  builder_.CreateStore(builder_.CreateAdd(depth, builder_.getInt32(1)), construction_depth_);
}

void FunctionEmitter::ExitInitializations(Builder& builder, llvm::Value* count) {
  auto* address = InitializationsAddress(builder);
  auto* active = builder.CreateLoad(builder.getInt64Ty(), address);
  builder.CreateStore(builder.CreateSub(active, builder.CreateZExt(count, builder.getInt64Ty())),
                      address);
}

void FunctionEmitter::EndConstruction() {
  ExitInitializations(builder_, builder_.getInt32(1));
  auto* depth = builder_.CreateLoad(builder_.getInt32Ty(), construction_depth_);
  builder_.CreateStore(builder_.CreateSub(depth, builder_.getInt32(1)), construction_depth_);
}

void FunctionEmitter::AbortConstructions() {
  if (construction_depth_ == nullptr) {
    return;
  }
  ExitInitializations(builder_, builder_.CreateLoad(builder_.getInt32Ty(), construction_depth_));
  builder_.CreateStore(builder_.getInt32(0), construction_depth_);
}

}  // namespace vela::compiler::native
