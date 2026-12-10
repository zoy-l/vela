#include "compiler/native/function_emitter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ModRef.h>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"
#include "compiler/native/native_values.h"
#include "runtime/heap/heap.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_ascii_string.h"

namespace vela::compiler::native {
namespace {

using runtime::NativeAsciiString;

bool HasPrivateAsciiStorage(const ir::Instruction& instruction) {
  const auto opcode = instruction.opcode;
  return opcode == Opcode::FormatPrivateAscii || opcode == Opcode::LowerPrivateAscii ||
         opcode == Opcode::UpperPrivateAscii || opcode == Opcode::AppendPrivateAscii;
}

}  // namespace

std::size_t FunctionEmitter::PlanPrivateAsciiStorage() const {
  constexpr auto alignment = runtime::kNativeFrameAlignment;
  constexpr auto bytes = ((sizeof(NativeAsciiString) + alignment - 1) / alignment) * alignment;
  const auto count = std::ranges::count_if(source_.instructions, HasPrivateAsciiStorage);
  return static_cast<std::size_t>(count) * bytes;
}

llvm::Value* FunctionEmitter::PrivateAsciiAddress(ir::RegisterId reg) {
  return builder_.CreateIntToPtr(Payload(reg), builder_.getPtrTy());
}

void FunctionEmitter::EmitPrivateAsciiFormat(const ir::Instruction& instruction,
                                             llvm::Value* output) {
  const auto affix = static_cast<runtime::NativeAsciiAffix>(instruction.immediate);
  const auto text = affix == runtime::NativeAsciiAffix::None
                        ? std::string_view{}
                        : std::string_view(program_.strings[instruction.index]);
  const auto prefix =
      affix == runtime::NativeAsciiAffix::Prefix || affix == runtime::NativeAsciiAffix::Both
          ? text
          : std::string_view{};
  auto suffix = affix == runtime::NativeAsciiAffix::Suffix ? text : std::string_view{};
  if (affix == runtime::NativeAsciiAffix::Both) {
    suffix = program_.strings[instruction.rhs];
  }
  auto* bytes = ByteAddress(output, offsetof(NativeAsciiString, bytes));
  auto* digits = ByteAddress(bytes, prefix.size());
  auto format =
      module_.getOrInsertFunction(runtime::kNativeAsciiFormatIntegerSymbol, builder_.getInt32Ty(),
                                  builder_.getPtrTy(), builder_.getInt64Ty());
  auto& formatter = *llvm::cast<llvm::Function>(format.getCallee());
  formatter.setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod));
  formatter.addFnAttr(llvm::Attribute::NoUnwind);
  auto* length = builder_.CreateCall(format, {digits, Payload(instruction.lhs)});
  if (!prefix.empty()) {
    builder_.CreateMemCpy(bytes, llvm::Align(1), builder_.CreateGlobalString(prefix),
                          llvm::Align(1), prefix.size());
  }
  if (!suffix.empty()) {
    auto* end = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), digits, length);
    builder_.CreateMemCpy(end, llvm::Align(1), builder_.CreateGlobalString(suffix), llvm::Align(1),
                          suffix.size());
  }
  auto* total = builder_.CreateAdd(
      length, builder_.getInt32(static_cast<std::uint32_t>(prefix.size() + suffix.size())));
  builder_.CreateStore(total, ByteAddress(output, offsetof(NativeAsciiString, length)));
}

