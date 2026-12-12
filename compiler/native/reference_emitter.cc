#include "compiler/native/compile_options.h"
#include "compiler/native/function_emitter.h"
#include "compiler/native/integer_loop_optimizer.h"
#include "compiler/native/struct_values.h"
#include "runtime/native/native_symbols.h"

#include <llvm/ADT/APInt.h>
#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <array>
#include <bit>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include "base/builtin.h"
#include "base/byte_access.h"
#include "base/callable.h"
#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/utf8.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/development_builtin.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "compiler/native/transient_computed.h"
#include "runtime/heap/array_storage.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/native/native_operations.h"
#include "runtime/strings/string.h"
#include "runtime/value/value.h"

namespace vela::compiler::native {
namespace {

void AssumeInlineObjectStorage(Builder& builder, llvm::Value* object) {
  auto* offset = LoadObjectFieldOffset(builder, object);
  builder.CreateAssumption(builder.CreateICmpEQ(
      offset, builder.getInt8(runtime::NativeMemoryLayout::kInlineObjectFields)));
}

}  // namespace

std::size_t FunctionEmitter::ConstantSlot(const ir::Instruction& instruction) const {
  if (instruction.opcode == Opcode::LoadConstantCallable) {
    const auto slot = program_.layouts.classes.at(instruction.index).shared_callable_slot;
    if (!slot) {
      llvm_unreachable("LoadConstantCallable requires a shared callable slot");
    }
    return program_.strings.size() + *slot;
  }
  return instruction.index;
}

void FunctionEmitter::CacheConstants() {
  llvm::Value* storage = nullptr;
  for (const auto& instruction : source_.instructions) {
    if (instruction.opcode != Opcode::LoadString &&
        instruction.opcode != Opcode::LoadConstantCallable) {
      continue;
    }
    const auto slot = ConstantSlot(instruction);
    if (constants_.contains(slot)) {
      continue;
    }
    if (storage == nullptr) {
      auto* state = ProgramData();
      storage = builder_.CreateLoad(
          builder_.getPtrTy(), ByteAddress(state, runtime::NativeMemoryLayout::kProgramConstants));
      storage = builder_.CreateLoad(
          builder_.getPtrTy(),
          ByteAddress(storage, runtime::NativeMemoryLayout::kObjectNativePayload));
    }
    // 常量池属于当前执行借用的版本实例，发布不会改写旧池；重入返回后也恢复该实例。
    // 实例发布前已创建常量；非移动 GC 和实例根保证整个调用期间可借用。
    const auto offset =
        (slot * sizeof(runtime::Value)) + runtime::NativeMemoryLayout::kValuePayload;
    constants_.emplace(slot,
                       builder_.CreateLoad(builder_.getPtrTy(), ByteAddress(storage, offset)));
  }
}

llvm::Value* FunctionEmitter::Encode(ir::RegisterId reg) {
  return EncodeChecked(Load(reg), source_.value_types.at(reg));
}

llvm::Value* FunctionEmitter::EncodeChecked(llvm::Value* value, const SourceType& type) {
  if (type.value_layout == nullptr) {
    return EncodeValue(builder_, value, type);
  }
  CheckStatus(BoxStructValue(builder_, program_, body_->getArg(0), value, type, result_));
  return LoadMemory(NativeRecordType(module_.getContext()), result_, MemoryRegion::Values);
}

llvm::Value* FunctionEmitter::ConvertValue(llvm::Value* value,
                                           const SourceType& source,
                                           const SourceType& target) {
  if (source.value_layout != nullptr && target.value_layout == nullptr &&
      (target.kind == Kind::Dynamic || IsReferenceKind(target.kind))) {
    auto* encoded = EncodeChecked(value, source);
    return DecodeValue(builder_, encoded, target);
  }
  return Convert(builder_, value, source, target);
}

llvm::Value* FunctionEmitter::Pack(llvm::Value* encoded, std::size_t index) {
  auto* slot =
      builder_.CreateConstGEP1_64(NativeRecordType(module_.getContext()), arguments_, index);
  StoreMemory(encoded, slot, MemoryRegion::Values);
  return slot;
}

void FunctionEmitter::Unpack(ir::RegisterId reg) {
  UnpackFrom(reg, result_);
}

void FunctionEmitter::UnpackFrom(ir::RegisterId reg, llvm::Value* address) {
  auto* record = LoadMemory(NativeRecordType(module_.getContext()), address, MemoryRegion::Values);
  const auto& type = source_.value_types.at(reg);
  auto* value = DecodeValue(builder_, record, type);
  AssumeNonNull(builder_, value, type);
  Store(reg, value, type);
}

void FunctionEmitter::PackArguments(ir::RegisterId first,
                                    std::size_t count,
                                    ArgumentPrefix prefix) {
  const auto offset = static_cast<std::size_t>(prefix);
  for (std::size_t argument = 0; argument < count; ++argument) {
    Pack(Encode(static_cast<ir::RegisterId>(first + argument)), argument + offset);
  }
}

void FunctionEmitter::CompleteCall(llvm::Value* status, ir::RegisterId result) {
  CheckStatus(status);
  const auto kind = source_.value_types.at(result).kind;
  if (kind != Kind::Void && kind != Kind::Never) {
    Unpack(result);
  }
}

void FunctionEmitter::CompleteCall(llvm::Value* status,
                                   ir::RegisterId result,
                                   const SourceType& type) {
  CheckStatus(status);
  StoreCallResult(result, type, result_);
}

void FunctionEmitter::StoreRoots(std::size_t index) {
  if (deferred_roots_) {
    return;
  }
  for (const auto reg : roots_.stores.at(index)) {
    const auto& slot = roots_.slots.at(reg);
    StoreRootValue(reg, RootAddress(slot));
  }
}

void FunctionEmitter::StoreRootValue(ir::RegisterId reg, llvm::Value* address) {
  const auto& type = source_.value_types.at(reg);
  if (type.value_layout != nullptr) {
    auto* value = Load(reg);
    std::size_t root = 0;
    ForEachStructReference(builder_, value, type, [&](const auto&, auto* encoded) {
      StoreMemory(encoded, ByteAddress(address, root++ * sizeof(runtime::Value)),
                  MemoryRegion::Roots);
    });
    return;
  }
  auto stored = LoadStoredValue(reg);
  WriteStoredValue(RecordAddress(address, MemoryRegion::Roots), stored);
}

void FunctionEmitter::ClearRoots(std::size_t index) {
  if (leaf_entry_ || deferred_roots_) {
    return;
  }
  const auto& clears = roots_.clears.at(index);
  if (clears.empty()) {
    return;
  }
  llvm::BasicBlock* ready = nullptr;
  if (delayed_root_registration_) {
    auto& context = module_.getContext();
    auto* clear = llvm::BasicBlock::Create(context, "roots.clear", body_);
    ready = llvm::BasicBlock::Create(context, "roots.ready", body_);
    // 未挂链的槽没有 GC 可见值；清空它们只会让无运行时调用的路径访问冷栈存储。
    builder_.CreateCondBr(builder_.CreateLoad(builder_.getInt1Ty(), trace_initialized_), clear,
                          ready);
    builder_.SetInsertPoint(clear);
  }
  for (const auto reg : clears) {
    const auto& slot = roots_.slots.at(reg);
    const auto count = ManagedSlotCount(source_.value_types.at(reg));
    for (std::size_t offset = 0; offset < count; ++offset) {
      ClearRoot(slot + offset);
    }
  }
  if (ready != nullptr) {
    builder_.CreateBr(ready);
    builder_.SetInsertPoint(ready);
  }
}

llvm::Value* FunctionEmitter::RootAddress(std::size_t slot) {
  return ByteAddress(root_slots_, slot * sizeof(runtime::Value));
}

void FunctionEmitter::ClearRoot(std::size_t slot) {
  auto* clear = StoreMemory(builder_.getInt8(NativeKind(Kind::Null)),
                            ByteAddress(RootAddress(slot), runtime::NativeMemoryLayout::kValueKind),
                            MemoryRegion::Roots);
  clear->setMetadata(kNativeRootClearMetadata, llvm::MDNode::get(module_.getContext(), {}));
}

const std::string* FunctionEmitter::StringConstant(ir::RegisterId reg) const {
  if (string_constant_registers_.empty()) {
    return nullptr;
  }
  const auto constant = string_constant_registers_[reg];
  return constant ? &program_.strings.at(*constant) : nullptr;
}

llvm::Value* FunctionEmitter::StringData(llvm::Value* string) {
  return LoadMemory(builder_.getPtrTy(),
                    ByteAddress(string, runtime::NativeMemoryLayout::kStringData),
                    MemoryRegion::HeapHeader);
}

void FunctionEmitter::EmitStringBoundary(const ir::Instruction& instruction) {
  auto* string = CheckedReference(instruction.lhs);
  auto* index = Payload(instruction.lhs + 1);
  llvm::Value* wide_length = nullptr;
  llvm::Value* data = nullptr;
  if (const auto* text = StringConstant(instruction.lhs)) {
    wide_length = builder_.getInt64(text->size());
    data = builder_.CreateGlobalString(*text);
  } else {
    auto* length = LoadMemory(builder_.getInt32Ty(),
                              ByteAddress(string, runtime::NativeMemoryLayout::kObjectLength),
                              MemoryRegion::HeapHeader);
    MarkInvariant(*length);
    wide_length = builder_.CreateZExt(length, builder_.getInt64Ty());
    data = StringData(string);
  }
  auto& context = module_.getContext();
  auto* inside = llvm::BasicBlock::Create(context, "string.boundary.inside", body_);
  auto* outside = llvm::BasicBlock::Create(context, "string.boundary.outside", body_);
  auto* done = llvm::BasicBlock::Create(context, "string.boundary.done", body_);
  // 无符号比较同时排除负索引；末尾是合法边界，但不能解引用末尾字节。
  builder_.CreateCondBr(builder_.CreateICmpULT(index, wide_length), inside, outside);
  builder_.SetInsertPoint(inside);
  auto* byte = builder_.CreateLoad(builder_.getInt8Ty(),
                                   builder_.CreateInBoundsGEP(builder_.getInt8Ty(), data, index));
  auto* boundary =
      builder_.CreateICmpNE(builder_.CreateAnd(byte, builder_.getInt8(kContinuationMask)),
                            builder_.getInt8(kContinuationTag));
  builder_.CreateBr(done);
  builder_.SetInsertPoint(outside);
  auto* end = builder_.CreateICmpEQ(index, wide_length);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
  auto* result = builder_.CreatePHI(builder_.getInt1Ty(), 2);
  result->addIncoming(boundary, inside);
  result->addIncoming(end, outside);
  Store(instruction.dst, result, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
}

void FunctionEmitter::EmitStringCodePointAt(const ir::Instruction& instruction) {
  using runtime::NativeMemoryLayout;
  auto* string = CheckedReference(instruction.lhs);
  auto* index = Payload(instruction.lhs + 1);
  if (const auto* text = StringConstant(instruction.lhs)) {
    if (Utf8Length(*text) == text->size()) {
      // 字面量的 ASCII 布局和长度在编译时已知，仍在原指令位置检查索引。
      Check(builder_.CreateICmpULT(index, builder_.getInt64(text->size())),
            ExecutionStatus::IndexOutOfBounds);
      auto* data = builder_.CreateGlobalString(*text);
      auto* point = builder_.CreateLoad(
          builder_.getInt8Ty(), builder_.CreateInBoundsGEP(builder_.getInt8Ty(), data, index));
      point->setMetadata(
          llvm::LLVMContext::MD_range,
          llvm::MDBuilder(module_.getContext())
              .createRange(llvm::APInt(CHAR_BIT, 0), llvm::APInt(CHAR_BIT, kContinuationTag)));
      Store(instruction.dst, builder_.CreateZExt(point, builder_.getInt64Ty()),
            {.kind = Kind::Int, .name = frontend::kIntTypeName});
      return;
    }
  }
  auto* length =
      LoadMemory(builder_.getInt32Ty(), ByteAddress(string, NativeMemoryLayout::kStringLength),
                 MemoryRegion::HeapHeader);
  MarkInvariant(*length);
  Check(builder_.CreateICmpULT(index, builder_.CreateZExt(length, builder_.getInt64Ty())),
        ExecutionStatus::IndexOutOfBounds);
  auto* bytes =
      LoadMemory(builder_.getInt32Ty(), ByteAddress(string, NativeMemoryLayout::kObjectLength),
                 MemoryRegion::HeapHeader);
  MarkInvariant(*bytes);
  auto& context = module_.getContext();
  auto* ascii = llvm::BasicBlock::Create(context, "string.index.ascii", body_);
  auto* unicode = llvm::BasicBlock::Create(context, "string.index.unicode", body_);
  auto* done = llvm::BasicBlock::Create(context, "string.index.done", body_);
  // 有效 UTF-8 的字节数等于码点数时，每个元素恰好是一个 ASCII 字节。
  builder_.CreateCondBr(builder_.CreateICmpEQ(bytes, length), ascii, unicode);
  builder_.SetInsertPoint(ascii);
  auto* data = StringData(string);
  auto* point = builder_.CreateLoad(builder_.getInt8Ty(),
                                    builder_.CreateInBoundsGEP(builder_.getInt8Ty(), data, index));
  Store(instruction.dst, builder_.CreateZExt(point, builder_.getInt64Ty()),
        {.kind = Kind::Int, .name = frontend::kIntTypeName});
  builder_.CreateBr(done);
  builder_.SetInsertPoint(unicode);
  EmitRuntimeBuiltin(instruction);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
}

std::optional<FunctionEmitter::StringAppendPlan> FunctionEmitter::PlanStringAppend(
    const ir::Instruction& instruction) const {
  if (placement_ != NativeCodePlacement::Linked) {
    return std::nullopt;
  }
  if (ir::IsBuiltinCall(instruction, Builtin::MutableStringAppendCodePoint)) {
    return StringAppendPlan{.text = nullptr};
  }
  if (!ir::IsBuiltinCall(instruction, Builtin::MutableStringAppend)) {
    return std::nullopt;
  }
  // 短字面量可用立即数或少量固定宽度存储写入，不为长串复制嵌入另一份数据。
  constexpr std::size_t kMaximumInlineBytes = 16;
  const auto* text = StringConstant(instruction.lhs + 1);
  if (text == nullptr || text->empty() || text->size() > kMaximumInlineBytes) {
    return std::nullopt;
  }
  return StringAppendPlan{.text = text};
}

void FunctionEmitter::EmitMutableStringAppend(const ir::Instruction& instruction,
                                              StringAppendPlan plan) {
  using runtime::NativeMemoryLayout;
  constexpr std::uint64_t kAsciiLimit = 0x80;
  auto* output = CheckedReference(instruction.lhs);
  const auto* text = plan.text;
  auto* point = text == nullptr ? Payload(instruction.lhs + 1) : nullptr;
  auto* length_address = ByteAddress(output, NativeMemoryLayout::kObjectLength);
  auto* length = LoadMemory(builder_.getInt32Ty(), length_address, MemoryRegion::HeapHeader);
  auto* capacity = LoadMemory(builder_.getInt64Ty(),
                              ByteAddress(output, NativeMemoryLayout::kMutableStringCapacity),
                              MemoryRegion::HeapHeader);
  auto* wide_length = builder_.CreateZExt(length, builder_.getInt64Ty());
  const auto bytes = text == nullptr ? 1U : text->size();
  auto* total = builder_.CreateNUWAdd(wide_length, builder_.getInt64(bytes));
  auto* available = builder_.CreateICmpULE(total, capacity);
  if (point != nullptr) {
    available = builder_.CreateAnd(available,
                                   builder_.CreateICmpULT(point, builder_.getInt64(kAsciiLimit)));
  }
  auto* append = llvm::BasicBlock::Create(module_.getContext(), "string.append.inline", body_);
  auto* runtime = llvm::BasicBlock::Create(module_.getContext(), "string.append.runtime", body_);
  auto* done = llvm::BasicBlock::Create(module_.getContext(), "string.append.done", body_);
  builder_.CreateCondBr(available, append, runtime);
  builder_.SetInsertPoint(append);
  auto* data =
      LoadMemory(builder_.getPtrTy(), ByteAddress(output, NativeMemoryLayout::kMutableStringData),
                 MemoryRegion::HeapHeader);
  auto* destination = builder_.CreateGEP(builder_.getInt8Ty(), data, wide_length);
  if (text != nullptr) {
    auto* copied = builder_.CreateMemCpy(destination, llvm::Align(1),
                                         builder_.CreateGlobalString(*text), llvm::Align(1), bytes);
    copied->setMetadata(llvm::LLVMContext::MD_tbaa, MemoryTag(MemoryRegion::Elements));
  } else {
    StoreMemory(builder_.CreateTrunc(point, builder_.getInt8Ty()), destination,
                MemoryRegion::Elements);
  }
  StoreMemory(builder_.CreateTrunc(total, builder_.getInt32Ty()), length_address,
              MemoryRegion::HeapHeader);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(runtime);
  PrepareInlineRuntimeCall();
  CheckStatus(CallRuntimeBuiltin(instruction));
  PollAfterRuntimeCall();
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
  Store(instruction.dst, builder_.getFalse(),
        {.kind = Kind::Null, .name = frontend::kNullTypeName});
}

void FunctionEmitter::EmitPrivateStringAppend(const ir::Instruction& instruction) {
  using runtime::NativeMemoryLayout;
  constexpr auto header_size = sizeof(runtime::StringObject);
  auto* prefix = Reference(instruction.lhs);
  auto* suffix = Reference(instruction.rhs);
  auto* length_address = ByteAddress(prefix, NativeMemoryLayout::kObjectLength);
  const auto load_header = [&](llvm::Value* string, std::size_t offset) {
    return LoadMemory(builder_.getInt32Ty(), ByteAddress(string, offset), MemoryRegion::HeapHeader);
  };
  auto* suffix_bytes = load_header(suffix, NativeMemoryLayout::kObjectLength);
  auto& context = module_.getContext();
  auto* entry = builder_.GetInsertBlock();
  auto* check = llvm::BasicBlock::Create(context, "string.append.capacity", body_);
  auto* append = llvm::BasicBlock::Create(context, "string.append.inplace", body_);
  auto* grow = llvm::BasicBlock::Create(context, "string.append.grow", body_);
  auto* done = llvm::BasicBlock::Create(context, "string.append.done", body_);
  builder_.CreateCondBr(builder_.CreateIsNull(suffix_bytes), done, check);

  builder_.SetInsertPoint(check);
  auto* prefix_bytes = LoadMemory(builder_.getInt32Ty(), length_address, MemoryRegion::HeapHeader);
  auto* used = builder_.CreateZExt(prefix_bytes, builder_.getInt64Ty());
  auto* added = builder_.CreateZExt(suffix_bytes, builder_.getInt64Ty());
  auto* total = builder_.CreateNUWAdd(used, added);
  auto* allocation = load_header(prefix, NativeMemoryLayout::kObjectAllocationSize);
  auto* prefix_data = StringData(prefix);
  auto* required = builder_.CreateNUWAdd(total, builder_.getInt64(header_size));
  // 初始空串可共享，首次非空追加必须分配独占前缀。后续前缀没有发布给其他表达式。
  auto* fits = builder_.CreateICmpULE(required, builder_.CreateZExt(allocation, total->getType()));
  auto* owned =
      builder_.CreateAnd(builder_.CreateIsNotNull(prefix_bytes),
                         builder_.CreateICmpEQ(prefix_data, ByteAddress(prefix, header_size)));
  builder_.CreateCondBr(builder_.CreateAnd(owned, fits), append, grow,
                        llvm::MDBuilder(context).createLikelyBranchWeights());

  builder_.SetInsertPoint(append);
  auto* suffix_data = StringData(suffix);
  auto* destination = builder_.CreateGEP(builder_.getInt8Ty(), prefix_data, used);
  auto* copied =
      builder_.CreateMemCpy(destination, llvm::Align(1), suffix_data, llvm::Align(1), added);
  copied->setMetadata(llvm::LLVMContext::MD_tbaa, MemoryTag(MemoryRegion::Elements));
  StoreMemory(builder_.CreateTrunc(total, builder_.getInt32Ty()), length_address,
              MemoryRegion::HeapHeader);
  auto* prefix_points = load_header(prefix, NativeMemoryLayout::kStringLength);
  auto* suffix_points = load_header(suffix, NativeMemoryLayout::kStringLength);
  StoreMemory(builder_.CreateNUWAdd(prefix_points, suffix_points),
              ByteAddress(prefix, NativeMemoryLayout::kStringLength), MemoryRegion::HeapHeader);
  builder_.CreateBr(done);

  builder_.SetInsertPoint(grow);
  PrepareInlineRuntimeCall();
  auto* pointer = builder_.getPtrTy();
  auto allocate = module_.getOrInsertFunction(runtime::kNativeGrowPrivateStringSymbol, pointer,
                                              pointer, pointer, pointer);
  MarkHeapAllocation(*llvm::cast<llvm::Function>(allocate.getCallee()));
  auto* replacement = builder_.CreateCall(allocate, {body_->getArg(0), prefix, suffix});
  Check(builder_.CreateIsNotNull(replacement), ExecutionStatus::OutOfMemory);
  auto* grown = builder_.GetInsertBlock();
  builder_.CreateBr(done);

  builder_.SetInsertPoint(done);
  auto* result = builder_.CreatePHI(pointer, 3);
  result->addIncoming(prefix, entry);
  result->addIncoming(prefix, append);
  result->addIncoming(replacement, grown);
  Store(instruction.dst, result, {.kind = Kind::String, .name = frontend::kStringTypeName});
}

std::expected<void, std::string> FunctionEmitter::EmitScalarToString(
    const ir::Instruction& instruction) {
  const auto& type = source_.value_types.at(instruction.lhs);
  if (type.nullable ||
      (type.kind != Kind::Int && type.kind != Kind::Double && type.kind != Kind::Bool)) {
    return std::unexpected("native scalar formatting requires a non-null scalar operand");
  }
  auto format =
      module_.getOrInsertFunction(runtime::kNativeScalarToStringSymbol, builder_.getPtrTy(),
                                  builder_.getPtrTy(), builder_.getPtrTy());
  auto* string = builder_.CreateCall(format, {body_->getArg(0), Pack(Encode(instruction.lhs), 0)});
  Check(builder_.CreateIsNotNull(string), ExecutionStatus::OutOfMemory);
  Store(instruction.dst, string, {.kind = Kind::String, .name = frontend::kStringTypeName});
  return {};
}

void FunctionEmitter::EmitScalarTextLength(const ir::Instruction& instruction) {
  const auto& type = source_.value_types.at(instruction.lhs);
  auto* value = Payload(instruction.lhs);
  llvm::Value* result = nullptr;
  if (type.kind == Kind::Bool) {
    result = builder_.CreateSelect(value, builder_.getInt64(std::string_view("true").size()),
                                   builder_.getInt64(std::string_view("false").size()));
  } else {
    const auto symbol = type.kind == Kind::Int ? runtime::kNativeIntegerTextLengthSymbol
                                               : runtime::kNativeDoubleTextLengthSymbol;
    auto length = module_.getOrInsertFunction(symbol, builder_.getInt64Ty(), value->getType());
    result = builder_.CreateCall(length, {value});
  }
  Store(instruction.dst, result, {.kind = Kind::Int, .name = frontend::kIntTypeName});
}

void FunctionEmitter::EmitComputedRead(const ir::Instruction& instruction, llvm::Value* cell) {
  auto read =
      module_.getOrInsertFunction(runtime::kNativeReadComputedSymbol, builder_.getInt8Ty(),
                                  builder_.getPtrTy(), builder_.getPtrTy(), builder_.getPtrTy());
  if (!CanInlineReactiveRead(instruction)) {
    CompleteCall(builder_.CreateCall(read, {body_->getArg(0), cell, result_}), instruction.dst);
    return;
  }
  // 私有单元始终由固定非 callable 布局创建；向导入的运行时 IR 传递这项存储契约。
  AssumeInlineObjectStorage(builder_, cell);
  auto cached =
      module_.getOrInsertFunction(runtime::kNativeTryReadComputedSymbol, builder_.getInt8Ty(),
                                  builder_.getPtrTy(), builder_.getPtrTy(), builder_.getPtrTy());
  const std::array<llvm::Value*, 3> arguments{body_->getArg(0), cell, result_};
  EmitCachedReactiveRead(instruction, {.read = read, .cached = cached}, arguments);
}

void FunctionEmitter::EmitTransientComputedCall(const ir::Instruction& instruction) {
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt64Ty();
  auto* status_type = builder_.getInt8Ty();
  auto* type = llvm::FunctionType::get(status_type, {pointer, pointer, word, pointer}, false);
  const auto target = instruction.index;
  const auto callback = instruction.rhs;
  const auto name =
      generated_[target].body->getName().str() + ".computed.transient." + std::to_string(callback);
  auto* variant = llvm::cast<llvm::Function>(module_.getOrInsertFunction(name, type).getCallee());
  variant->setMetadata(
      kTransientComputedTargetMetadata,
      llvm::MDNode::get(module_.getContext(),
                        {
                            llvm::ConstantAsMetadata::get(builder_.getInt32(target)),
                            llvm::ConstantAsMetadata::get(builder_.getInt32(callback)),
                        }));
  const auto count = ir::CallArgumentCount(instruction);
  llvm::Value* fields = llvm::ConstantPointerNull::get(pointer);
  if (count != 0) {
    Builder allocation(&body_->getEntryBlock(), body_->getEntryBlock().begin());
    fields = allocation.CreateAlloca(llvm::ArrayType::get(pointer, count));
    for (std::uint32_t index = 0; index < count; ++index) {
      builder_.CreateStore(slots_[instruction.lhs + index],
                           builder_.CreateConstGEP1_64(pointer, fields, index));
    }
  }
  auto* execution = body_->getArg(0);
  auto* depth = builder_.CreateAdd(entry_depth_, builder_.getInt64(1));
  llvm::Value* status = nullptr;
  if (callback == kInvalidFunctionTarget) {
    status = builder_.CreateCall(variant, {execution, fields, depth, result_});
  } else {
    auto read = module_.getOrInsertFunction(runtime::kNativeCallTransientComputedSymbol,
                                            status_type, pointer, pointer, pointer, word, pointer);
    status = builder_.CreateCall(read, {execution, fields, variant, depth, result_});
  }
  CompleteCall(status, instruction.dst, program_.functions[target].return_type);
}

void FunctionEmitter::EmitTransientComputedCallback(const ir::Instruction& instruction,
                                                    std::uint32_t callback) {
  PrepareObservableCall();
  auto* depth = builder_.CreateAdd(entry_depth_, builder_.getInt64(1));
  auto* status = builder_.CreateCall(generated_[callback].borrowed,
                                     {body_->getArg(0), body_->getArg(1), depth, result_});
  CompleteCall(status, instruction.dst, program_.functions[callback].return_type);
}

void FunctionEmitter::EmitCachedReactiveRead(const ir::Instruction& instruction,
                                             ReactiveReadEntries entries,
                                             std::span<llvm::Value* const> arguments) {
  auto* hit = builder_.CreateCall(entries.cached, {arguments.data(), arguments.size()});
  auto& context = module_.getContext();
  auto* ready = llvm::BasicBlock::Create(context, "reactive.cached", body_);
  auto* refresh = llvm::BasicBlock::Create(context, "reactive.refresh", body_);
  auto* done = llvm::BasicBlock::Create(context, "reactive.done", body_);
  builder_.CreateCondBr(builder_.CreateICmpNE(hit, builder_.getInt8(0)), ready, refresh,
                        llvm::MDBuilder(context).createLikelyBranchWeights());
  builder_.SetInsertPoint(ready);
  Unpack(instruction.dst);
  builder_.CreateBr(done);
  builder_.SetInsertPoint(refresh);
  // 缓存失效或首次登记依赖才可能分配、执行 getter 或抛错；此前无需发布根和调用位置。
  PrepareInlineRuntimeCall();
  CompleteCall(builder_.CreateCall(entries.read, {arguments.data(), arguments.size()}),
               instruction.dst);
  PollAfterRuntimeCall();
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
}

FunctionEmitter::ReactiveFieldOperands FunctionEmitter::LoadReactiveFieldOperands(
    const ir::Instruction& instruction) {
  auto* owner = CheckedReference(instruction.lhs);
  return {
      .owner = owner,
      .declaration = Payload(instruction.lhs + 1),
      .slot = builder_.CreateTrunc(Payload(instruction.lhs + 2), builder_.getInt32Ty()),
  };
}

void FunctionEmitter::EmitReactiveFieldRead(const ir::Instruction& instruction, Builtin builtin) {
  const auto [owner, declaration, slot] = LoadReactiveFieldOperands(instruction);
  if (builtin == Builtin::ReactiveReadComputedField && CanInlineReactiveRead(instruction)) {
    // 固定布局的 computed 字段只存放私有计算单元；直接取槽后进入同一个响应式读契约。
    auto* fields = ByteAddress(owner, runtime::NativeMemoryLayout::kInlineObjectFields);
    auto* cell = LoadMemory(
        builder_.getPtrTy(),
        builder_.CreateInBoundsGEP(builder_.getPtrTy(), fields, Payload(instruction.lhs + 2)),
        MemoryRegion::FieldPayloads);
    EmitComputedRead(instruction, cell);
    return;
  }
  const auto symbol = builtin == Builtin::ReactiveReadField
                          ? runtime::kNativeReadSignalFieldSymbol
                          : runtime::kNativeReadComputedFieldSymbol;
  auto read = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), builder_.getPtrTy(),
                                          builder_.getPtrTy(), builder_.getInt64Ty(),
                                          builder_.getInt32Ty(), builder_.getPtrTy());
  const std::array<llvm::Value*, 5> arguments{
      body_->getArg(0), owner, declaration, slot, result_,
  };
  if (builtin == Builtin::ReactiveReadField && CanInlineReactiveRead(instruction)) {
    // 固定脚本字段的标量/引用载荷已在构造时写入；只有新增或重排依赖需要完整运行时边界。
    AssumeInlineObjectStorage(builder_, owner);
    auto cached = module_.getOrInsertFunction(
        runtime::kNativeTryReadSignalFieldSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
        builder_.getPtrTy(), builder_.getInt64Ty(), builder_.getInt32Ty(), builder_.getPtrTy());
    EmitCachedReactiveRead(instruction, {.read = read, .cached = cached}, arguments);
    return;
  }
  CompleteCall(builder_.CreateCall(read, {arguments.data(), arguments.size()}), instruction.dst);
}

