#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "base/declaration.h"
#include "compiler/ir/ir.h"

namespace llvm {
class LLVMContext;
class MDNode;
class Instruction;
class LoadInst;
class Value;
}  // namespace llvm

namespace vela::compiler::native {

// 原生存储的互斥区域；拆分字段的载荷与标签使用不同父域。
enum class MemoryRegion : std::uint8_t {
  HeapHeader,
  ClassLayout,
  FieldCache,
  InstanceHeader,
  FieldStates,
  Values,
  Elements,
  GlobalCache,
  Roots,
  GcState,
  FieldPayloads,
  FieldKinds,
  Execution,
  StackRoots,
  ReflectionCache,
  ArrayIntegerRange,
  CallableCaptures,
  CaptureCellPayloads,
  Count,
};

llvm::MDNode* NativeMemoryTag(llvm::LLVMContext& context,
                              MemoryRegion region,
                              DeclarationId field = {});
[[nodiscard]] bool HasStorageTag(const llvm::Instruction& instruction, MemoryRegion region);
[[nodiscard]] const llvm::Value* ArrayLengthOwner(const llvm::LoadInst& length);
[[nodiscard]] bool IsFloatingFieldStore(const llvm::Instruction& instruction);
DeclarationId ClosedFieldDeclaration(const ir::Program& program,
                                     std::string_view type,
                                     ir::FieldId slot);

constexpr std::string_view MemoryRegionName(MemoryRegion region) {
  constexpr std::array kNames{
      "heap header",       "class layout",
      "field cache",       "instance header",
      "field states",      "managed values",
      "array elements",    "global cache",
      "shadow roots",      "GC state",
      "field payloads",    "field kinds",
      "execution state",   "stack root links",
      "reflection cache",  "array integer range",
      "callable captures", "capture cell payloads",
  };
  static_assert(kNames.size() == static_cast<std::size_t>(MemoryRegion::Count));
  return kNames.at(static_cast<std::size_t>(region));
}

}  // namespace vela::compiler::native