void FunctionEmitter::EmitPrivateAscii(const ir::Instruction& instruction) {
  auto* pointer = builder_.getPtrTy();
  if (HasPrivateAsciiStorage(instruction)) {
    auto* target = AllocateAuxiliary(sizeof(NativeAsciiString));
    if (instruction.opcode == Opcode::FormatPrivateAscii) {
      EmitPrivateAsciiFormat(instruction, target);
    } else if (instruction.opcode == Opcode::AppendPrivateAscii) {
      auto* source = PrivateAsciiAddress(instruction.lhs);
      auto* bytes = ByteAddress(source, offsetof(NativeAsciiString, bytes));
      auto* output = ByteAddress(target, offsetof(NativeAsciiString, bytes));
      auto* length = builder_.CreateLoad(builder_.getInt32Ty(),
                                         ByteAddress(source, offsetof(NativeAsciiString, length)));
      builder_.CreateMemCpy(output, llvm::Align(1), bytes, llvm::Align(1), length);
      const auto& suffix = program_.strings[instruction.index];
      auto* end = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), output, length);
      builder_.CreateMemCpy(end, llvm::Align(1), builder_.CreateGlobalString(suffix),
                            llvm::Align(1), suffix.size());
      auto* total =
          builder_.CreateAdd(length, builder_.getInt32(static_cast<std::uint32_t>(suffix.size())));
      builder_.CreateStore(total, ByteAddress(target, offsetof(NativeAsciiString, length)));
    } else {
      const auto conversion = instruction.opcode == Opcode::LowerPrivateAscii
                                  ? runtime::StringCase::Lower
                                  : runtime::StringCase::Upper;
      const auto convert =
          module_.getOrInsertFunction(runtime::kNativeAsciiConvertCaseSymbol, builder_.getVoidTy(),
                                      pointer, pointer, builder_.getInt8Ty());
      builder_.CreateCall(convert, {
                                       target,
                                       PrivateAsciiAddress(instruction.lhs),
                                       builder_.getInt8(static_cast<std::uint8_t>(conversion)),
                                   });
    }
    Store(instruction.dst, builder_.CreatePtrToInt(target, builder_.getInt64Ty()),
          {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }

  auto* left = PrivateAsciiAddress(instruction.lhs);
  if (instruction.opcode == Opcode::FindPrivateAsciiByte) {
    const auto find = module_.getOrInsertFunction(
        runtime::kNativeAsciiFindByteSymbol, builder_.getInt64Ty(), pointer, builder_.getInt8Ty());
    auto* index = builder_.CreateCall(
        find, {left, builder_.getInt8(static_cast<std::uint8_t>(instruction.index))});
    Store(instruction.dst, index, {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  if (instruction.opcode == Opcode::SlicePrivateAscii) {
    auto* first = Payload(instruction.lhs + 1);
    auto* last = Payload(instruction.lhs + 2);
    auto* size = builder_.CreateZExt(
        builder_.CreateLoad(builder_.getInt32Ty(),
                            ByteAddress(left, offsetof(NativeAsciiString, length))),
        builder_.getInt64Ty());
    Check(
        builder_.CreateAnd(builder_.CreateICmpULE(first, last), builder_.CreateICmpULE(last, size)),
        ExecutionStatus::IndexOutOfBounds);
    auto* bytes = ByteAddress(left, offsetof(NativeAsciiString, bytes));
    auto* begin = builder_.CreateInBoundsGEP(builder_.getInt8Ty(), bytes, first);
    auto* length = builder_.CreateTrunc(builder_.CreateNUWSub(last, first), builder_.getInt32Ty());
    const auto copy = module_.getOrInsertFunction(runtime::kNativeAsciiCopySymbol, pointer, pointer,
                                                  pointer, builder_.getInt32Ty());
    auto* result = builder_.CreateCall(copy, {body_->getArg(0), begin, length});
    Check(builder_.CreateIsNotNull(result), ExecutionStatus::OutOfMemory);
    Store(instruction.dst, result, {.kind = Kind::String, .name = frontend::kStringTypeName});
    return;
  }
  if (instruction.opcode == Opcode::ParsePrivateAscii) {
    if (!IsBoundaryPollRequired(instruction_index_)) {
      Poll();
    }
    CheckInlinedCallDepth();
    const auto builtin = static_cast<Builtin>(instruction.index);
    auto* radix = builtin == Builtin::IntParse || builtin == Builtin::IntTryParse
                      ? Pack(Encode(instruction.rhs), 0)
                      : llvm::ConstantPointerNull::get(builder_.getPtrTy());
    const auto parse =
        module_.getOrInsertFunction(runtime::kNativeAsciiParseSymbol, builder_.getInt8Ty(),
                                    builder_.getInt32Ty(), pointer, pointer, pointer);
    auto* status =
        builder_.CreateCall(parse, {builder_.getInt32(instruction.index), left, radix, result_});
    auto& context = module_.getContext();
    auto* failed = llvm::BasicBlock::Create(context, "parse.failed", body_);
    auto* returned = llvm::BasicBlock::Create(context, "parse.returned", body_);
    builder_.CreateCondBr(
        builder_.CreateICmpEQ(status,
                              builder_.getInt8(runtime::ToNativeStatus(ExecutionStatus::Returned))),
        returned, failed);
    builder_.SetInsertPoint(failed);
    PrepareObservableCall();
    const auto position = runtime::EncodeNativeTracePosition(
        {.function = static_cast<std::uint32_t>(instruction.immediate), .instruction = 0});
    Fail(EmitLeafFailure(builder_, {
                                       .status = status,
                                       .position = builder_.getInt64(position),
                                       .roots = llvm::ConstantPointerNull::get(pointer),
                                       .count = 0,
                                   }));
    builder_.SetInsertPoint(returned);
    Unpack(instruction.dst);
    return;
  }
  if (instruction.opcode == Opcode::PrivateAsciiLength) {
    auto* length = builder_.CreateLoad(builder_.getInt32Ty(),
                                       ByteAddress(left, offsetof(NativeAsciiString, length)));
    Store(instruction.dst, builder_.CreateZExt(length, builder_.getInt64Ty()),
          {.kind = Kind::Int, .name = frontend::kIntTypeName});
    return;
  }
  auto equal = module_.getOrInsertFunction(runtime::kNativeAsciiEqualSymbol, builder_.getInt8Ty(),
                                           pointer, pointer);
  auto& comparison = *llvm::cast<llvm::Function>(equal.getCallee());
  comparison.setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
  comparison.addFnAttr(llvm::Attribute::NoUnwind);
  auto* matched = builder_.CreateCall(equal, {left, PrivateAsciiAddress(instruction.rhs)});
  auto* result = instruction.opcode == Opcode::EqualPrivateAscii
                     ? builder_.CreateICmpNE(matched, builder_.getInt8(0))
                     : builder_.CreateICmpEQ(matched, builder_.getInt8(0));
  Store(instruction.dst, result, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
}

}  // namespace vela::compiler::native