void FunctionEmitter::EmitReactiveFieldWrite(const ir::Instruction& instruction) {
  const auto [owner, declaration, slot] = LoadReactiveFieldOperands(instruction);
  const auto value_reg = instruction.lhs + 3;
  const auto& type = source_.value_types.at(value_reg);
  const auto* storage = field_targets_.FindClass(source_.value_types.at(instruction.lhs));
  auto* pointer = builder_.getPtrTy();
  if (IsClosedLinkedProgram(program_.native_mode, placement_) && storage != nullptr &&
      storage->kind == ir::Class::Kind::Instance && !storage->callable &&
      type.kind == Kind::Double && !type.nullable) {
    AssumeInlineObjectStorage(builder_, owner);
    auto write = module_.getOrInsertFunction(
        runtime::kNativeWriteInlineDoubleSignalSymbol, builder_.getInt8Ty(), pointer, pointer,
        builder_.getInt64Ty(), builder_.getInt32Ty(), builder_.getDoubleTy());
    CompleteCall(
        builder_.CreateCall(write, {body_->getArg(0), owner, declaration, slot, Load(value_reg)}),
        instruction.dst);
    return;
  }
  auto write = module_.getOrInsertFunction(runtime::kNativeWriteSignalFieldSymbol,
                                           builder_.getInt8Ty(), pointer, pointer,
                                           builder_.getInt64Ty(), builder_.getInt32Ty(), pointer);
  auto* value = Pack(Encode(value_reg), 0);
  CompleteCall(builder_.CreateCall(write, {body_->getArg(0), owner, declaration, slot, value}),
               instruction.dst);
}

