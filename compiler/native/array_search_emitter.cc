#include "compiler/ir/ir.h"
#include "compiler/native/function_emitter.h"

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/Instructions.h>

#include "compiler/frontend/typing/type_names.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_memory_layout.h"

namespace vela::compiler::native {

void FunctionEmitter::EmitArrayIncludes(const ir::Instruction& instruction) {
  using runtime::NativeMemoryLayout;
  auto* array = CheckedReference(instruction.lhs);
  // IR 证明 receiver 的元素契约与查询值完全相同；只读取其已有物理表示。
  const auto& element = source_.value_types[instruction.lhs + 1];
  auto* searched = Load(instruction.lhs + 1);
  auto* length = builder_.CreateZExt(
      LoadMemory(builder_.getInt32Ty(), ByteAddress(array, NativeMemoryLayout::kObjectLength),
                 MemoryRegion::HeapHeader),
      builder_.getInt64Ty());
  auto* from = Payload(instruction.lhs + 2);
  auto* relative = builder_.CreateSelect(builder_.CreateICmpSLT(from, builder_.getInt64(0)),
                                         builder_.CreateAdd(from, length), from);
  auto* upper = builder_.CreateSelect(builder_.CreateICmpUGT(relative, length), length, relative);
  auto* start = builder_.CreateSelect(builder_.CreateICmpSLT(relative, builder_.getInt64(0)),
                                      builder_.getInt64(0), upper);
  auto* data = LoadMemory(builder_.getPtrTy(), ByteAddress(array, NativeMemoryLayout::kArrayData),
                          MemoryRegion::HeapHeader);
  auto* storage = ElementStorage(element);
  auto& context = module_.getContext();
  auto* entry = builder_.GetInsertBlock();
  auto* header = llvm::BasicBlock::Create(context, "array.search", body_);
  auto* compare = llvm::BasicBlock::Create(context, "array.compare", body_);
  auto* advance = llvm::BasicBlock::Create(context, "array.advance", body_);
  auto* done = llvm::BasicBlock::Create(context, "array.searched", body_);
  builder_.CreateBr(header);
  builder_.SetInsertPoint(header);
  auto* index = builder_.CreatePHI(builder_.getInt64Ty(), 2);
  index->addIncoming(start, entry);
  builder_.CreateCondBr(builder_.CreateICmpULT(index, length), compare, done);
  builder_.SetInsertPoint(compare);
  llvm::Value* value = nullptr;
  if (element.value_layout != nullptr && element.value_layout->slots.empty() && !element.nullable) {
    value = llvm::Constant::getNullValue(ValueType(context, element));
  } else {
    auto* address = builder_.CreateInBoundsGEP(storage, data, index);
    value = storage == NativeRecordType(context)
                ? ReadHeapValue(address, element)
                : LoadMemory(storage, address, MemoryRegion::Elements);
    if (storage == builder_.getInt8Ty() && element.kind == Kind::Bool) {
      value = builder_.CreateTrunc(value, builder_.getInt1Ty());
    }
  }
  auto* equal = CompareInlineValues(value, searched, element, ValueEquality::SameValueZero);
  auto* checked = builder_.GetInsertBlock();
  builder_.CreateCondBr(equal, done, advance);
  builder_.SetInsertPoint(advance);
  auto* next = builder_.CreateNUWAdd(index, builder_.getInt64(1));
  builder_.CreateBr(header);
  index->addIncoming(next, advance);
  builder_.SetInsertPoint(done);
  auto* found = builder_.CreatePHI(builder_.getInt1Ty(), 2);
  found->addIncoming(builder_.getFalse(), header);
  found->addIncoming(builder_.getTrue(), checked);
  Store(instruction.dst, found, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
}

}  // namespace vela::compiler::native
