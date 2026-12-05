#include "compiler/ir/ir.h"
#include "compiler/native/function_emitter.h"

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Alignment.h>
#include <cstdint>

#include "base/builtin.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "runtime/native/native_memory_layout.h"

namespace vela::compiler::native {

void FunctionEmitter::EmitIntegerArraySearch(const ir::Instruction& instruction, Builtin builtin) {
  using runtime::NativeMemoryLayout;
  auto* array = CheckedReference(instruction.lhs);
  auto* key = Payload(instruction.lhs + 1);
  auto* length = builder_.CreateZExt(
      LoadMemory(builder_.getInt32Ty(), ByteAddress(array, NativeMemoryLayout::kObjectLength),
                 MemoryRegion::HeapHeader),
      builder_.getInt64Ty());
  auto* from = Payload(instruction.lhs + 2);
  auto* start = from;
  const auto includes = builtin == Builtin::ArrayIncludes;
  auto* limit = length;
  if (includes) {
    auto* relative = builder_.CreateSelect(builder_.CreateICmpSLT(from, builder_.getInt64(0)),
                                           builder_.CreateAdd(from, length), from);
    start = builder_.CreateSelect(builder_.CreateICmpSLT(relative, builder_.getInt64(0)),
                                  builder_.getInt64(0), relative);
  } else {
    auto* end = Payload(instruction.lhs + 3);
    limit = builder_.CreateSelect(builder_.CreateICmpULT(end, length), end, length);
  }
  auto* data = LoadMemory(builder_.getPtrTy(), ByteAddress(array, NativeMemoryLayout::kArrayData),
                          MemoryRegion::HeapHeader);
  auto& context = module_.getContext();
  auto* word = builder_.getInt64Ty();
  constexpr unsigned kLanes = 4;
  auto* vector_type = llvm::FixedVectorType::get(word, kLanes);
  auto* needle = builder_.CreateVectorSplat(kLanes, key);
  auto* entry = builder_.GetInsertBlock();
  auto* header = llvm::BasicBlock::Create(context, "array.search", body_);
  auto* vector = llvm::BasicBlock::Create(context, "array.search.block", body_);
  auto* block_hit = llvm::BasicBlock::Create(context, "array.search.block.hit", body_);
  auto* tail = llvm::BasicBlock::Create(context, "array.search.tail", body_);
  auto* scalar = llvm::BasicBlock::Create(context, "array.search.element", body_);
  auto* advance = llvm::BasicBlock::Create(context, "array.search.next", body_);
  auto* done = llvm::BasicBlock::Create(context, "array.searched", body_);
  builder_.CreateBr(header);

  builder_.SetInsertPoint(header);
  auto* index = builder_.CreatePHI(word, 2);
  index->addIncoming(start, entry);
  auto* next_block = builder_.CreateNUWAdd(index, builder_.getInt64(kLanes));
  builder_.CreateCondBr(builder_.CreateICmpULE(next_block, limit), vector, tail);
  builder_.SetInsertPoint(vector);
  auto* address = builder_.CreateInBoundsGEP(word, data, index);
  // 缓冲区只保证 int64 对齐；完整块的长度守卫保证向量读取在逻辑数组内。
  auto* values = LoadMemory(vector_type, address, MemoryRegion::Elements);
  values->setAlignment(llvm::Align(alignof(std::int64_t)));
  auto* matches = builder_.CreateICmpEQ(values, needle);
  builder_.CreateCondBr(builder_.CreateOrReduce(matches), block_hit, header);
  index->addIncoming(next_block, vector);

  builder_.SetInsertPoint(block_hit);
  llvm::Value* hit = index;
  if (!includes) {
    auto* first = builder_.CreateCountTrailingZeroElems(word, matches);
    hit = builder_.CreateNUWAdd(index, first);
  }
  builder_.CreateBr(done);
  builder_.SetInsertPoint(tail);
  auto* remainder = builder_.CreatePHI(word, 2);
  remainder->addIncoming(index, header);
  builder_.CreateCondBr(builder_.CreateICmpULT(remainder, limit), scalar, done);
  builder_.SetInsertPoint(scalar);
  auto* element =
      LoadMemory(word, builder_.CreateInBoundsGEP(word, data, remainder), MemoryRegion::Elements);
  builder_.CreateCondBr(builder_.CreateICmpEQ(element, key), done, advance);
  builder_.SetInsertPoint(advance);
  auto* next = builder_.CreateNUWAdd(remainder, builder_.getInt64(1));
  builder_.CreateBr(tail);
  remainder->addIncoming(next, advance);

  builder_.SetInsertPoint(done);
  if (includes) {
    auto* found = builder_.CreatePHI(builder_.getInt1Ty(), 3);
    found->addIncoming(builder_.getFalse(), tail);
    found->addIncoming(builder_.getTrue(), block_hit);
    found->addIncoming(builder_.getTrue(), scalar);
    Store(instruction.dst, found, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
  } else {
    auto* found = builder_.CreatePHI(word, 3);
    found->addIncoming(llvm::ConstantInt::getSigned(word, -1), tail);
    found->addIncoming(hit, block_hit);
    found->addIncoming(remainder, scalar);
    Store(instruction.dst, found, {.kind = Kind::Int, .name = frontend::kIntTypeName});
  }
}

void FunctionEmitter::EmitArrayIncludes(const ir::Instruction& instruction) {
  const auto& element = source_.value_types[instruction.lhs + 1];
  if (element.kind == Kind::Int && !element.nullable) {
    EmitIntegerArraySearch(instruction, Builtin::ArrayIncludes);
    return;
  }
  using runtime::NativeMemoryLayout;
  auto* array = CheckedReference(instruction.lhs);
  // IR 证明 receiver 的元素契约与查询值完全相同；只读取其已有物理表示。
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