void FunctionEmitter::EmitArraySlice(const ir::Instruction& instruction) {
  auto* array = CheckedReference(instruction.lhs);
  auto helper = module_.getOrInsertFunction(runtime::kNativeSliceArraySymbol, builder_.getPtrTy(),
                                            builder_.getPtrTy(), builder_.getPtrTy(),
                                            builder_.getInt64Ty(), builder_.getInt64Ty());
  MarkHeapAllocation(*llvm::cast<llvm::Function>(helper.getCallee()));
  auto* copy = builder_.CreateCall(helper, {
                                               body_->getArg(0),
                                               array,
                                               Payload(instruction.lhs + 1),
                                               Payload(instruction.lhs + 2),
                                           });
  Check(builder_.CreateIsNotNull(copy), ExecutionStatus::OutOfMemory);
  Store(instruction.dst, copy, source_.value_types.at(instruction.dst));
  RecordFrameAllocation(copy);
}

void FunctionEmitter::RecordFrameAllocation(llvm::Value* object) {
  if (!frame_storage_plan_) {
    return;
  }
  if (frame_storage_plan_->instruction == instruction_index_) {
    frame_result_ = object;
    frame_storage_epoch_ = LoadMemory(
        builder_.getInt64Ty(),
        ByteAddress(ControlState(), offsetof(runtime::NativeControlState, observation_epoch)),
        MemoryRegion::Execution);
  } else if (frame_storage_plan_->byte_view == instruction_index_) {
    frame_result_ = object;
  }
}

