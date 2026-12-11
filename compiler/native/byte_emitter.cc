#include "compiler/native/function_emitter.h"

#include <cstddef>
#include <cstdint>

#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Alignment.h>

#include "base/builtin.h"
#include "base/byte_access.h"
#include "base/execution_status.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/native/native_symbols.h"
#include "runtime/value/object.h"

namespace vela::compiler::native {
namespace {

llvm::Value* SwapByteOrder(Builder& builder, llvm::Value* bits, llvm::Value* swap) {
  if (bits->getType()->isIntegerTy(kBitsPerByte)) {
    return bits;
  }
  auto* reversed = builder.CreateIntrinsic(llvm::Intrinsic::bswap, {bits->getType()}, {bits});
  return builder.CreateSelect(swap, reversed, bits);
}

llvm::Value* DecodeByteNumber(Builder& builder, llvm::Value* bits, ByteNumber number) {
  if (number == ByteNumber::Float) {
    const auto narrow = bits->getType()->isIntegerTy(sizeof(float) * kBitsPerByte);
    auto* type = narrow ? builder.getFloatTy() : builder.getDoubleTy();
    auto* value = builder.CreateBitCast(bits, type);
    return narrow ? builder.CreateFPExt(value, builder.getDoubleTy()) : value;
  }
  return number == ByteNumber::Signed ? builder.CreateSExtOrTrunc(bits, builder.getInt64Ty())
                                      : builder.CreateZExtOrTrunc(bits, builder.getInt64Ty());
}

}  // namespace

void FunctionEmitter::EmitByteAllocation(const ir::Instruction& instruction, Builtin builtin) {
  auto* pointer = builder_.getPtrTy();
  auto* wide = builder_.getInt64Ty();
  auto* word = builder_.getInt32Ty();
  auto* execution = body_->getArg(0);
  llvm::CallInst* allocated = nullptr;
  if (builtin == Builtin::NewByteArray) {
    auto* length = Payload(instruction.lhs);
    Check(builder_.CreateICmpSGE(length, builder_.getInt64(0)),
          ExecutionStatus::InvalidNumericConversion);
    auto create =
        module_.getOrInsertFunction(runtime::kNativeNewByteArraySymbol, pointer, pointer, wide);
    allocated = builder_.CreateCall(create, {execution, length});
  } else {
    auto* owner = CheckedReference(instruction.lhs);
    auto* length = LoadMemory(word, ByteAddress(owner, runtime::NativeMemoryLayout::kObjectLength),
                              MemoryRegion::HeapHeader);
    MarkInvariant(*length);
    auto* size = builder_.CreateZExt(length, wide);
    auto* offset = Payload(instruction.lhs + 1);
    Check(builder_.CreateICmpULE(offset, size), ExecutionStatus::IndexOutOfBounds);
    auto* remaining = builder_.CreateSub(size, offset);
    auto* encoded = Encode(instruction.lhs + 2);
    auto* count = builder_.CreateSelect(
        builder_.CreateICmpEQ(builder_.CreateExtractValue(encoded, 1), builder_.getInt8(0)),
        remaining, builder_.CreateExtractValue(encoded, 0));
    Check(builder_.CreateICmpULE(count, remaining), ExecutionStatus::IndexOutOfBounds);
    auto create = module_.getOrInsertFunction(runtime::kNativeNewByteViewSymbol, pointer, pointer,
                                              pointer, word, word);
    allocated = builder_.CreateCall(create, {
                                                execution,
                                                owner,
                                                builder_.CreateTrunc(offset, word),
                                                builder_.CreateTrunc(count, word),
                                            });
  }
  MarkHeapAllocation(*allocated->getCalledFunction());
  Check(builder_.CreateIsNotNull(allocated), ExecutionStatus::OutOfMemory);
  Store(instruction.dst, allocated, source_.value_types.at(instruction.dst));
  RecordFrameAllocation(allocated);
}

llvm::Value* FunctionEmitter::ByteOrderSwap(ir::RegisterId order) {
  auto* value = Payload(order);
  Check(
      builder_.CreateICmpULE(value, builder_.getInt64(static_cast<std::uint64_t>(ByteOrder::Host))),
      ExecutionStatus::TypeError);
  const auto other = module_.getDataLayout().isLittleEndian() ? ByteOrder::Big : ByteOrder::Little;
  return builder_.CreateICmpEQ(value, builder_.getInt64(static_cast<std::uint64_t>(other)));
}

void FunctionEmitter::EmitByteBuiltin(const ir::Instruction& instruction, Builtin builtin) {
  using runtime::NativeMemoryLayout;
  auto* object = CheckedReference(instruction.lhs);
  auto* length =
      LoadMemory(builder_.getInt32Ty(), ByteAddress(object, NativeMemoryLayout::kObjectLength),
                 MemoryRegion::HeapHeader);
  MarkInvariant(*length);
  auto* count = builder_.CreateZExt(length, builder_.getInt64Ty());
  if (builtin == Builtin::ByteArrayLength || builtin == Builtin::ByteDataLength) {
    Store(instruction.dst, count, {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  const auto* access = FindByteAccess(builtin);
  const auto width = access == nullptr ? std::size_t{1} : access->width;
  const auto number = access == nullptr ? ByteNumber::Unsigned : access->number;
  const bool writing =
      builtin == Builtin::ByteArraySetIndex || (access != nullptr && builtin == access->set);
  auto* offset = Payload(instruction.lhs + 1);
  auto* required = builder_.getInt64(width);
  Check(builder_.CreateAnd(builder_.CreateICmpUGE(count, required),
                           builder_.CreateICmpULE(offset, builder_.CreateSub(count, required))),
        ExecutionStatus::IndexOutOfBounds);
  auto* swap =
      width == 1
          ? builder_.getFalse()
          : ByteOrderSwap(instruction.lhs + static_cast<ir::RegisterId>(BuiltinArity(builtin) - 1));
  llvm::Value* data = nullptr;
  if (access == nullptr) {
    data = ByteAddress(object, sizeof(runtime::HeapObject));
  } else {
    auto* pointer = LoadMemory(builder_.getPtrTy(),
                               ByteAddress(object, NativeMemoryLayout::kObjectNativePayload),
                               MemoryRegion::HeapHeader);
    MarkInvariant(*pointer);
    data = pointer;
  }
  auto* address = builder_.CreateGEP(builder_.getInt8Ty(), data, offset);
  auto* type = builder_.getIntNTy(static_cast<unsigned>(width * kBitsPerByte));
  if (!writing) {
    auto* loaded = LoadMemory(type, address, MemoryRegion::Elements);
    // ByteData 支持任意偏移；与 ByteArray 的访问共享同一别名域。
    loaded->setAlignment(llvm::Align(1));
    auto* bits = SwapByteOrder(builder_, loaded, swap);
    auto* value = DecodeByteNumber(builder_, bits, number);
    const SourceType result_type{
        .kind = number == ByteNumber::Float ? Kind::Double : Kind::Int,
        .name = number == ByteNumber::Float ? frontend::kDoubleTypeName : frontend::kIntTypeName,
    };
    Store(instruction.dst, value, result_type);
    return;
  }
  auto* value = Payload(instruction.lhs + 2);
  llvm::Value* bits = nullptr;
  if (number == ByteNumber::Float) {
    bits = builder_.CreateBitCast(value, type);
  } else {
    bits = builder_.CreateTruncOrBitCast(value, type);
    if (width < sizeof(std::int64_t)) {
      auto* restored = number == ByteNumber::Signed
                           ? builder_.CreateSExt(bits, builder_.getInt64Ty())
                           : builder_.CreateZExt(bits, builder_.getInt64Ty());
      Check(builder_.CreateICmpEQ(value, restored), ExecutionStatus::InvalidNumericConversion);
    }
  }
  auto* stored = StoreMemory(SwapByteOrder(builder_, bits, swap), address, MemoryRegion::Elements);
  stored->setAlignment(llvm::Align(1));
  Store(instruction.dst, builder_.getFalse(),
        {.kind = Kind::Null, .name = frontend::kNullTypeName});
}

}  // namespace vela::compiler::native
