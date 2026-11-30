#include "compiler/native/function_emitter.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Alignment.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ModRef.h>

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
         opcode == Opcode::UpperPrivateAscii;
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
  const auto& text = program_.strings[instruction.index];
  const auto affix = static_cast<runtime::NativeAsciiAffix>(instruction.immediate);
  auto* bytes = ByteAddress(output, offsetof(NativeAsciiString, bytes));
  auto* digits =
      affix == runtime::NativeAsciiAffix::Prefix ? ByteAddress(bytes, text.size()) : bytes;
  auto format =
      module_.getOrInsertFunction(runtime::kNativeAsciiFormatIntegerSymbol, builder_.getInt32Ty(),
                                  builder_.getPtrTy(), builder_.getInt64Ty());
  auto& formatter = *llvm::cast<llvm::Function>(format.getCallee());
  formatter.setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Mod));
  formatter.addFnAttr(llvm::Attribute::NoUnwind);
  auto* length = builder_.CreateCall(format, {digits, Payload(instruction.lhs)});
  auto* target = affix == runtime::NativeAsciiAffix::Prefix
                     ? bytes
                     : builder_.CreateInBoundsGEP(builder_.getInt8Ty(), bytes, length);
  builder_.CreateMemCpy(target, llvm::Align(1), builder_.CreateGlobalString(text), llvm::Align(1),
                        text.size());
  auto* total = builder_.CreateAdd(length, builder_.getInt32(static_cast<unsigned>(text.size())));
  builder_.CreateStore(total, ByteAddress(output, offsetof(NativeAsciiString, length)));
}

void FunctionEmitter::EmitPrivateAscii(const ir::Instruction& instruction) {
  auto* pointer = builder_.getPtrTy();
  if (HasPrivateAsciiStorage(instruction)) {
    auto* target = AllocateAuxiliary(sizeof(NativeAsciiString));
    if (instruction.opcode == Opcode::FormatPrivateAscii) {
      EmitPrivateAsciiFormat(instruction, target);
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