void FunctionEmitter::EmitStringLength(const ir::Instruction& instruction, Builtin builtin) {
  if (const auto* text = StringConstant(instruction.lhs)) {
    const auto length = builtin == Builtin::StringLength ? Utf8Length(*text) : text->size();
    Store(instruction.dst, builder_.getInt64(length),
          {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  auto* string = CheckedReference(instruction.lhs);
  const auto offset = builtin == Builtin::StringLength ? runtime::NativeMemoryLayout::kStringLength
                                                       : runtime::NativeMemoryLayout::kObjectLength;
  auto* length = builder_.CreateLoad(builder_.getInt32Ty(), ByteAddress(string, offset));
  Store(instruction.dst, builder_.CreateZExt(length, builder_.getInt64Ty()),
        {.kind = Kind::Int, .name = frontend::kIntTypeName});
}

void FunctionEmitter::EmitStringArray(const ir::Instruction& instruction, Builtin builtin) {
  auto* string = CheckedReference(instruction.lhs);
  auto* index = builder_.CreateTrunc(Payload(instruction.lhs + 1), builder_.getInt32Ty());
  auto* pointer = builder_.getPtrTy();
  const auto symbol = builtin == Builtin::StringCodePoints ? runtime::kNativeStringCodePointsSymbol
                                                           : runtime::kNativeStringGraphemesSymbol;
  auto allocate = module_.getOrInsertFunction(symbol, pointer, pointer, pointer, index->getType());
  MarkHeapAllocation(*llvm::cast<llvm::Function>(allocate.getCallee()));
  auto* array = builder_.CreateCall(allocate, {body_->getArg(0), string, index});
  Check(builder_.CreateIsNotNull(array), ExecutionStatus::OutOfMemory);
  Store(instruction.dst, array, source_.value_types.at(instruction.dst));
}

void FunctionEmitter::EmitNumericParse(const ir::Instruction& instruction, Builtin builtin) {
  auto* source = CheckedReference(instruction.lhs);
  auto* radix = builtin == Builtin::IntParse || builtin == Builtin::IntTryParse
                    ? Pack(Encode(instruction.lhs + 1), 0)
                    : llvm::ConstantPointerNull::get(builder_.getPtrTy());
  auto* pointer = builder_.getPtrTy();
  auto parse = module_.getOrInsertFunction(runtime::kNativeNumericParseSymbol, builder_.getInt8Ty(),
                                           builder_.getInt32Ty(), pointer, pointer, pointer);
  CompleteCall(
      builder_.CreateCall(parse, {builder_.getInt32(instruction.index), source, radix, result_}),
      instruction.dst);
}

void FunctionEmitter::EmitRegExpMatch(const ir::Instruction& instruction, Builtin builtin) {
  auto* match = CheckedReference(instruction.lhs);
  if (builtin == Builtin::RegExpMatchStart || builtin == Builtin::RegExpMatchEnd) {
    const auto offset = builtin == Builtin::RegExpMatchStart
                            ? runtime::NativeMemoryLayout::kRegExpMatchStart
                            : runtime::NativeMemoryLayout::kRegExpMatchEnd;
    auto* point =
        LoadMemory(builder_.getInt32Ty(), ByteAddress(match, offset), MemoryRegion::HeapHeader);
    MarkInvariant(*point);
    Store(instruction.dst, builder_.CreateZExt(point, builder_.getInt64Ty()),
          source_.value_types.at(instruction.dst));
    return;
  }
  const auto named = builtin == Builtin::RegExpMatchNamedGroup;
  auto* argument = named ? CheckedReference(instruction.lhs + 1) : Payload(instruction.lhs + 1);
  const auto symbol =
      named ? runtime::kNativeRegExpNamedGroupSymbol : runtime::kNativeRegExpGroupSymbol;
  auto* pointer = builder_.getPtrTy();
  auto read = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), pointer, pointer,
                                          argument->getType(), pointer);
  CompleteCall(builder_.CreateCall(read, {body_->getArg(0), match, argument, result_}),
               instruction.dst);
}

std::expected<void, std::string> FunctionEmitter::EmitBuiltin(const ir::Instruction& instruction) {
  const auto builtin = static_cast<Builtin>(instruction.index);
  if (builtin == Builtin::ReactiveUpdate && escape_.update_callback) {
    auto update = module_.getOrInsertFunction(
        runtime::kNativeUpdateBorrowedSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
        builder_.getPtrTy(), builder_.getPtrTy(), builder_.getInt64Ty(), builder_.getPtrTy());
    auto* status =
        builder_.CreateCall(update, {
                                        body_->getArg(0),
                                        body_->getArg(1),
                                        generated_[*escape_.update_callback].borrowed,
                                        builder_.CreateAdd(entry_depth_, builder_.getInt64(1)),
                                        result_,
                                    });
    CompleteCall(status, instruction.dst);
    return {};
  }
  if (IsGuardedArrayScan(builtin)) {
    EmitGuardedArrayScan(instruction, builtin);
    return {};
  }
  if (IsByteStorageAccess(builtin) && builtin != Builtin::ByteDataSetFloat32) {
    EmitByteBuiltin(instruction, builtin);
    return {};
  }
  switch (builtin) {
    case Builtin::BindRuntimeType: {
      const auto first = instruction.lhs;
      const auto& type = source_.value_types[first];
      if (type.kind != Kind::Future && type.kind != Kind::Completer) {
        return std::unexpected("native future binding requires a typed Future or Completer");
      }
      auto* pointer = builder_.getPtrTy();
      auto bind =
          module_.getOrInsertFunction(runtime::kNativeBindFutureTypeSymbol, builder_.getInt8Ty(),
                                      pointer, pointer, builder_.getInt64Ty());
      auto* object = Load(first);
      CheckStatus(builder_.CreateCall(bind, {body_->getArg(0), object, Payload(first + 1)}));
      Store(instruction.dst, object, type);
      return {};
    }
    case Builtin::NewByteArray:
    case Builtin::ByteDataView:
      EmitByteAllocation(instruction, builtin);
      return {};
    case Builtin::ReactiveReadComputed: {
      auto* cell = CheckedReference(instruction.lhs);
      EmitComputedRead(instruction, cell);
      return {};
    }
    case Builtin::ReactiveReadField:
    case Builtin::ReactiveReadComputedField:
      EmitReactiveFieldRead(instruction, builtin);
      return {};
    case Builtin::ReactiveWriteField:
      EmitReactiveFieldWrite(instruction);
      return {};
    case Builtin::Reflection:
    case Builtin::ReflectionInvoke:
      EmitReflection(instruction);
      return {};
    case Builtin::MutableStringAppend:
    case Builtin::MutableStringAppendCodePoint:
      if (const auto plan = PlanStringAppend(instruction)) {
        EmitMutableStringAppend(instruction, *plan);
        return {};
      }
      break;
    case Builtin::StringCodePointAt:
      if (placement_ == NativeCodePlacement::Linked) {
        EmitStringCodePointAt(instruction);
        return {};
      }
      break;
    case Builtin::StringIsCodePointBoundary:
      EmitStringBoundary(instruction);
      return {};
    case Builtin::StringCodePoints:
    case Builtin::StringGraphemes:
      EmitStringArray(instruction, builtin);
      return {};
    case Builtin::RegExpMatchStart:
    case Builtin::RegExpMatchEnd:
    case Builtin::RegExpMatchGroup:
    case Builtin::RegExpMatchNamedGroup:
      EmitRegExpMatch(instruction, builtin);
      return {};
    case Builtin::StringByteOffsetAt: {
      auto* string = CheckedReference(instruction.lhs);
      auto* index = Payload(instruction.lhs + 1);
      auto* length = LoadMemory(builder_.getInt32Ty(),
                                ByteAddress(string, runtime::NativeMemoryLayout::kStringLength),
                                MemoryRegion::HeapHeader);
      MarkInvariant(*length);
      auto& context = module_.getContext();
      auto* present = llvm::BasicBlock::Create(context, "string.offset.present", body_);
      auto* absent = llvm::BasicBlock::Create(context, "string.offset.absent", body_);
      auto* done = llvm::BasicBlock::Create(context, "string.offset.done", body_);
      builder_.CreateCondBr(
          builder_.CreateICmpULE(index, builder_.CreateZExt(length, builder_.getInt64Ty())),
          present, absent);
      const auto& type = source_.value_types.at(instruction.dst);
      builder_.SetInsertPoint(present);
      auto offset =
          module_.getOrInsertFunction(runtime::kNativeStringByteOffsetSymbol, builder_.getInt64Ty(),
                                      builder_.getPtrTy(), builder_.getInt32Ty());
      auto* result =
          builder_.CreateCall(offset, {string, builder_.CreateTrunc(index, builder_.getInt32Ty())});
      Store(instruction.dst, MakeOptional(builder_, builder_.getTrue(), result, type), type);
      builder_.CreateBr(done);
      builder_.SetInsertPoint(absent);
      Store(instruction.dst,
            MakeOptional(builder_, builder_.getFalse(), builder_.getInt64(0), type), type);
      builder_.CreateBr(done);
      builder_.SetInsertPoint(done);
      return {};
    }
    case Builtin::StringSlice:
    case Builtin::StringSliceBytes: {
      auto* string = CheckedReference(instruction.lhs);
      const auto symbol = builtin == Builtin::StringSlice ? runtime::kNativeStringSliceSymbol
                                                          : runtime::kNativeStringSliceBytesSymbol;
      auto slice = module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), builder_.getPtrTy(),
                                               builder_.getPtrTy(), builder_.getInt64Ty(),
                                               builder_.getInt64Ty(), builder_.getPtrTy());
      CheckStatus(builder_.CreateCall(slice, {
                                                 body_->getArg(0),
                                                 string,
                                                 Payload(instruction.lhs + 1),
                                                 Payload(instruction.lhs + 2),
                                                 result_,
                                             }));
      Store(instruction.dst, builder_.CreateLoad(builder_.getPtrTy(), result_),
            {.kind = Kind::String, .name = frontend::kStringTypeName});
      return {};
    }
    case Builtin::StringIndexOf: {
      auto* string = CheckedReference(instruction.lhs);
      auto* part = CheckedReference(instruction.lhs + 1);
      auto find = module_.getOrInsertFunction(
          runtime::kNativeStringIndexOfSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
          builder_.getPtrTy(), builder_.getPtrTy(), builder_.getPtrTy());
      CheckStatus(builder_.CreateCall(find, {body_->getArg(0), string, part, result_}));
      Store(instruction.dst, builder_.CreateLoad(builder_.getInt64Ty(), result_),
            {.kind = Kind::Int, .name = frontend::kIntTypeName});
      return {};
    }
    case Builtin::StringTrim: {
      auto* string = CheckedReference(instruction.lhs);
      auto trim = module_.getOrInsertFunction(runtime::kNativeStringTrimSymbol, builder_.getPtrTy(),
                                              builder_.getPtrTy(), builder_.getPtrTy());
      auto* result = builder_.CreateCall(trim, {body_->getArg(0), string});
      Check(builder_.CreateIsNotNull(result), ExecutionStatus::OutOfMemory);
      Store(instruction.dst, result, {.kind = Kind::String, .name = frontend::kStringTypeName});
      return {};
    }
    case Builtin::StringStartsWith:
    case Builtin::StringEndsWith: {
      auto* string = CheckedReference(instruction.lhs);
      auto* affix = CheckedReference(instruction.lhs + 1);
      auto compare = module_.getOrInsertFunction(runtime::kNativeStringAffixSymbol,
                                                 builder_.getInt8Ty(), builder_.getPtrTy(),
                                                 builder_.getPtrTy(), builder_.getInt8Ty());
      const auto kind = builtin == Builtin::StringStartsWith ? runtime::NativeStringAffix::Prefix
                                                             : runtime::NativeStringAffix::Suffix;
      auto* result = builder_.CreateCall(
          compare, {string, affix, builder_.getInt8(static_cast<std::uint8_t>(kind))});
      Store(instruction.dst, builder_.CreateICmpNE(result, builder_.getInt8(0)),
            {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
      return {};
    }
    case Builtin::ScalarToString:
      return EmitScalarToString(instruction);
    case Builtin::ScalarTextLength:
      EmitScalarTextLength(instruction);
      return {};
    case Builtin::NumericToInt:
    case Builtin::NumericToDouble: {
      const auto& type = source_.value_types.at(instruction.lhs);
      if (type.nullable || (type.kind != Kind::Int && type.kind != Kind::Double)) {
        return std::unexpected("native numeric conversion requires a non-null numeric operand");
      }
      EmitNumericConversion(instruction, builtin);
      return {};
    }
    case Builtin::IntParse:
    case Builtin::IntTryParse:
    case Builtin::DoubleParse:
    case Builtin::DoubleTryParse:
      EmitNumericParse(instruction, builtin);
      return {};
    case Builtin::JsonStringifyIntegerRecords:
      CheckInlinedCallDepth();
      EmitRuntimeBuiltin(instruction);
      return {};
    case Builtin::JsonPrivateParse:
      EmitJsonViewParse(instruction);
      return {};
    case Builtin::JsonPrivateRead:
      EmitJsonViewRead(instruction);
      return {};
    case Builtin::JsonPrivateSafeParse:
    case Builtin::JsonPrivateResultRead:
    case Builtin::JsonPrivateErrorCompare:
      EmitPrivateJSONResult(instruction);
      return {};
    case Builtin::ArrayLength:
    case Builtin::ArrayCapacity:
    case Builtin::ArrayMutation:
    case Builtin::ArrayCheckMutation:
    case Builtin::ArrayClear:
    case Builtin::ArrayPush:
      EmitArrayBuiltin(instruction, builtin);
      return {};
    case Builtin::ArrayIncludes:
      if (ir::HasInlineArraySearchKey(source_, instruction)) {
        EmitArrayIncludes(instruction);
        return {};
      }
      break;
    case Builtin::ArrayFindInt:
      EmitIntegerArraySearch(instruction, builtin);
      return {};
    case Builtin::ArrayFilterIntLess: {
      auto* pointer = builder_.getPtrTy();
      auto* word = builder_.getInt64Ty();
      auto filter =
          module_.getOrInsertFunction(runtime::kNativeFilterIntegerRangeSymbol,
                                      builder_.getInt8Ty(), pointer, pointer, word, word, pointer);
      const auto first = instruction.lhs;
      auto* source = CheckedReference(first);
      auto* output = CheckedReference(first + 1);
      CheckStatus(builder_.CreateCall(
          filter, {source, output, Payload(first + 2), Payload(first + 3), result_}));
      auto* next = builder_.CreateLoad(builder_.getInt32Ty(), result_);
      Store(instruction.dst, builder_.CreateZExt(next, word), source_.value_types[instruction.dst]);
      return {};
    }
    case Builtin::ArrayPop:
      if (CanInlineArrayPop(instruction)) {
        EmitArrayBuiltin(instruction, builtin);
        return {};
      }
      break;
    case Builtin::ArraySlice:
      EmitArraySlice(instruction);
      return {};
    case Builtin::ArraySortIntAscending:
    case Builtin::ArraySortIntDescending:
    case Builtin::ArrayIntegerDifferencesFit: {
      auto* pointer = builder_.getPtrTy();
      const auto order =
          module_.getOrInsertFunction(runtime::kNativeIntegerArrayOrderSymbol, builder_.getInt8Ty(),
                                      pointer, builder_.getInt32Ty(), pointer);
      auto* array = CheckedReference(instruction.lhs);
      CompleteCall(
          builder_.CreateCall(order, {array, builder_.getInt32(instruction.index), result_}),
          instruction.dst);
      return {};
    }
    case Builtin::StringLength:
    case Builtin::StringByteLength:
      EmitStringLength(instruction, builtin);
      return {};
    case Builtin::MapGet:
    case Builtin::MapSet:
    case Builtin::SetAdd:
    case Builtin::CollectionHas:
    case Builtin::CollectionSize:
    case Builtin::CollectionDelete:
      EmitCollectionBuiltin(instruction, builtin);
      return {};
    case Builtin::ArrayReserve: {
      using runtime::NativeMemoryLayout;
      auto* array = CheckedReference(instruction.lhs);
      auto* length_address = ByteAddress(array, NativeMemoryLayout::kObjectLength);
      auto* length = LoadMemory(builder_.getInt32Ty(), length_address, MemoryRegion::HeapHeader);
      auto* requested = Payload(instruction.lhs + 1);
      EmitRuntimeBuiltin(instruction);
      // reserve 的成功契约保留长度并满足容量；将运行时保证交给 LLVM 消除后续扩容分支。
      auto* after = LoadMemory(builder_.getInt32Ty(), length_address, MemoryRegion::HeapHeader);
      auto* capacity =
          LoadMemory(builder_.getInt32Ty(), ByteAddress(array, NativeMemoryLayout::kArrayCapacity),
                     MemoryRegion::HeapHeader);
      builder_.CreateAssumption(builder_.CreateICmpEQ(after, length));
      builder_.CreateAssumption(
          builder_.CreateICmpUGE(builder_.CreateZExt(capacity, builder_.getInt64Ty()), requested));
      return {};
    }
    default:
      break;
  }
  EmitRuntimeBuiltin(instruction);
  return {};
}

void FunctionEmitter::EmitRuntimeBuiltin(const ir::Instruction& instruction) {
  CompleteCall(CallRuntimeBuiltin(instruction), instruction.dst);
}

llvm::Value* FunctionEmitter::CallRuntimeBuiltin(const ir::Instruction& instruction) {
  const auto count = ir::CallArgumentCount(instruction);
  if (ir::IsIntegerArrayBatch(instruction)) {
    auto* array = CheckedReference(instruction.lhs);
    auto* integer = builder_.getInt64Ty();
    auto* items = ByteAddress(result_, sizeof(runtime::NativeValue));
    for (std::uint32_t index = 1; index < count; ++index) {
      auto* slot = builder_.CreateConstGEP1_64(integer, items, index - 1);
      builder_.CreateStore(Payload(instruction.lhs + index), slot);
    }
    auto* pointer = builder_.getPtrTy();
    auto* word = builder_.getInt32Ty();
    const auto batch =
        module_.getOrInsertFunction(runtime::kNativeIntegerArrayBatchSymbol, builder_.getInt8Ty(),
                                    pointer, pointer, word, pointer, word, pointer);
    return builder_.CreateCall(batch, {
                                          body_->getArg(0),
                                          array,
                                          builder_.getInt32(instruction.index),
                                          items,
                                          builder_.getInt32(count - 1),
                                          result_,
                                      });
  }
  PackArguments(instruction.lhs, count);
  if (instruction.index == static_cast<std::uint32_t>(Builtin::ReflectionInvoke)) {
    auto invoke = module_.getOrInsertFunction(
        runtime::kNativeReflectionInvokeSymbol, builder_.getInt8Ty(), builder_.getPtrTy(),
        builder_.getPtrTy(), builder_.getInt64Ty(), builder_.getPtrTy());
    return builder_.CreateCall(invoke,
                               {body_->getArg(0), arguments_, builder_.getInt64(count), result_});
  }
  const auto symbol = IsDevelopmentBuiltin(static_cast<Builtin>(instruction.index))
                          ? kDevelopmentBuiltinSymbol
                          : runtime::kNativeBuiltinSymbol;
  auto helper =
      module_.getOrInsertFunction(symbol, builder_.getInt8Ty(), builder_.getPtrTy(),
                                  builder_.getInt32Ty(), builder_.getPtrTy(), builder_.getPtrTy());
  return builder_.CreateCall(
      helper, {body_->getArg(0), builder_.getInt32(instruction.index), arguments_, result_});
}

llvm::Value* FunctionEmitter::EmitTypeTest(const ir::Instruction& instruction) {
  using runtime::NativeValueKind;
  const auto type = instruction.index;
  const auto& constraint = program_.layouts.types.at(type);
  std::optional<NativeValueKind> expected;
  switch (constraint.kind) {
    case layout::Type::Kind::Dynamic:
      return builder_.getTrue();
    case layout::Type::Kind::Bool:
      expected = NativeValueKind::Boolean;
      break;
    case layout::Type::Kind::Int:
      expected = NativeValueKind::Integer;
      break;
    case layout::Type::Kind::Double:
      expected = NativeValueKind::Double;
      break;
    case layout::Type::Kind::String:
      expected = NativeValueKind::String;
      break;
    default:
      break;
  }
  auto* encoded = Encode(instruction.lhs);
  if (expected) {
    auto* kind = builder_.CreateExtractValue(encoded, 1);
    auto* matches =
        builder_.CreateICmpEQ(kind, builder_.getInt8(static_cast<std::uint8_t>(*expected)));
    return constraint.nullable
               ? builder_.CreateOr(
                     matches, builder_.CreateICmpEQ(kind, builder_.getInt8(NativeKind(Kind::Null))))
               : matches;
  }
  auto helper =
      module_.getOrInsertFunction(runtime::kNativeTypeTestSymbol, builder_.getInt8Ty(),
                                  builder_.getPtrTy(), builder_.getInt32Ty(), builder_.getPtrTy());
  auto* matches =
      builder_.CreateCall(helper, {body_->getArg(0), builder_.getInt32(type), Pack(encoded, 0)});
  return builder_.CreateICmpNE(matches, builder_.getInt8(0));
}

void FunctionEmitter::EmitNewArray(const ir::Instruction& instruction) {
  auto* context = body_->getArg(0);
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt32Ty();
  auto* index = builder_.getInt32(instruction.index);
  auto* length = instruction.opcode == Opcode::NewArray
                     ? builder_.getInt64(std::bit_cast<std::uint64_t>(instruction.immediate))
                     : Payload(instruction.lhs);
  if (instruction.opcode != Opcode::NewArray) {
    Check(builder_.CreateICmpSGE(length, builder_.getInt64(0)), ExecutionStatus::IndexOutOfBounds);
  }
  const auto& type = source_.value_types.at(instruction.dst);
  const bool reactive = type.kind == Kind::ReactiveList;
  const auto reserved = instruction.opcode == Opcode::NewReservedArray;
  auto symbol = reactive ? runtime::kNativeNewReactiveListSymbol : runtime::kNativeNewArraySymbol;
  if (reserved) {
    symbol = runtime::kNativeNewReservedArraySymbol;
  } else if (instruction.opcode == Opcode::NewMapResultArray) {
    symbol = runtime::kNativeNewMapResultArraySymbol;
  }
  auto helper = module_.getOrInsertFunction(symbol, pointer, pointer, word, builder_.getInt64Ty());
  auto& allocation = *llvm::cast<llvm::Function>(helper.getCallee());
  MarkHeapAllocation(allocation);
  if (!reactive) {
    allocation.addRetAttr(llvm::Attribute::getWithDereferenceableOrNullBytes(
        module_.getContext(),
        sizeof(runtime::HeapObject) + sizeof(runtime::internal::ArrayStorage)));
  }
  auto* array = builder_.CreateCall(helper, {context, index, length});
  Check(builder_.CreateIsNotNull(array), ExecutionStatus::OutOfMemory);
  auto* record = EncodeValue(builder_, array, {.kind = Kind::Array, .name = {}});
  Store(instruction.dst, DecodeValue(builder_, record, type), type);
  RecordFrameAllocation(array);
  if (reactive) {
    return;
  }
  auto* actual = LoadMemory(builder_.getInt32Ty(),
                            ByteAddress(array, runtime::NativeMemoryLayout::kObjectLength),
                            MemoryRegion::HeapHeader);
  builder_.CreateAssumption(
      builder_.CreateICmpEQ(builder_.CreateZExt(actual, builder_.getInt64Ty()),
                            reserved ? builder_.getInt64(0) : length));
}

void FunctionEmitter::EmitNewInstance(const ir::Instruction& instruction) {
  const auto& type = source_.value_types.at(instruction.dst);
  if (instruction.inline_value) {
    Store(instruction.dst, llvm::Constant::getNullValue(ValueType(module_.getContext(), type)),
          type);
    return;
  }
  auto* context = body_->getArg(0);
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt32Ty();
  auto* index = builder_.getInt32(instruction.index);
  if (program_.classes.at(instruction.index).callable) {
    auto helper = module_.getOrInsertFunction(runtime::kNativeNewCallableSymbol,
                                              builder_.getInt8Ty(), pointer, word, pointer);
    CompleteCall(builder_.CreateCall(helper, {context, index, result_}), instruction.dst);
    return;
  }
  auto helper =
      module_.getOrInsertFunction(runtime::kNativeNewObjectSymbol, pointer, pointer, word);
  auto& allocation = *llvm::cast<llvm::Function>(helper.getCallee());
  // 普通实例由此入口分配；可调用值的版本绑定和身份复用由其专用入口处理。
  MarkHeapAllocation(allocation);
  auto* object = builder_.CreateCall(helper, {context, index});
  Check(builder_.CreateIsNotNull(object), ExecutionStatus::OutOfMemory);
  if (program_.native_mode == NativeProgramMode::Closed) {
    using runtime::NativeMemoryLayout;
    auto* count = LoadMemory(word, ByteAddress(object, NativeMemoryLayout::kObjectFieldCount),
                             MemoryRegion::HeapHeader);
    // 新实例的实际类已由分配操作确定；封闭镜像没有后续字段迁移。
    builder_.CreateAssumption(builder_.CreateICmpEQ(
        count, builder_.getInt32(program_.layouts.classes.at(instruction.index).field_count)));
  }
  auto* record = EncodeValue(builder_, object, {.kind = Kind::Class, .name = {}});
  Store(instruction.dst, DecodeValue(builder_, record, type), type);
}

std::expected<void, std::string> FunctionEmitter::EmitReference(
    const ir::Instruction& instruction) {
  auto* context = body_->getArg(0);
  auto* pointer = builder_.getPtrTy();
  auto* word = builder_.getInt32Ty();
  auto* status_type = builder_.getInt8Ty();
  auto* const index = builder_.getInt32(instruction.index);
  llvm::Value* status = nullptr;
  switch (instruction.opcode) {
    case Opcode::LoadString:
      Store(instruction.dst, constants_.at(ConstantSlot(instruction)),
            {.kind = Kind::String, .name = {}});
      return {};
    case Opcode::LoadConstantCallable: {
      const auto& type = source_.value_types.at(instruction.dst);
      Store(instruction.dst, constants_.at(ConstantSlot(instruction)), type);
      return {};
    }
    case Opcode::NewInstance:
      EmitNewInstance(instruction);
      return {};
    case Opcode::NewArray:
    case Opcode::NewDynamicArray:
    case Opcode::NewReservedArray:
    case Opcode::NewMapResultArray:
      EmitNewArray(instruction);
      return {};
    case Opcode::NewCollection: {
      auto helper = module_.getOrInsertFunction(runtime::kNativeNewCollectionSymbol, status_type,
                                                pointer, word, pointer, word);
      auto* capacity = builder_.getInt32(static_cast<std::uint32_t>(instruction.immediate));
      status = builder_.CreateCall(helper, {context, index, result_, capacity});
      break;
    }
    case Opcode::CallIndirect: {
      if (escape_.transient_computed_callback) {
        EmitTransientComputedCallback(instruction, *escape_.transient_computed_callback);
        return {};
      }
      if (const auto target = CallTarget(instruction_index_)) {
        EmitCall(instruction, *target);
        return {};
      }
      const auto count = instruction.index;
      if (const auto targets = ClosedNullaryTargets(instruction_index_); !targets.empty()) {
        EmitClosedNullaryCall(instruction, targets);
        return {};
      }
      if (ir::IsNullaryFunctionCall(source_, instruction)) {
        if (auto* dispatch = module_.getFunction(kClosedNullaryDispatchSymbol)) {
          auto helper =
              module_.getOrInsertFunction(runtime::kNativeCallDispatchedNullarySymbol, status_type,
                                          pointer, pointer, pointer, pointer);
          status =
              builder_.CreateCall(helper, {context, Reference(instruction.rhs), dispatch, result_});
          break;
        }
        auto helper = module_.getOrInsertFunction(runtime::kNativeCallNullarySymbol, status_type,
                                                  pointer, pointer, pointer);
        status = builder_.CreateCall(helper, {context, Reference(instruction.rhs), result_});
        break;
      }
      PackArguments(instruction.lhs, count, ArgumentPrefix::Implicit);
      auto* callable = Pack(Encode(instruction.rhs), static_cast<std::size_t>(count) + 1);
      auto helper =
          module_.getOrInsertFunction(runtime::kNativeCallIndirectSymbol, status_type, pointer,
                                      pointer, pointer, builder_.getInt64Ty(), pointer);
      status = builder_.CreateCall(
          helper, {context, callable, arguments_, builder_.getInt64(count), result_});
      break;
    }
    case Opcode::CallVirtual: {
      if (const auto target = CallTarget(instruction_index_)) {
        EmitCall(instruction, *target);
        return {};
      }
      const auto count = static_cast<std::size_t>(instruction.immediate);
      PackArguments(instruction.lhs, count);
      if (program_.native_mode == NativeProgramMode::Reloadable) {
        const auto selector = program_.selector_declarations.at(instruction.index);
        auto helper = module_.getOrInsertFunction(runtime::kNativeCallVirtualV3Symbol, status_type,
                                                  pointer, builder_.getInt64Ty(), pointer,
                                                  builder_.getInt64Ty(), pointer);
        status = builder_.CreateCall(helper, {
                                                 context,
                                                 builder_.getInt64(selector.value),
                                                 arguments_,
                                                 builder_.getInt64(count),
                                                 result_,
                                             });
        break;
      }
      auto helper =
          module_.getOrInsertFunction(runtime::kNativeCallVirtualV1Symbol, status_type, pointer,
                                      word, pointer, builder_.getInt64Ty(), pointer);
      status = builder_.CreateCall(helper,
                                   {context, index, arguments_, builder_.getInt64(count), result_});
      break;
    }
    case Opcode::GetGlobal:
    case Opcode::SetGlobal: {
      EmitGlobal(instruction);
      return {};
    }
    case Opcode::IsType:
    case Opcode::CheckedCast: {
      auto* condition = EmitTypeTest(instruction);
      if (instruction.opcode == Opcode::IsType) {
        Store(instruction.dst, condition, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
      } else {
        Check(condition, ExecutionStatus::InvalidCast);
        Store(instruction.dst, Load(instruction.lhs), source_.value_types.at(instruction.lhs));
      }
      return {};
    }
    case Opcode::Catch: {
      auto helper = module_.getOrInsertFunction(runtime::kNativeCatchSymbol, builder_.getVoidTy(),
                                                pointer, pointer);
      builder_.CreateCall(helper, {context, result_});
      Unpack(instruction.dst);
      return {};
    }
    case Opcode::ExceptionValue: {
      auto helper = module_.getOrInsertFunction(runtime::kNativeExceptionValueSymbol,
                                                builder_.getVoidTy(), pointer, pointer);
      builder_.CreateCall(helper, {Pack(Encode(instruction.lhs), 0), result_});
      Unpack(instruction.dst);
      return {};
    }
    case Opcode::Throw:
    case Opcode::Rethrow: {
      const auto symbol = instruction.opcode == Opcode::Throw ? runtime::kNativeThrowSymbol
                                                              : runtime::kNativeRethrowSymbol;
      auto helper = module_.getOrInsertFunction(symbol, status_type, pointer, pointer);
      Fail(builder_.CreateCall(helper, {context, Pack(Encode(instruction.lhs), 0)}));
      return {};
    }
    case Opcode::SetField:
      if (instruction.immediate != 0) {
        const auto target = static_cast<std::uint32_t>(instruction.immediate - 1);
        auto bind = module_.getOrInsertFunction(runtime::kNativeBindBorrowedComputedSymbol,
                                                builder_.getVoidTy(), pointer, pointer, pointer,
                                                pointer, builder_.getInt32Ty());
        builder_.CreateCall(bind, {
                                      context,
                                      Reference(instruction.dst),
                                      Reference(instruction.lhs),
                                      generated_[target].borrowed,
                                      builder_.getInt32(target),
                                  });
        return {};
      }
      [[fallthrough]];
    case Opcode::GetField:
      EmitField(instruction);
      return {};
    case Opcode::GetIndex:
    case Opcode::SetIndex:
    case Opcode::CheckRecordIndex:
      EmitIndex(instruction);
      return {};
    case Opcode::GetRecordField:
    case Opcode::SetRecordField:
      EmitRecordField(instruction);
      return {};
    case Opcode::PushRecord: {
      auto helper = module_.getOrInsertFunction(runtime::kNativePushRecordSymbol, status_type,
                                                pointer, pointer, pointer, pointer);
      status = builder_.CreateCall(
          helper, {context, Reference(instruction.lhs), Reference(instruction.rhs), result_});
      break;
    }
    case Opcode::BuiltinCall:
      return EmitBuiltin(instruction);
    case Opcode::StringConcat: {
      auto* left = Pack(Encode(instruction.lhs), 0);
      auto* right = Pack(Encode(instruction.rhs), 1);
      auto helper = module_.getOrInsertFunction(runtime::kNativeConcatSymbol, status_type, pointer,
                                                pointer, pointer, pointer);
      status = builder_.CreateCall(helper, {context, left, right, result_});
      break;
    }
    case Opcode::AppendPrivateString:
      EmitPrivateStringAppend(instruction);
      return {};
    case Opcode::FormatPrivateAscii:
    case Opcode::AppendPrivateAscii:
    case Opcode::ParsePrivateAscii:
    case Opcode::FindPrivateAsciiByte:
    case Opcode::SlicePrivateAscii:
    case Opcode::LowerPrivateAscii:
    case Opcode::UpperPrivateAscii:
    case Opcode::EqualPrivateAscii:
    case Opcode::NotEqualPrivateAscii:
    case Opcode::PrivateAsciiLength:
      EmitPrivateAscii(instruction);
      return {};
    case Opcode::EqualString:
    case Opcode::NotEqualString: {
      auto* left = Pack(Encode(instruction.lhs), 0);
      auto* right = Pack(Encode(instruction.rhs), 1);
      auto helper = module_.getOrInsertFunction(runtime::kNativeCompareStringsSymbol,
                                                builder_.getInt8Ty(), pointer, pointer);
      auto* compared =
          builder_.CreateICmpNE(builder_.CreateCall(helper, {left, right}), builder_.getInt8(0));
      if (instruction.opcode == Opcode::NotEqualString) {
        compared = builder_.CreateNot(compared);
      }
      Store(instruction.dst, compared, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
      return {};
    }
    case Opcode::StringInterpolate: {
      PackArguments(instruction.lhs, instruction.rhs);
      auto helper = module_.getOrInsertFunction(runtime::kNativeInterpolateSymbol, status_type,
                                                pointer, pointer, builder_.getInt64Ty(), pointer);
      status = builder_.CreateCall(
          helper, {context, arguments_, builder_.getInt64(instruction.rhs), result_});
      break;
    }
    case Opcode::Print: {
      auto* value = Pack(Encode(instruction.lhs), 0);
      auto helper = module_.getOrInsertFunction(runtime::kNativePrintSymbol, builder_.getVoidTy(),
                                                pointer, pointer);
      builder_.CreateCall(helper, {context, value});
      return {};
    }
    default:
      return std::unexpected("native lowering is not implemented for opcode " +
                             std::to_string(static_cast<unsigned>(instruction.opcode)));
  }
  CompleteCall(status, instruction.dst);
  return {};
}

}  // namespace vela::compiler::native
