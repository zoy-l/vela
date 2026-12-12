#include "compiler/native/function_emitter.h"
#include "base/builtin.h"
#include "base/native_program_mode.h"
#include "base/reflection.h"
#include "base/reflection_operation.h"
#include "compiler/native/array_analysis.h"
#include "compiler/native/array_capacity_analysis.h"
#include "compiler/native/array_reduction_optimizer.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/field_access.h"
#include "compiler/native/global_analysis.h"
#include "compiler/native/integer_loop_optimizer.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_frame_plan.h"
#include "compiler/native/native_roots.h"
#include "compiler/native/native_values.h"
#include "compiler/native/root_store_optimizer.h"
#include "compiler/native/stack_emitter.h"
#include "compiler/native/struct_values.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_symbols.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Casting.h>

#include "base/callable.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/opcode.h"
#include "base/type_kind.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "runtime/native/host_callback.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_deoptimization.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/value/value.h"

namespace vela::compiler::native {
void FunctionEmitter::StoreBoolean(ir::RegisterId target, llvm::Value* byte) {
  Store(target, builder_.CreateICmpNE(byte, builder_.getInt8(0)),
        {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
}

bool FunctionEmitter::IsLeafCall(std::optional<CallableTarget> target,
                                 std::size_t instruction) const {
  if (!target) {
    return false;
  }
  const auto entry = SelectCallEntry(*target, instruction).entry;
  return entry == CallEntry::Leaf || entry == CallEntry::BorrowedLeaf ||
         entry == CallEntry::ScalarField;
}

bool FunctionEmitter::CanInlineReactiveRead(const ir::Instruction& instruction) const {
  if (program_.native_mode != NativeProgramMode::Closed) {
    return false;
  }
  if (ir::IsBuiltinCall(instruction, Builtin::ReactiveReadComputed)) {
    return true;
  }
  if (!ir::IsBuiltinCall(instruction, Builtin::ReactiveReadComputedField) &&
      (!ir::IsBuiltinCall(instruction, Builtin::ReactiveReadField) ||
       source_.value_types.at(instruction.dst).value_layout != nullptr)) {
    return false;
  }
  const auto* storage = field_targets_.FindClass(source_.value_types.at(instruction.lhs));
  return storage != nullptr && storage->kind == ir::Class::Kind::Instance && !storage->callable;
}

bool FunctionEmitter::HasInlineRuntimePath(std::size_t index) const {
  const auto& instruction = source_.instructions.at(index);
  if (!ClosedNullaryTargets(index).empty() || CanInlineReactiveRead(instruction) ||
      CanInlineForwardedComputedRead(instruction)) {
    return true;
  }
  if (instruction.opcode == Opcode::SetField && !instruction.inline_value &&
      source_.value_types.at(instruction.lhs).value_layout != nullptr) {
    return !HasErasedArguments(instruction);
  }
  if (instruction.opcode == Opcode::SetIndex &&
      source_.value_types.at(instruction.rhs).value_layout != nullptr) {
    const auto& element = ArrayElement(instruction);
    // 内联元素的写入不装箱；越界失败由 Fail 在失败分支保存位置和活动根。
    return element.kind == layout::Type::Kind::Class &&
           program_.classes.at(element.index).value_layout != nullptr;
  }
  if (ir::IsBuiltinCall(instruction, Builtin::ArrayPush) &&
      source_.value_types.at(instruction.lhs + 1).value_layout != nullptr) {
    const auto& element = ArrayElement(instruction);
    if (element.kind != layout::Type::Kind::Class ||
        program_.classes.at(element.index).value_layout == nullptr) {
      return false;
    }
  }
  const auto target = CallTarget(index);
  if (!reflection_members_.empty()) {
    const auto* member = reflection_members_[index];
    if (member != nullptr && (member->kind == reflection::MemberKind::Field ||
                              generated_[member->target].leaf != nullptr)) {
      return true;
    }
  }
  if (ir::IsBuiltinCall(instruction, Builtin::MapSet) && !map_lookups_.empty() &&
      map_lookups_[index] != nullptr) {
    return true;
  }
  return (instruction.opcode == Opcode::GetField && instruction.field_declaration.has_value()) ||
         instruction.opcode == Opcode::AppendPrivateString ||
         instruction.opcode == Opcode::ParsePrivateAscii ||
         ir::IsBuiltinCall(instruction, Builtin::ArrayPush) ||
         (ir::IsBuiltinCall(instruction, Builtin::ArrayPop) && CanInlineArrayPop(instruction)) ||
         PlanStringAppend(instruction).has_value() || instruction.opcode == Opcode::GetGlobal ||
         IsLeafCall(target, index) ||
         (target &&
          generated_[target->function].math_intrinsic != runtime::NativeFunction::Intrinsic::None);
}

bool FunctionEmitter::IsSynchronousTypedReturn(const ir::Instruction& instruction) const {
  return instruction.opcode == Opcode::Return && !source_.is_async &&
         (source_.value_types.at(instruction.dst).value_layout == nullptr ||
          source_.return_type.value_layout != nullptr);
}

void FunctionEmitter::CacheRuntimeCalls() {
  runtime_calls_.resize(source_.instructions.size());
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    const auto& instruction = source_.instructions[index];
    // 同步 typed return 只转换并写回结果；返回边界的 Poll 独立保留，
    // 不为不存在的运行时调用保存根和 AwaitingResult 检查点。
    const auto synchronous_return = IsSynchronousTypedReturn(instruction);
    runtime_calls_[index] =
        static_cast<std::uint8_t>(kind_ != NativeEntryKind::HostLeaf && !synchronous_return &&
                                  ir::AnalyzeEffects(source_, instruction).MayCollectOnSuccess() &&
                                  !HasInlineRuntimePath(index));
  }
}

llvm::Value* FunctionEmitter::Load(ir::RegisterId reg) {
  const auto& type = source_.value_types.at(reg);
  if (reg == 0 && struct_receiver_ != nullptr) {
    if (!accessing_struct_receiver_) {
      accessing_struct_receiver_ = true;
      CheckStatus(
          ReadStructPlace(builder_, body_->getArg(0), struct_receiver_, struct_receiver_value_));
      accessing_struct_receiver_ = false;
    }
    return builder_.CreateLoad(ValueType(module_.getContext(), type), struct_receiver_value_);
  }
  if (IsRecovering()) {
    auto* value = builder_.CreateLoad(NativeRecordType(module_.getContext()), slots_.at(reg));
    return DecodeValue(builder_, value, type);
  }
  auto* value = builder_.CreateLoad(ValueType(module_.getContext(), type), slots_.at(reg));
  if (IsBorrowedEntry() && UsesCallableLayout(source_.value_types.front().kind) &&
      escape_.borrowed_field_slots.at(reg).has_value()) {
    // 原捕获槽保持绑定；投影后的 Cell 载荷可变，必须与不可变捕获引用分域。
    const auto projected = escape_.mutable_borrowed_field_slots.at(reg) != 0;
    value->setMetadata(
        llvm::LLVMContext::MD_tbaa,
        MemoryTag(projected ? MemoryRegion::CaptureCellPayloads : MemoryRegion::CallableCaptures));
  }
  return value;
}

bool FunctionEmitter::HasRangeProof(std::span<const std::uint8_t> proofs) const {
  // 宿主任意整数不受脚本调用点推导出的范围约束。
  if (kind_ == NativeEntryKind::IntegerCallback || proofs.empty()) {
    return false;
  }
  const auto origin = origins_[instruction_index_];
  const auto& canonical = CanonicalInstruction(origin);
  const auto& instruction = source_.instructions[instruction_index_];
  // 逃逸改写可能在同一源位置插入其他操作，不能借用原指令的数值证明。
  return proofs[origin] != 0 && canonical.opcode == instruction.opcode &&
         canonical.dst == instruction.dst && canonical.lhs == instruction.lhs &&
         canonical.rhs == instruction.rhs && canonical.index == instruction.index &&
         canonical.array_type == instruction.array_type;
}

const ir::Instruction& FunctionEmitter::CanonicalInstruction(std::size_t origin) const {
  return program_.functions[function_index_].instructions[origin];
}

llvm::Value* FunctionEmitter::Payload(ir::RegisterId reg) {
  auto* value = Load(reg);
  return PayloadOf(builder_, value, source_.value_types.at(reg));
}

llvm::Value* FunctionEmitter::Reference(ir::RegisterId reg) {
  return DecodeValue(builder_, Encode(reg), {.kind = Kind::Class, .name = {}});
}

llvm::Value* FunctionEmitter::CheckedReference(ir::RegisterId reg) {
  auto* reference = Reference(reg);
  CheckReference(reference, reg);
  return reference;
}

void FunctionEmitter::CheckReference(llvm::Value* reference, ir::RegisterId reg) {
  if (!IsRequiredReference(source_.value_types[reg])) {
    CheckReference(reference);
  }
}

void FunctionEmitter::Store(ir::RegisterId reg, llvm::Value* value, const SourceType& type) {
  const auto& target = source_.value_types.at(reg);
  auto* converted = ConvertValue(value, type, target);
  if (reg == 0 && struct_receiver_ != nullptr) {
    builder_.CreateStore(converted, struct_receiver_value_);
    accessing_struct_receiver_ = true;
    CheckStatus(
        WriteStructPlace(builder_, body_->getArg(0), struct_receiver_, struct_receiver_value_));
    accessing_struct_receiver_ = false;
    return;
  }
  auto* stored = builder_.CreateStore(IsRecovering() ? EncodeChecked(converted, target) : converted,
                                      slots_.at(reg));
  if (IsBorrowedEntry() && escape_.mutable_borrowed_field_slots.at(reg) != 0) {
    stored->setMetadata(llvm::LLVMContext::MD_tbaa, MemoryTag(MemoryRegion::CaptureCellPayloads));
  }
  StoreFixedArrayStorage(reg, converted);
}

void FunctionEmitter::Finish(llvm::Value* status) {
  if (released_storage_ != nullptr) {
    const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(status);
    const auto release =
        constant != nullptr &&
        constant->getZExtValue() == static_cast<std::uint8_t>(ExecutionStatus::Returned) &&
        frame_result_ != nullptr;
    released_storage_->addIncoming(
        release ? frame_result_ : llvm::ConstantPointerNull::get(builder_.getPtrTy()),
        builder_.GetInsertBlock());
    released_storage_epoch_->addIncoming(release ? frame_storage_epoch_ : builder_.getInt64(0),
                                         builder_.GetInsertBlock());
  }
  status_->addIncoming(status, builder_.GetInsertBlock());
  builder_.CreateBr(cleanup_);
}

llvm::SwitchInst* FunctionEmitter::ResumeDispatch(llvm::Value* instruction) {
  auto* invalid = llvm::BasicBlock::Create(module_.getContext(), "invalid.resume", body_);
  auto* dispatch = builder_.CreateSwitch(instruction, invalid);
  builder_.SetInsertPoint(invalid);
  Finish(Status(builder_, ExecutionStatus::InvalidEntry));
  return dispatch;
}

void FunctionEmitter::SetPosition() {
  PrepareTraceFrame();
  const auto position = origins_.empty() ? 0 : origins_[instruction_index_];
  StoreMemory(builder_.getInt32(static_cast<std::uint32_t>(position)), instruction_slot_,
              MemoryRegion::Execution);
}

void FunctionEmitter::PrepareRuntimeCall() {
  if (leaf_entry_) {
    return;
  }
  if (IsLeafCall(CallTarget(instruction_index_), instruction_index_)) {
    // 有界叶调用不轮询、不分配。失败状态返回调用者后才建立根和逻辑异常帧。
    return;
  }
  PrepareObservableCall();
}

void FunctionEmitter::PrepareObservableCall() {
  bool write_position = true;
  if (host_trace_active_ != nullptr) {
    const auto target = CallTarget(instruction_index_);
    if (target && CanInlineImportCall(program_.functions[target->function])) {
      write_position = borrowed_caller_position_ == nullptr;
    } else {
      ReleaseBorrowedHostFrame();
    }
  }
  if (write_position) {
    SetPosition();
  } else {
    PrepareTraceFrame();
  }
  StoreRoots(instruction_index_);
  PrepareCallCheckpoint();
}

void FunctionEmitter::PrepareCallCheckpoint() {
  // 调用期间的安全点只读写 tier、phase 和物化状态；恢复只发生在本帧此后的安全点，
  // 那里会重新保存规范值。只有虚拟对象可能在被调用方安全点按此处的值物化。
  if (virtual_state_ != nullptr) {
    StoreCheckpoint();
  } else if (checkpoint_ != nullptr) {
    PrepareCheckpoint();
  }
  StoreDebugValues();
  if (checkpoint_ != nullptr) {
    StoreMemory(
        builder_.getInt8(static_cast<std::uint8_t>(runtime::NativeCheckpointPhase::AwaitingResult)),
        ByteAddress(checkpoint_, offsetof(runtime::NativeCheckpoint, phase)),
        MemoryRegion::Execution);
  }
}

std::uint64_t FunctionEmitter::TracePosition() const {
  return runtime::EncodeNativeTracePosition({
      .function = static_cast<std::uint32_t>(function_index_),
      .instruction = static_cast<std::uint32_t>(origins_[instruction_index_]),
  });
}

llvm::Value* FunctionEmitter::ControlState() {
  if (control_state_ == nullptr) {
    Builder entry(&body_->getEntryBlock(), body_->getEntryBlock().begin());
    auto* address = entry.CreateConstGEP1_64(
        entry.getInt8Ty(), body_->getArg(0),
        kind_ == NativeEntryKind::HostLeaf ? runtime::NativeMemoryLayout::kHostControl
                                           : runtime::NativeMemoryLayout::kExecutionControlState);
    auto* state = entry.CreateLoad(entry.getPtrTy(), address);
    MarkInvariant(*state);
    control_state_ = state;
  }
  return control_state_;
}

llvm::Value* FunctionEmitter::ProgramData() {
  if (program_data_ == nullptr) {
    Builder entry(&body_->getEntryBlock(), body_->getEntryBlock().begin());
    // 函数入口已绑定所属实例；闭包调用和宿主重入在返回前恢复同一实例。
    // 活动调用保活其程序状态，故本次调用可复用入口借用而不假定执行字段永不写入。
    program_data_ =
        kind_ == NativeEntryKind::HostLeaf
            ? entry.CreateLoad(entry.getPtrTy(),
                               entry.CreateConstGEP1_64(entry.getInt8Ty(), body_->getArg(0),
                                                        runtime::NativeMemoryLayout::kHostProgram))
            : LoadProgramData(entry, body_->getArg(0));
  }
  return program_data_;
}

llvm::Value* FunctionEmitter::LoadSafepointRequests() {
  return LoadNativeRequests(builder_, ControlState());
}

llvm::Value* FunctionEmitter::Poll() {
  auto& context = module_.getContext();
  auto* requests = LoadSafepointRequests();
  llvm::Value* required = builder_.CreateICmpNE(requests, builder_.getInt8(0));
  if (checkpoint_ != nullptr) {
    // 被调用方可能已消耗发布请求并使当前帧失效；返回后仍须在下一安全点恢复。
    // 未发布检查点的 tier 已在帧入口初始化，发布后则保留安全点写入的失效状态。
    auto* tier = LoadCheckpointTier();
    required = builder_.CreateOr(
        required, builder_.CreateICmpEQ(
                      tier, builder_.getInt8(static_cast<std::uint8_t>(NativeCodeTier::Baseline))));
  }
  auto* process = llvm::BasicBlock::Create(context, "safepoint.process", body_);
  auto* ready = llvm::BasicBlock::Create(context, "safepoint.ready", body_);
  auto* branch = builder_.CreateCondBr(required, process, ready,
                                       llvm::MDBuilder(context).createUnlikelyBranchWeights());
  if (roots_.bounded_polls) {
    branch->setMetadata(kNativeBoundedPollMetadata, llvm::MDNode::get(context, {}));
  }
  builder_.SetInsertPoint(process);
  auto* host_frame = ReleaseBorrowedHostFrame();
  SetPosition();
  if (source_.native_symbol.empty()) {
    StoreRoots(instruction_index_);
    StoreCheckpoint();
  }
  StoreDebugValues();
  auto poll = module_.getOrInsertFunction(runtime::kNativeSafepointSymbol, builder_.getInt8Ty(),
                                          builder_.getPtrTy());
  CheckStatus(builder_.CreateCall(poll, {body_->getArg(0)}));
  if (checkpoint_ != nullptr) {
    RecoverIfInvalidated();
  }
  ResumeBorrowedHostFrame(host_frame);
  builder_.CreateBr(ready);
  builder_.SetInsertPoint(ready);
  return builder_.CreateNot(required);
}

bool FunctionEmitter::IsBoundaryPollRequired(std::size_t index) const {
  const auto flags = roots_.safepoints.at(index);
  return (flags & kNativeSafepointBoundary) != 0 ||
         ((flags & kNativeSafepointBeforeRuntime) != 0 && runtime_calls_[index] != 0) ||
         ((flags & kNativeSafepointAfterRuntime) != 0 && runtime_calls_[index - 1] != 0);
}

void FunctionEmitter::PrepareInlineRuntimeCall() {
  if (program_.native_mode == NativeProgramMode::Reloadable &&
      !IsBoundaryPollRequired(instruction_index_)) {
    Poll();
  }
  PrepareRuntimeCall();
}

void FunctionEmitter::PollAfterRuntimeCall() {
  const auto next = instruction_index_ + 1;
  if (program_.native_mode != NativeProgramMode::Reloadable || roots_.safepoints.at(next) == 0 ||
      IsBoundaryPollRequired(next)) {
    return;
  }
  // 结果已经写回；使用下一条指令的活动值和恢复位置，避免发布后重放本次操作。
  PollAtNextInstruction();
}

void FunctionEmitter::PollAtNextInstruction() {
  const auto previous = std::exchange(instruction_index_, instruction_index_ + 1);
  Poll();
  instruction_index_ = previous;
}

llvm::Value* FunctionEmitter::EmitFailure(llvm::Value* status) {
  auto failure = module_.getOrInsertFunction(runtime::kNativeFailureSymbol, builder_.getInt8Ty(),
                                             builder_.getPtrTy(), builder_.getInt8Ty());
  return builder_.CreateCall(failure, {body_->getArg(0), status});
}

void FunctionEmitter::CheckReference(llvm::Value* reference) {
  Check(builder_.CreateIsNotNull(reference), ExecutionStatus::TypeError);
}

void FunctionEmitter::Fail(llvm::Value* status) {
  if (kind_ == NativeEntryKind::IntegerCallback) {
    ReturnIntegerCallback(builder_.getInt64(0), status);
    return;
  }
  if (kind_ == NativeEntryKind::HostLeaf) {
    RecordHostFailure(builder_, builder_.getInt32(1), TracePosition());
    Finish(status);
    return;
  }
  ReleaseBorrowedHostFrame();
  AbortConstructions();
  if (IsLeafFragment() || kind_ == NativeEntryKind::ScalarField) {
    // 内部叶入口的失败结果复用 ABI 暂存槽保存源位置；此处禁止分配和进入运行时。
    StoreMemory(builder_.getInt64(TracePosition()), Output(), MemoryRegion::Values);
    Finish(status);
    return;
  }
  if (leaf_entry_ || deferred_roots_) {
    if (!leaf_entry_) {
      SetPosition();
    }
    const auto& live = roots_.stores.at(instruction_index_);
    std::size_t root_count = 0;
    for (const auto reg : live) {
      StoreRootValue(reg, RootAddress(root_count));
      root_count += ManagedSlotCount(source_.value_types.at(reg));
    }
    auto* roots = live.empty() ? llvm::ConstantPointerNull::get(builder_.getPtrTy()) : root_slots_;
    if (leaf_entry_) {
      Finish(EmitLeafFailure(builder_, {
                                           .status = status,
                                           .position = builder_.getInt64(TracePosition()),
                                           .roots = roots,
                                           .count = root_count,
                                       }));
    } else {
      auto failure = module_.getOrInsertFunction(
          runtime::kNativeUnrootedFailureSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
          builder_.getInt8Ty(), builder_.getPtrTy(), builder_.getInt64Ty());
      Finish(builder_.CreateCall(failure,
                                 {body_->getArg(0), status, roots, builder_.getInt64(root_count)}));
    }
    return;
  }
  SetPosition();
  std::optional<std::uint32_t> handler;
  if (!source_.instructions.empty()) {
    // 失败封套可以分配；条件式运行时调用的成功分支可能尚未登记当前活动值。
    StoreRoots(instruction_index_);
    handler = source_.instructions.at(instruction_index_).handler;
  }
  auto* propagated = EmitFailure(status);
  if (handler) {
    auto pending = module_.getOrInsertFunction(runtime::kNativeHasExceptionSymbol,
                                               builder_.getInt8Ty(), builder_.getPtrTy());
    auto* has_exception = builder_.CreateCall(pending, {body_->getArg(0)});
    auto* unhandled = llvm::BasicBlock::Create(module_.getContext(), "unhandled", body_);
    // handler 的下一安全点会登记其活动值；此处到 handler 之间不再分配。
    // 批量清空根区，避免每个失败点展开整个函数的根槽，生成平方规模的 LLVM IR。
    if (roots_.count != 0) {
      static_assert(static_cast<std::uint8_t>(runtime::ValueKind::Null) == 0);
      builder_.CreateMemSet(root_slots_, builder_.getInt8(0), roots_.count * sizeof(runtime::Value),
                            llvm::MaybeAlign(alignof(runtime::Value)));
    }
    const auto target = source_.handlers.at(*handler).target;
    builder_.CreateCondBr(builder_.CreateICmpNE(has_exception, builder_.getInt8(0)),
                          blocks_.at(target), unhandled);
    builder_.SetInsertPoint(unhandled);
  }
  if (source_.is_async) {
    EmitAsyncFailure(propagated);
  } else {
    Finish(propagated);
  }
}

void FunctionEmitter::Check(llvm::Value* condition, ExecutionStatus failure) {
  auto* failed = llvm::BasicBlock::Create(module_.getContext(), "failed", body_);
  auto* next = llvm::BasicBlock::Create(module_.getContext(), "checked", body_);
  builder_.CreateCondBr(condition, next, failed,
                        llvm::MDBuilder(module_.getContext()).createLikelyBranchWeights());
  builder_.SetInsertPoint(failed);
  Fail(Status(builder_, failure));
  builder_.SetInsertPoint(next);
}

void FunctionEmitter::CheckStatus(llvm::Value* status) {
  auto* failed = llvm::BasicBlock::Create(module_.getContext(), "call.failed", body_);
  auto* next = llvm::BasicBlock::Create(module_.getContext(), "call.returned", body_);
  builder_.CreateCondBr(builder_.CreateICmpEQ(status, Status(builder_, ExecutionStatus::Returned)),
                        next, failed,
                        llvm::MDBuilder(module_.getContext()).createLikelyBranchWeights());
  builder_.SetInsertPoint(failed);
  if (program_.native_mode == NativeProgramMode::Reloadable) {
    auto* stopped = llvm::BasicBlock::Create(module_.getContext(), "execution.stopped", body_);
    auto* propagate = llvm::BasicBlock::Create(module_.getContext(), "execution.failure", body_);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(status, Status(builder_, ExecutionStatus::ExecutionStopped)), stopped,
        propagate);
    builder_.SetInsertPoint(stopped);
    Finish(status);
    builder_.SetInsertPoint(propagate);
  }
  Fail(status);
  builder_.SetInsertPoint(next);
}

void FunctionEmitter::EmitConstant(const ir::Instruction& instruction) {
  switch (instruction.opcode) {
    case Opcode::LoadNull:
      Store(instruction.dst, builder_.getFalse(),
            {.kind = Kind::Null, .name = frontend::kNullTypeName});
      break;
    case Opcode::LoadBool:
      Store(instruction.dst, builder_.getInt1(instruction.immediate != 0),
            {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
      break;
    case Opcode::LoadInt:
      Store(instruction.dst, builder_.getInt64(std::bit_cast<std::uint64_t>(instruction.immediate)),
            {.kind = Kind::Int, .name = frontend::kIntTypeName});
      break;
    case Opcode::LoadDouble:
      Store(instruction.dst,
            llvm::ConstantFP::get(builder_.getDoubleTy(), source_.doubles.at(instruction.index)),
            {.kind = Kind::Double, .name = frontend::kDoubleTypeName});
      break;
    default:
      std::unreachable();
  }
}

std::expected<void, std::string> FunctionEmitter::EmitInstruction(
    const ir::Instruction& instruction) {
  switch (instruction.opcode) {
    case Opcode::LoadNull:
    case Opcode::LoadBool:
    case Opcode::LoadInt:
    case Opcode::LoadDouble:
      EmitConstant(instruction);
      break;
    case Opcode::Move:
      Store(instruction.dst, Load(instruction.lhs), source_.value_types.at(instruction.lhs));
      break;
    case Opcode::CheckTransientComputed: {
      auto* scopes = LoadMemory(
          builder_.getInt64Ty(),
          ByteAddress(ControlState(), offsetof(runtime::NativeControlState, reactive_scopes)),
          MemoryRegion::Execution);
      Store(instruction.dst, builder_.CreateICmpEQ(scopes, builder_.getInt64(0)),
            source_.value_types[instruction.dst]);
      break;
    }
    case Opcode::CallTransientComputed:
      EmitTransientComputedCall(instruction);
      break;
    case Opcode::AddInt:
    case Opcode::SubInt:
    case Opcode::MulInt:
    case Opcode::DivInt:
    case Opcode::ModInt:
    case Opcode::NegInt:
    case Opcode::BitNotInt:
    case Opcode::BitAndInt:
    case Opcode::BitOrInt:
    case Opcode::BitXorInt:
    case Opcode::ShiftLeftInt:
    case Opcode::ShiftRightInt:
    case Opcode::ShiftUnsignedRightInt:
      EmitInteger(instruction);
      break;
    case Opcode::AddDouble:
    case Opcode::SubDouble:
    case Opcode::MulDouble:
    case Opcode::DivDouble:
    case Opcode::NegDouble:
      EmitDouble(instruction);
      break;
    case Opcode::EqualInt:
    case Opcode::NotEqualInt:
    case Opcode::LessInt:
    case Opcode::LessEqualInt:
    case Opcode::GreaterInt:
    case Opcode::GreaterEqualInt:
    case Opcode::EqualBool:
    case Opcode::NotEqualBool:
    case Opcode::EqualDouble:
    case Opcode::NotEqualDouble:
    case Opcode::LessDouble:
    case Opcode::LessEqualDouble:
    case Opcode::GreaterDouble:
    case Opcode::GreaterEqualDouble:
      EmitComparison(instruction);
      break;
    case Opcode::EqualValue:
    case Opcode::NotEqualValue:
      EmitValueEquality(instruction);
      break;
    case Opcode::NotBool:
      Store(instruction.dst, builder_.CreateNot(Payload(instruction.lhs)),
            {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
      break;
    case Opcode::Jump:
      EmitJump(instruction);
      break;
    case Opcode::JumpIfFalse:
    case Opcode::JumpIfNull: {
      if (repeated_reactive_loop_ && repeated_reactive_loop_->exit_test == instruction_index_) {
        CaptureReactiveLoopEpoch();
      }
      llvm::Value* condition = nullptr;
      if (instruction.opcode == Opcode::JumpIfFalse) {
        condition = builder_.CreateNot(Payload(instruction.lhs));
      } else {
        const auto& type = source_.value_types.at(instruction.lhs);
        condition = builder_.CreateNot(IsPresent(builder_, Load(instruction.lhs), type));
      }
      const auto position = static_cast<std::size_t>(&instruction - source_.instructions.data());
      auto* next = blocks_.at(position + 1);
      ClearRoots(position);
      builder_.CreateCondBr(condition, blocks_.at(instruction.index), next);
      break;
    }
    case Opcode::Call:
      EmitDirectCall(instruction);
      break;
    case Opcode::Await:
      EmitAwait(instruction);
      break;
    case Opcode::NewFuture:
    case Opcode::SleepFuture:
    case Opcode::AsyncCall:
      EmitAsyncInstruction(instruction);
      break;
    case Opcode::Return: {
      if (source_.is_async) {
        EmitAsyncReturn(instruction);
        break;
      }
      if (kind_ == NativeEntryKind::IntegerCallback) {
        auto* requests = LoadNativeRequests(builder_, body_->getArg(1));
        Check(builder_.CreateICmpEQ(requests, builder_.getInt8(0)), ExecutionStatus::InvalidEntry);
        auto* value = ConvertValue(Load(instruction.dst), source_.value_types.at(instruction.dst),
                                   source_.return_type);
        ReturnIntegerCallback(value, Status(builder_, ExecutionStatus::Returned));
        break;
      }
      if (source_.return_type.kind != Kind::Void) {
        auto* result = ConvertValue(Load(instruction.dst), source_.value_types.at(instruction.dst),
                                    source_.return_type);
        StoreMemory(result, Output(), MemoryRegion::Values);
      }
      if (kind_ == NativeEntryKind::HostLeaf) {
        StoreHostReturnPosition();
      }
      Finish(Status(builder_, ExecutionStatus::Returned));
      break;
    }
    default:
      return EmitReference(instruction);
  }
  return {};
}

const NativeFrameLayout& FunctionEmitter::PlanFrame() {
  if (frame_plan_) {
    return *frame_plan_;
  }
  NativeFrameRequirements requirements{.recovery = HasRecovery()};
  if (std::ranges::any_of(source_.value_types,
                          [](const auto& type) { return type.value_layout != nullptr; })) {
    erased_arguments_ =
        (!source_.native_symbol.empty() &&
         std::ranges::any_of(std::span(source_.value_types).first(source_.parameter_count),
                             [](const auto& type) { return type.value_layout != nullptr; })) ||
        std::ranges::any_of(source_.instructions, [&](const auto& instruction) {
          return HasErasedArguments(instruction);
        });
    erased_root_count_ = static_cast<std::size_t>(erased_arguments_) +
                         static_cast<std::size_t>(roots_.debug_values) +
                         static_cast<std::size_t>(HasRecovery() || IsRecovering());
  }
  requirements.erased_root_count = erased_root_count_;
  const auto include_result = [&](const SourceType& type) {
    const auto bytes =
        module_.getDataLayout().getTypeAllocSize(ValueType(module_.getContext(), type));
    requirements.result_bytes =
        std::max(requirements.result_bytes, static_cast<std::size_t>(bytes));
  };
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    const auto& instruction = source_.instructions[index];
    if (ir::IsIntegerArrayBatch(instruction)) {
      // 参数区可能作为带标签的装箱根被扫描。连续整数借用返回槽之后的无根空间。
      const auto bytes = (ir::CallArgumentCount(instruction) - 1) * sizeof(std::int64_t);
      requirements.result_bytes =
          std::max(requirements.result_bytes, sizeof(runtime::NativeValue) + bytes);
    }
    const auto* member = reflection_members_.empty() ? nullptr : reflection_members_[index];
    const auto target = CallTarget(index);
    if (target) {
      include_result(program_.functions.at(target->function).return_type);
    }
    if (member != nullptr && member->kind == reflection::MemberKind::Method) {
      include_result(program_.functions.at(member->target).return_type);
    }
    const auto entry = target ? SelectCallEntry(*target, index).entry : CallEntry::Body;
    if (entry == CallEntry::Leaf || entry == CallEntry::BorrowedLeaf ||
        entry == CallEntry::ScalarField || !ClosedNullaryTargets(index).empty() ||
        (member != nullptr && member->kind == reflection::MemberKind::Method &&
         generated_[member->target].leaf != nullptr)) {
      requirements.leaf_calls = true;
    }
  }
  frame_plan_ = PlanNativeFrame(module_, escape_, roots_, temporary_count_, requirements, kind_,
                                PlanAuxiliaryStorage());
  return *frame_plan_;
}

template <typename Address>
void FunctionEmitter::BindFrameSlots(const Address& address) {
  arguments_ = address(temporary_field_, "", std::nullopt);
  result_ = address(temporary_field_ + 1, "", std::nullopt);
  if (auxiliary_field_) {
    auxiliary_storage_ = address(*auxiliary_field_, "", std::nullopt);
  }
  if (leaf_result_field_) {
    leaf_result_ = address(*leaf_result_field_, "leaf.result", std::nullopt);
  }
  if (roots_.debug_values) {
    debug_values_ =
        address(frame_type_->getNumElements() - 1, "", alignof(runtime::NativeDebugValue));
  }
  if (HasRecovery()) {
    checkpoint_ = address(temporary_field_ + 2, "", alignof(runtime::NativeCheckpoint));
    checkpoint_values_ = address(temporary_field_ + 3, "", std::nullopt);
    recovery_storage_ = address(temporary_field_ + 4, "", std::nullopt);
    if (!escape_.checkpoints.empty()) {
      virtual_references_ =
          address(temporary_field_ + kVirtualReferenceFieldIndex, "", std::nullopt);
      virtual_state_ = address(temporary_field_ + kVirtualStateFieldIndex, "",
                               alignof(runtime::NativeVirtualState));
    }
  }
}

void FunctionEmitter::PrepareFrame() {
  // PromotePass 只处理入口块中的 alloca；可重载映像的有效性分支不能把局部槽
  // 放到后继块，否则前置范围分析看到的仍是内存寄存器文件。
  Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
  slots_.resize(source_.register_count);
  const auto has_construction = [](const auto& instructions) {
    return std::ranges::any_of(
        instructions, [](const auto& instruction) { return instruction.construction.has_value(); });
  };
  if (has_construction(source_.instructions) ||
      (HasRecovery() && has_construction(program_.functions[function_index_].instructions))) {
    if (IsRecovering()) {
      construction_depth_ = builder_.CreateLoad(
          builder_.getPtrTy(),
          ByteAddress(body_->getArg(1), offsetof(runtime::NativeCheckpoint, construction_depth)));
    } else {
      construction_depth_ = allocation.CreateAlloca(builder_.getInt32Ty());
      builder_.CreateStore(builder_.getInt32(0), construction_depth_);
    }
  }
  const auto& frame = PlanFrame();
  frame_type_ = frame.type;
  frame_locals_ = frame.local_fields;
  temporary_field_ = frame.temporary_field;
  leaf_result_field_ = frame.leaf_result_field;
  auxiliary_field_ = frame.auxiliary_field;
  storage_bytes_ = module_.getDataLayout().getTypeAllocSize(frame_type_);
  frame_bytes_ = frame.bytes;
  const auto on_stack = frame_bytes_ <= kMaximumNativeStackBytes;
  if (!IsRecovering()) {
    // 局部值的地址不传给 helper；独立 alloca 可提升为 SSA。将它们与 ABI 暂存区
    // 放在同一结构中会让暂存区的地址逃逸阻止提升，导致纯算术循环持续读写栈。
    for (std::size_t index = 0; index < slots_.size(); ++index) {
      const auto& type = source_.value_types.at(index);
      if (type.kind != Kind::Invalid && (on_stack || !frame_locals_.at(index))) {
        slots_.at(index) = allocation.CreateAlloca(ValueType(module_.getContext(), type));
      }
    }
  }
  if (!IsRecovering() && on_stack) {
    // 纯计算结果独占 alloca；不与传入运行时的 ABI 暂存槽共享地址，以便提升为 SSA。
    BindFrameSlots([&](unsigned field, const char* name, std::optional<std::size_t> alignment) {
      auto* slot = allocation.CreateAlloca(frame_type_->getElementType(field), nullptr, name);
      if (alignment) {
        slot->setAlignment(llvm::Align(*alignment));
      }
      return slot;
    });
  }
}

void FunctionEmitter::BindFrameStorage() {
  if (IsRecovering()) {
    frame_storage_ = builder_.CreateLoad(
        builder_.getPtrTy(),
        ByteAddress(body_->getArg(1), offsetof(runtime::NativeCheckpoint, storage)));
    root_slots_ = builder_.CreateLoad(
        builder_.getPtrTy(),
        ByteAddress(body_->getArg(1), offsetof(runtime::NativeCheckpoint, roots)));
    auto* values = builder_.CreateLoad(
        builder_.getPtrTy(),
        ByteAddress(body_->getArg(1), offsetof(runtime::NativeCheckpoint, values)));
    for (std::size_t index = 0; index < slots_.size(); ++index) {
      slots_.at(index) = ByteAddress(values, index * sizeof(runtime::NativeValue));
    }
    arguments_ = builder_.CreateStructGEP(frame_type_, frame_storage_, 0);
    result_ = builder_.CreateStructGEP(frame_type_, frame_storage_, 1);
    if (roots_.debug_values) {
      debug_values_ = builder_.CreateStructGEP(frame_type_, frame_storage_, 2);
    }
    return;
  }
  if (frame_bytes_ <= kMaximumNativeStackBytes) {
    return;
  }
  for (std::size_t index = 0; index < slots_.size(); ++index) {
    if (const auto field = frame_locals_.at(index)) {
      slots_.at(index) = builder_.CreateStructGEP(frame_type_, frame_storage_, *field);
    }
  }
  BindFrameSlots([&](unsigned field, const char*, std::optional<std::size_t>) {
    return builder_.CreateStructGEP(frame_type_, frame_storage_, field);
  });
}

void FunctionEmitter::EmitJump(const ir::Instruction& instruction) {
  const auto& loop = repeated_reactive_loop_;
  if (loop && loop->backedge == instruction_index_) {
    EmitReactiveLoopBackedge(*loop);
    return;
  }
  auto* header = blocks_.at(instruction.index);
  if (kind_ == NativeEntryKind::Initial) {
    const auto sum =
        std::ranges::find(weighted_sums_, instruction_index_, &WeightedArraySum::backedge);
    if (sum != weighted_sums_.end()) {
      EmitWeightedArraySum(*sum, header);
      return;
    }
  }
  if (IsClosedLinkedProgram(program_.native_mode, placement_) && roots_.bounded_polls &&
      &source_ == &program_.functions[function_index_]) {
    const auto copies = array_access_.reserved_copies;
    const auto copy = std::ranges::find(copies, instruction_index_, &ReservedArrayCopy::backedge);
    if (copy != copies.end()) {
      EmitReservedArrayCopy(*copy, header);
      return;
    }
    const auto sums = array_access_.integer_sums;
    const auto sum = std::ranges::find(sums, instruction_index_, &IntegerArraySum::backedge);
    if (sum != sums.end()) {
      EmitIntegerArraySum(*sum, header);
      return;
    }
  }
  builder_.CreateBr(header);
}

void FunctionEmitter::EmitDirectCall(const ir::Instruction& instruction) {
  if (CanInlineForwardedComputedRead(instruction)) {
    EmitForwardedComputedRead(instruction);
  } else {
    EmitCall(instruction, {.function = instruction.index});
  }
  if (frame_storage_plan_ && frame_storage_plan_->byte_view == instruction_index_) {
    RecordFrameAllocation(Reference(instruction.dst));
  }
}

std::expected<void, std::string> FunctionEmitter::EmitInstructionBlock(std::size_t index) {
  const auto& instruction = source_.instructions.at(index);
  instruction_index_ = index;
  builder_.SetInsertPoint(blocks_.at(index));
  const auto action = async_action();
  if (action == AsyncAction::SkipTimer ||
      (kind_ == NativeEntryKind::Initial && action == AsyncAction::SkipSleep)) {
    ClearRoots(index);
    builder_.CreateBr(blocks_.at(index + 1));
    return {};
  }
  if (!ir::IsBuiltinCall(instruction, Builtin::ArrayPush)) {
    PrepareErasedArguments(instruction);
  }
  const auto safepoint = IsBoundaryPollRequired(index);
  boundary_ready_ = nullptr;
  if (safepoint && !IsLeafFragment() && kind_ != NativeEntryKind::HostLeaf &&
      kind_ != NativeEntryKind::ScalarField) {
    boundary_ready_ = Poll();
  }
  if (runtime_calls_[index] != 0) {
    if (kind_ == NativeEntryKind::Initial && async_.managed_await == index) {
      // 挂起只构造并登记续延，不同步调用用户代码。错误分支负责登记原生追踪位置。
      StoreRoots(index);
    } else {
      PrepareRuntimeCall();
    }
  }
  if (instruction.construction) {
    BeginConstruction();
  }
  const auto emitted = EmitInstruction(instruction);
  if (!emitted) {
    return emitted;
  }
  if (instruction.no_normal_return) {
    // 宿主或间接调用可能违反不返回契约；把正常返回转换为执行错误，不能产生 LLVM 未定义行为。
    Fail(Status(builder_, ExecutionStatus::InvalidEntry));
    return {};
  }
  if (instruction.completes_construction) {
    EndConstruction();
  }
  if (!builder_.GetInsertBlock()->hasTerminator()) {
    ClearRoots(index);
    builder_.CreateBr(blocks_.at(index + 1));
  }
  return {};
}

void FunctionEmitter::BindArguments() {
  if (source_.struct_receiver) {
    struct_receiver_ =
        IsRecovering()
            ? builder_.CreateLoad(builder_.getPtrTy(),
                                  ByteAddress(body_->getArg(1),
                                              offsetof(runtime::NativeCheckpoint, struct_receiver)))
            : static_cast<llvm::Value*>(body_->getArg(1));
    Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
    struct_receiver_value_ =
        allocation.CreateAlloca(ValueType(module_.getContext(), source_.value_types.front()));
    builder_.CreateStore(
        llvm::Constant::getNullValue(ValueType(module_.getContext(), source_.value_types.front())),
        struct_receiver_value_);
  }
  if (kind_ == NativeEntryKind::Initial || kind_ == NativeEntryKind::ScalarField ||
      IsBorrowedEntry() || kind_ == NativeEntryKind::Leaf || kind_ == NativeEntryKind::HostLeaf) {
    for (std::size_t index = 0; index < source_.parameter_count; ++index) {
      if (index == 0 && source_.struct_receiver) {
        continue;
      }
      auto* value =
          IsBorrowedEntry() && index == 0
              ? llvm::ConstantPointerNull::get(builder_.getPtrTy())
              : static_cast<llvm::Value*>(body_->getArg(static_cast<unsigned>(index + 1)));
      builder_.CreateStore(value, slots_.at(index));
    }
  }
  if (IsBorrowedEntry()) {
    for (std::size_t index = 0; index < escape_.borrowed_fields.size(); ++index) {
      auto* address = builder_.CreateConstGEP1_64(builder_.getPtrTy(), body_->getArg(1), index);
      auto* location = builder_.CreateLoad(builder_.getPtrTy(), address);
      // 记录仅保存调用者局部槽的位置，整个借用期间不变；载荷写入不能改变地址表。
      MarkInvariant(*location);
      slots_.at(escape_.borrowed_fields.at(index)) = location;
    }
  }
}

void FunctionEmitter::InitializeRecords() {
  records_.resize(escape_.borrowed_calls.size());
  Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
  for (std::size_t index = 0; index < escape_.borrowed_calls.size(); ++index) {
    const auto& call = escape_.borrowed_calls[index];
    if (!call) {
      continue;
    }
    auto* record =
        allocation.CreateAlloca(llvm::ArrayType::get(builder_.getPtrTy(), call->fields.size()));
    records_.at(index) = record;
    for (std::size_t field = 0; field < call->fields.size(); ++field) {
      builder_.CreateStore(slots_.at(call->fields[field]),
                           builder_.CreateConstGEP1_64(builder_.getPtrTy(), record, field));
    }
  }
}

void FunctionEmitter::ReturnIntegerCallback(llvm::Value* value, llvm::Value* status) {
  auto* result = builder_.CreateZExt(value, builder_.getInt128Ty());
  auto* wide_status = builder_.CreateZExt(status, builder_.getInt128Ty());
  result = builder_.CreateOr(result,
                             builder_.CreateShl(wide_status, runtime::kIntegerCallbackResultBits));
  builder_.CreateRet(builder_.CreateBitCast(result, body_->getReturnType()));
}

std::expected<void, std::string> FunctionEmitter::EmitIntegerCallback() {
  auto& context = module_.getContext();
  builder_.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", body_));
  auto* position = builder_.CreateIntrinsic(llvm::Intrinsic::stacksave, {builder_.getPtrTy()}, {});
  auto* word = builder_.getInt64Ty();
  auto* control = body_->getArg(1);
  auto* limit = builder_.CreateLoad(
      word, ByteAddress(control, offsetof(runtime::NativeControlState, callback_stack_limit)));
  auto* active = builder_.CreateLoad(
      builder_.getPtrTy(),
      ByteAddress(control, offsetof(runtime::NativeControlState, host_execution)));
  Check(builder_.CreateIsNull(active), ExecutionStatus::InvalidEntry);
  auto* ready = llvm::BasicBlock::Create(context, "stack.ready", body_);
  auto* grow = llvm::BasicBlock::Create(context, "stack.grow", body_);
  builder_.CreateCondBr(builder_.CreateICmpUGT(builder_.CreatePtrToInt(position, word), limit),
                        ready, grow, llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(grow);
  EmitStackGrowth(module_, *body_, builder_, NativeStackContext::Callback);
  builder_.SetInsertPoint(ready);
  slots_.resize(source_.register_count);
  for (std::size_t index = 0; index < slots_.size(); ++index) {
    const auto& type = source_.value_types[index];
    if (type.kind != Kind::Invalid) {
      slots_[index] = builder_.CreateAlloca(ValueType(context, type));
    }
  }
  builder_.CreateStore(body_->getArg(0), slots_[source_.parameter_count - 1]);
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    instruction_index_ = index;
    if (auto emitted = EmitInstruction(source_.instructions[index]); !emitted) {
      return emitted;
    }
    if (source_.instructions[index].opcode == Opcode::Return) {
      return {};
    }
  }
  Fail(Status(builder_, ExecutionStatus::InvalidEntry));
  return {};
}

std::expected<void, std::string> FunctionEmitter::Emit() {
  if (kind_ == NativeEntryKind::IntegerCallback) {
    return EmitIntegerCallback();
  }
  auto& context = module_.getContext();
  if (roots_.bounded_polls && ir::CanAnalyzeSynchronousFunction(source_)) {
    body_->addFnAttr(kNativeArrayReductionCandidateAttribute);
    if (program_.native_mode == NativeProgramMode::Closed) {
      body_->addFnAttr(kNativeReadOnlyRootsAttribute);
    }
  }
  auto* entry = llvm::BasicBlock::Create(context, "entry", body_);
  builder_.SetInsertPoint(entry);
  if (kind_ == NativeEntryKind::Resume) {
    EmitExecutionBoundary(builder_);
  }
  if (program_.native_mode == NativeProgramMode::Reloadable) {
    image_ = LoadProgramImage(builder_, body_->getArg(0));
  }
  GuardResume();
  CacheReflectionMembers();
  PrepareFrame();
  leaf_entry_ = CanUseLeafEntry();
  deferred_roots_ = CanDeferRoots();
  EmitFrameEntry();
  BindFrameStorage();
  InitializeJsonView();
  InitializeErasedRoots();
  InitializeCheckpoint();
  CacheImports();
  BorrowHostExecution();
  CacheConstants();
  CacheNativeStringViews();
  CacheCollectionStorage();
  CacheRuntimeCalls();
  CacheFixedArrayStorage();
  CacheGlobals();
  CacheFields();
  PlanCallableReceiverCaptures();
  PlanRepeatedReactiveLoop();
  BindArguments();
  if (kind_ == NativeEntryKind::Initial && tier_ == NativeCodeTier::Baseline &&
      program_.native_mode == NativeProgramMode::Reloadable && leaf_result_ != nullptr) {
    // 有界调用始终消费调用者深度；在入口登记一次，避免循环首轮的帧写入阻挡守卫外提。
    PrepareTraceFrame();
  }
  if (kind_ == NativeEntryKind::Leaf && generated_[function_index_].budgeted_recursion) {
    auto* budget = body_->getArg(LeafEntryLayout(source_.parameter_count).budget);
    auto* exhausted = llvm::BasicBlock::Create(context, "recursion.exhausted", body_);
    auto* ready = llvm::BasicBlock::Create(context, "recursion.ready", body_);
    builder_.CreateCondBr(builder_.CreateICmpEQ(budget, builder_.getInt32(0)), exhausted, ready);
    builder_.SetInsertPoint(exhausted);
    Finish(builder_.getInt8(kNativeLeafRetry));
    builder_.SetInsertPoint(ready);
  }
  InitializeRecords();
  if (!source_.native_symbol.empty()) {
    EmitImport();
    return {};
  }
  for (std::size_t index = 0; index <= source_.instructions.size(); ++index) {
    blocks_.push_back(llvm::BasicBlock::Create(context, "instruction", body_));
  }
  if (IsRecovering()) {
    EmitRecoveryDispatch();
  } else if (kind_ == NativeEntryKind::Resume) {
    EmitResumeDispatch();
  } else {
    builder_.CreateBr(blocks_.front());
  }
  for (std::size_t index = 0; index < source_.instructions.size(); ++index) {
    if (const auto emitted = EmitInstructionBlock(index); !emitted) {
      return emitted;
    }
  }
  builder_.SetInsertPoint(blocks_.back());
  Finish(Status(builder_, ExecutionStatus::InvalidEntry));
  return {};
}

namespace {

NativeRootPlan EscapeRoots(const ir::Program& program,
                           const FieldTargets& field_targets,
                           std::size_t function_index,
                           const EscapePlan& escape,
                           NativeDebugging debugging,
                           std::span<const std::uint8_t> readonly_globals,
                           std::optional<FrameLocalStorage> frame_storage) {
  const auto& function = escape.function.get();
  std::vector<std::vector<ir::RegisterId>> required;
  std::vector<std::uint8_t> safepoints;
  std::vector<ir::RegisterId> materialized;
  NativeRecoveryRequirements requirements;
  if (!escape.checkpoints.empty()) {
    for (const auto& allocation : escape.allocations) {
      if (allocation.can_scalar_replace) {
        materialized.push_back(allocation.reference);
      }
    }
    const auto& canonical = program.functions.at(function_index);
    const auto canonical_roots = PlanNativeRoots(canonical, program.functions, program.native_mode,
                                                 debugging, {}, readonly_globals);
    const auto temporary = PlanTemporaryCount(canonical, program, canonical_roots);
    required.resize(function.instructions.size());
    safepoints.resize(function.instructions.size());
    for (std::size_t index = 0; index < escape.origins.size(); ++index) {
      const auto origin = escape.origins.at(index);
      required.at(index) = escape.checkpoints.at(origin).required;
      if (index == 0 || origin != escape.origins.at(index - 1)) {
        safepoints.at(index) = canonical_roots.safepoints.at(origin);
      }
    }
    requirements = {
        .values = required,
        .safepoints = safepoints,
        .materialized = materialized,
        .minimum_root_count = canonical_roots.count,
        .minimum_temporary_count = temporary,
        .uniform_values = {},
    };
  }
  if (std::ranges::any_of(escape.borrowed_calls,
                          [](const auto& call) { return call.has_value(); })) {
    required.resize(function.instructions.size());
    for (std::size_t index = 0; index < escape.borrowed_calls.size(); ++index) {
      if (const auto& call = escape.borrowed_calls.at(index)) {
        required.at(index) = call->fields;
        // 借用调用能绕过调用方 IR 定义改写字段；初始常量不能证明新值仍由常量池保活。
        materialized.insert(materialized.end(), call->fields.begin(), call->fields.end());
      }
    }
    requirements.values = required;
    requirements.materialized = materialized;
  }
  if (frame_storage && frame_storage->lifetime != FrameStorageLifetime::LastAllocation) {
    // 后续分配或回调可以收集。让成功返回边持有独立结果，存活性会回传至创建点。
    required.resize(function.instructions.size());
    const auto allocation = frame_storage->byte_view.value_or(frame_storage->instruction);
    const auto result = function.instructions[allocation].dst;
    for (std::size_t index = allocation + 1; index < function.instructions.size(); ++index) {
      if (function.instructions[index].opcode == Opcode::Return) {
        required[index].push_back(result);
      }
    }
    requirements.values = required;
  }
  return PlanNativeRoots(function, program.functions, program.native_mode, debugging, requirements,
                         readonly_globals, &field_targets, NativeCallableOwnership::CallerRooted);
}

void PlanConstantOperands(const ir::Function& function,
                          std::span<const ir::Function> functions,
                          FunctionEmissionFacts& facts);

std::vector<std::optional<CallableTarget>> ProjectCallTargets(const ir::Function& function,
                                                              const ir::Program& program,
                                                              const NativeCallPlan& calls,
                                                              std::size_t function_index,
                                                              std::span<const std::size_t> origins,
                                                              NativeCodeTier tier) {
  const auto& canonical = program.functions[function_index];
  const auto& planned = calls.direct_calls[function_index];
  if (&function == &canonical) {
    return planned;
  }
  auto targets =
      program.native_mode == NativeProgramMode::Reloadable && tier == NativeCodeTier::Baseline
          ? std::vector<std::optional<CallableTarget>>{}
          : FindDirectCalls(function, program);
  if (planned.empty()) {
    return targets;
  }
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions[index];
    const auto origin = origins[index];
    const auto& original = canonical.instructions[origin];
    if ((instruction.opcode != Opcode::CallVirtual && instruction.opcode != Opcode::Call) ||
        original.opcode != instruction.opcode || original.index != instruction.index ||
        original.immediate != instruction.immediate) {
      continue;
    }
    const auto target = planned[origin];
    if (!target) {
      continue;
    }
    if (targets.empty()) {
      targets.resize(function.instructions.size());
    }
    targets[index] = target;
  }
  return targets;
}

NullaryCallTargets FindClosedNullaryTargets(const ir::Function& function,
                                            const NativeCallPlan& calls,
                                            std::span<const GeneratedFunction> generated) {
  NullaryCallTargets result;
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions[index];
    if (!ir::IsNullaryFunctionCall(function, instruction)) {
      continue;
    }
    auto& targets = result[index];
    for (const auto target : calls.NullaryTargets(function.value_types[instruction.dst])) {
      if (generated[target.function].body != nullptr) {
        targets.push_back(target);
      }
    }
  }
  return result;
}

FunctionEmissionFacts PlanEmissionFacts(const ir::Program& program,
                                        const NativeCallPlan& calls,
                                        const FieldTargets& field_targets,
                                        ArrayEmissionFacts array_access,
                                        const GlobalAccessFacts& global_access,
                                        std::span<const GeneratedFunction> generated,
                                        std::size_t function_index,
                                        const EscapePlan& escape,
                                        const NativeRootPlan& roots,
                                        NativeCodeTier tier,
                                        NativeCodePlacement placement,
                                        std::optional<FrameLocalStorage> frame_storage) {
  const auto& function = escape.function.get();
  FunctionEmissionFacts facts{
      .placement = placement,
      .field_targets = &field_targets,
      .temporary_count = PlanTemporaryCount(function, program, roots),
      .suspension_capacity = 0,
      .field_accesses = {},
      .field_kind_writes = FindFieldKindWrites(function, program, field_targets, roots.safepoints),
      .direct_calls = {},
      .closed_nullary_targets = {},
      .string_constants = {},
      .reflection_operations = {},
      .collections = {},
      .async = {},
      .arrays = {},
      .rewritten_weighted_sums = {},
      .range_preserving_array_writes = {},
      .frame_storage = frame_storage,
      .global_access = &global_access,
  };
  const auto& canonical = program.functions.at(function_index);
  PlanConstantOperands(function, program.functions, facts);
  if (roots.bounded_polls && IsClosedLinkedProgram(program.native_mode, placement)) {
    facts.closed_nullary_targets = FindClosedNullaryTargets(function, calls, generated);
    facts.collections = PlanCollectionStorage(function, program.functions);
    facts.async = PlanAsyncOperations(program, function, roots.safepoints);
    if (&function != &canonical) {
      facts.rewritten_weighted_sums = FindWeightedArraySums(function, program);
    }
  }
  for (const auto& suspended : roots.suspended) {
    facts.suspension_capacity = std::max(facts.suspension_capacity, suspended.size());
  }
  if (roots.bounded_polls) {
    if (program.native_mode == NativeProgramMode::Closed && !canonical.is_async) {
      // 同步帧内的存储描述随引用一起传播；挂起帧仍只保存语言层寄存器。
      facts.arrays = array_access;
      // 借用闭包调用可能绕过指令定义改写投影到当前帧的捕获槽。
      if (std::ranges::none_of(escape.borrowed_calls,
                               [](const auto& call) { return call.has_value(); })) {
        facts.range_preserving_array_writes = FindRangePreservingArrayWrites(function, program);
      }
    } else {
      facts.arrays.element_bits = array_access.element_bits;
    }
  }
  if (program.native_mode == NativeProgramMode::Closed || tier == NativeCodeTier::Optimized ||
      generated[function_index].recovery == nullptr) {
    // 恢复帧保留通用分派；独立基线与优化体按各自调用计划投影规范来源。
    facts.direct_calls =
        ProjectCallTargets(function, program, calls, function_index, escape.origins, tier);
  }
  const auto& instructions = canonical.instructions;
  facts.field_accesses.resize(instructions.size());
  absl::flat_hash_map<DeclarationId, std::uint32_t> field_slots;
  for (std::size_t index = 0; index < instructions.size(); ++index) {
    if (const auto declaration = instructions.at(index).field_declaration) {
      const auto slot =
          field_slots.try_emplace(*declaration, static_cast<std::uint32_t>(field_slots.size()))
              .first;
      facts.field_accesses.at(index) = slot->second;
    }
  }
  return facts;
}

void AccumulateMetrics(NativeFunctionMetrics& metrics,
                       const EscapePlan& escape,
                       const NativeRootPlan& roots) {
  for (const auto& allocation : escape.allocations) {
    metrics.stack_records += allocation.stack_record ? 1 : 0;
    if (allocation.can_scalar_replace) {
      if (allocation.materialized) {
        ++metrics.sunk_allocations;
      } else {
        ++metrics.eliminated_allocations;
      }
    } else {
      ++metrics.retained_allocations;
    }
  }
  for (const auto& stores : roots.stores) {
    metrics.root_stores += stores.size();
  }
}

bool IsReflectionOperation(const ir::Instruction& instruction) {
  return ir::IsBuiltinCall(instruction, Builtin::Reflection) ||
         ir::IsBuiltinCall(instruction, Builtin::ReflectionInvoke);
}

void PlanConstantOperands(const ir::Function& function,
                          std::span<const ir::Function> functions,
                          FunctionEmissionFacts& facts) {
  const auto& code = function.instructions;
  const auto has_strings = std::ranges::any_of(
      code, [](const auto& instruction) { return instruction.opcode == Opcode::LoadString; });
  const auto has_reflection = std::ranges::any_of(code, IsReflectionOperation);
  if (!has_strings && !has_reflection) {
    return;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(function, functions);
  const auto flow = ir::AnalyzeRegisterFlow(function, accesses);
  if (has_strings) {
    facts.string_constants.resize(function.register_count);
    for (ir::RegisterId reg = function.parameter_count; reg < function.register_count; ++reg) {
      const auto position = flow.OriginDefinition(reg);
      if (position && code[*position].opcode == Opcode::LoadString) {
        facts.string_constants[reg] = code[*position].index;
      }
    }
  }
  if (!has_reflection) {
    return;
  }
  facts.reflection_operations.resize(code.size());
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (!IsReflectionOperation(instruction)) {
      continue;
    }
    const auto definition = flow.OriginDefinition(instruction.lhs);
    if (definition && code[*definition].opcode == Opcode::LoadInt) {
      facts.reflection_operations[index] =
          static_cast<reflection::Operation>(code[*definition].immediate);
    }
  }
}

}  // namespace

NativeFunctionAnalysis PlanFunctionAnalysis(
    const ir::Program& program,
    const FieldTargets& field_targets,
    std::size_t function_index,
    NativeDebugging debugging,
    NativeCodeTier tier,
    EscapeOptimization optimization,
    std::span<const std::uint8_t> readonly_globals,
    std::span<const std::optional<BorrowedLayout>> borrowable,
    NativeCodePlacement placement) {
  auto escape = PlanEscapes(program, function_index, field_targets, optimization, tier, borrowable,
                            placement);
  if (program.native_mode == NativeProgramMode::Closed &&
      debugging == NativeDebugging::Safepoints && optimization == EscapeOptimization::Enabled) {
    ScalarReplaceAsyncArrays(escape, program);
  }
  const auto frame_storage = debugging == NativeDebugging::Safepoints &&
                                     IsClosedLinkedProgram(program.native_mode, placement)
                                 ? FindFrameLocalStorage(escape.function.get(), program.functions)
                                 : std::nullopt;
  auto roots = EscapeRoots(program, field_targets, function_index, escape, debugging,
                           readonly_globals, frame_storage);
  return {.escape = std::move(escape), .roots = std::move(roots), .frame_storage = frame_storage};
}

std::expected<NativeFunctionMetrics, std::string> EmitFunction(
    llvm::Module& module,
    const ir::Program& program,
    const NativeCallPlan& calls,
    const FieldTargets& field_targets,
    ArrayEmissionFacts array_access,
    const GlobalAccessFacts& global_access,
    llvm::Constant* image,
    std::span<llvm::Constant* const> json_constructors,
    std::size_t function_index,
    const NativeFunctionAnalysis& analysis,
    std::span<const GeneratedFunction> generated,
    std::vector<std::size_t>& body_dependencies,
    NativeDebugging debugging,
    NativeCodePlacement placement,
    NativeCodeTier tier) {
  const auto& escape = analysis.escape;
  const auto& roots = analysis.roots;
  const auto& function = generated[function_index];
  const auto facts =
      PlanEmissionFacts(program, calls, field_targets, array_access, global_access, generated,
                        function_index, escape, roots, tier, placement, analysis.frame_storage);
  FunctionEmitter initial(module, program, calls, image, json_constructors, function_index, escape,
                          generated, roots, facts, NativeEntryKind::Initial, tier);
  if (std::ranges::any_of(escape.allocations, &AllocationSite::stack_record)) {
    const auto& frame = initial.PlanFrame();
    if (frame.bytes > kMaximumNativeStackBytes) {
      // 在 LLVM body 发射前完成表示选择；超预算记录使用普通调用所需的堆物化。
      const auto scalar = PlanFunctionAnalysis(program, field_targets, function_index, debugging,
                                               tier, EscapeOptimization::ScalarReplacement,
                                               global_access.readonly_slots, {}, placement);
      return EmitFunction(module, program, calls, field_targets, array_access, global_access, image,
                          json_constructors, function_index, scalar, generated, body_dependencies,
                          debugging, placement, tier);
    }
  }
  body_dependencies.insert(body_dependencies.end(), escape.body_dependencies.begin(),
                           escape.body_dependencies.end());
  if (const auto emitted = initial.Emit(); !emitted) {
    return std::unexpected(emitted.error());
  }
  NativeFunctionMetrics metrics{.shadow_slots = roots.count, .frame_bytes = initial.frame_bytes()};
  AccumulateMetrics(metrics, escape, roots);
  struct EntryBody final {
    llvm::Function* function;
    NativeEntryKind kind;
    NativeCodeTier tier;
  };
  const auto baseline = tier == NativeCodeTier::Baseline;
  const std::array entries{
      EntryBody{
          .function = function.scalar_field_body,
          .kind = NativeEntryKind::ScalarField,
          .tier = NativeCodeTier::Optimized,
      },
      EntryBody{
          .function = function.leaf,
          .kind = NativeEntryKind::Leaf,
          .tier = NativeCodeTier::Baseline,
      },
      EntryBody{
          .function = function.integer_callback,
          .kind = NativeEntryKind::IntegerCallback,
          .tier = NativeCodeTier::Baseline,
      },
      EntryBody{.function = function.host_leaf, .kind = NativeEntryKind::HostLeaf, .tier = tier},
      EntryBody{.function = function.resume, .kind = NativeEntryKind::Resume, .tier = tier},
      EntryBody{
          .function = baseline ? function.recovery : nullptr,
          .kind = NativeEntryKind::RecoverInitial,
          .tier = tier,
      },
      EntryBody{
          .function = baseline && function.recovery != nullptr ? function.resume_recovery : nullptr,
          .kind = NativeEntryKind::RecoverResume,
          .tier = tier,
      },
  };
  for (const auto& entry : entries) {
    if (entry.function == nullptr || ((entry.kind == NativeEntryKind::HostLeaf ||
                                       entry.kind == NativeEntryKind::IntegerCallback) &&
                                      !entry.function->empty())) {
      continue;
    }
    FunctionEmitter emitter(module, program, calls, image, json_constructors, function_index,
                            escape, generated, roots, facts, entry.kind, entry.tier);
    if (entry.kind == NativeEntryKind::HostLeaf &&
        emitter.PlanFrame().bytes > kMaximumNativeStackBytes) {
      continue;
    }
    if (const auto emitted = emitter.Emit(); !emitted) {
      return std::unexpected(emitted.error());
    }
    if (EntryProperties(entry.kind).measures_frame) {
      metrics.frame_bytes = std::max(metrics.frame_bytes, emitter.frame_bytes());
    }
    if (entry.kind == NativeEntryKind::Leaf && function.leaf_guard != nullptr) {
      EmitBoundedLeafGuard(function);
    }
  }
  return metrics;
}

std::expected<NativeFunctionMetrics, std::string> EmitBorrowedFunction(
    llvm::Module& module,
    const ir::Program& program,
    const NativeCallPlan& calls,
    const FieldTargets& field_targets,
    ArrayEmissionFacts array_access,
    const GlobalAccessFacts& global_access,
    llvm::Constant* image,
    std::span<llvm::Constant* const> json_constructors,
    std::size_t function_index,
    const EscapePlan& plan,
    std::span<const GeneratedFunction> generated,
    NativeDebugging debugging,
    NativeCodePlacement placement) {
  const auto& function = plan.function.get();
  const auto roots = PlanNativeRoots(
      function, program.functions, program.native_mode, debugging,
      {.values = {}, .safepoints = {}, .materialized = {}, .uniform_values = plan.borrowed_fields},
      global_access.readonly_slots);
  const auto facts = PlanEmissionFacts(program, calls, field_targets, array_access, global_access,
                                       generated, function_index, plan, roots,
                                       NativeCodeTier::Baseline, placement, std::nullopt);
  FunctionEmitter borrowed(module, program, calls, image, json_constructors, function_index, plan,
                           generated, roots, facts, NativeEntryKind::Borrowed,
                           NativeCodeTier::Baseline);
  if (const auto emitted = borrowed.Emit(); !emitted) {
    return std::unexpected(emitted.error());
  }
  if (generated[function_index].borrowed_leaf != nullptr) {
    FunctionEmitter leaf(module, program, calls, image, json_constructors, function_index, plan,
                         generated, roots, facts, NativeEntryKind::BorrowedLeaf,
                         NativeCodeTier::Baseline);
    if (const auto emitted = leaf.Emit(); !emitted) {
      return std::unexpected(emitted.error());
    }
  }
  NativeFunctionMetrics metrics{.shadow_slots = roots.count, .frame_bytes = borrowed.frame_bytes()};
  AccumulateMetrics(metrics, plan, roots);
  return metrics;
}

}  // namespace vela::compiler::native
