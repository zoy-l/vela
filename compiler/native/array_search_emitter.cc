#include "compiler/ir/ir.h"
#include "compiler/native/function_emitter.h"

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/Support/Alignment.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "base/builtin.h"
#include "base/execution_limits.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/native/array_capacity_analysis.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "runtime/heap/array_storage.h"
#include "runtime/native/native_memory_layout.h"

namespace vela::compiler::native {

void FunctionEmitter::EmitGuardedArrayScan(const ir::Instruction& instruction, Builtin builtin) {
  using runtime::NativeMemoryLayout;
  auto* array = CheckedReference(instruction.lhs);
  auto* mutation = ReadArrayStorage(array, instruction.lhs, ArrayStorageField::Mutation);
  auto* stable = builder_.CreateICmpEQ(mutation, Payload(instruction.lhs + 1));
  auto* depth = builder_.CreateAdd(entry_depth_, builder_.getInt64(1));
  auto* ready = builder_.CreateAnd(stable, HasStackBudget(depth, kMaximumNativeStackBytes));
  ready = builder_.CreateAnd(ready,
                             builder_.CreateICmpEQ(LoadSafepointRequests(), builder_.getInt8(0)));
  if (builtin == Builtin::ArrayPredicateCanInline) {
    Store(instruction.dst, ready, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
    return;
  }
  auto* word = builder_.getInt64Ty();
  auto* length = builder_.CreateZExt(LoadArrayStorageField(array, ArrayStorageField::Length), word);
  auto* initial = Payload(instruction.lhs + 2);
  auto* first = Payload(instruction.lhs + 3);
  ready = builder_.CreateAnd(ready, builder_.CreateICmpULT(first, length));
  // 每项非负且不超过 31 位；限制初值即可证明所有前缀不会溢出。失败前不能写捕获单元。
  ready = builder_.CreateAnd(ready, CanSumNonnegative31Array(array, builder_, initial));
  auto& context = module_.getContext();
  auto* entry = builder_.GetInsertBlock();
  auto* start = llvm::BasicBlock::Create(context, "array.sum.start", body_);
  auto* done = llvm::BasicBlock::Create(context, "array.sum.done", body_);
  builder_.CreateCondBr(ready, start, done);
  builder_.SetInsertPoint(start);
  auto* limit = builder_.CreateBinaryIntrinsic(
      llvm::Intrinsic::umin, length,
      builder_.CreateAdd(first, builder_.getInt64(kNativeMaximumUnpolledIterations)));
  auto* sum = EmitNonnegativeArraySum(array, {.initial = initial, .first = first, .limit = limit});
  auto* summed = builder_.GetInsertBlock();
  builder_.CreateBr(done);
  builder_.SetInsertPoint(done);
  auto* value = builder_.CreatePHI(word, 2);
  value->addIncoming(builder_.getInt64(0), entry);
  value->addIncoming(sum, summed);
  const auto& type = source_.value_types[instruction.dst];
  Store(instruction.dst, MakeOptional(builder_, ready, value, type), type);
}

llvm::Value* FunctionEmitter::EmitNonnegativeArraySum(llvm::Value* array,
                                                      const ArraySumRange& range) {
  using runtime::NativeMemoryLayout;
  auto& context = module_.getContext();
  auto* start = builder_.GetInsertBlock();
  auto* loop = llvm::BasicBlock::Create(context, "array.sum.values", body_);
  auto* done = llvm::BasicBlock::Create(context, "array.sum.complete", body_);
  auto* word = builder_.getInt64Ty();
  auto* data = LoadMemory(builder_.getPtrTy(), ByteAddress(array, NativeMemoryLayout::kArrayData),
                          MemoryRegion::HeapHeader);
  builder_.CreateBr(loop);
  builder_.SetInsertPoint(loop);
  auto* index = builder_.CreatePHI(word, 2);
  auto* total = builder_.CreatePHI(word, 2);
  index->addIncoming(range.first, start);
  total->addIncoming(range.initial, start);
  auto* item =
      LoadMemory(word, builder_.CreateInBoundsGEP(word, data, index), MemoryRegion::Elements);
  auto* sum = builder_.CreateNUWAdd(total, item);
  auto* next = builder_.CreateNUWAdd(index, builder_.getInt64(1));
  index->addIncoming(next, loop);
  total->addIncoming(sum, loop);
  builder_.CreateCondBr(builder_.CreateICmpULT(next, range.limit), loop, done);
  builder_.SetInsertPoint(done);
  return sum;
}

FunctionEmitter::ArrayLoopChunk FunctionEmitter::BeginArrayLoopChunk(ir::RegisterId counter,
                                                                     ir::RegisterId limit,
                                                                     llvm::BasicBlock* header) {
  auto& context = module_.getContext();
  auto* index = Payload(counter);
  auto* bound = Payload(limit);
  auto* candidate = llvm::BasicBlock::Create(context, "array.chunk.check", body_);
  auto* more = builder_.CreateICmpSLT(index, bound);
  auto* no_requests = builder_.CreateICmpEQ(LoadSafepointRequests(), builder_.getInt8(0));
  builder_.CreateCondBr(builder_.CreateAnd(more, no_requests), candidate, header);
  builder_.SetInsertPoint(candidate);
  auto* end = builder_.CreateBinaryIntrinsic(
      llvm::Intrinsic::umin, bound,
      builder_.CreateAdd(index, builder_.getInt64(kNativeMaximumUnpolledIterations)));
  return {.first = index, .end = end};
}

void FunctionEmitter::CommitArrayLoopChunk(ir::RegisterId counter,
                                           llvm::Value* end,
                                           std::size_t backedge) {
  Store(counter, end, source_.value_types[counter]);
  // 提交后的回边仍处理控制请求；失败的范围检查交由原循环逐元素执行。
  builder_.CreateBr(blocks_.at(backedge));
}

void FunctionEmitter::EmitIntegerArraySum(const IntegerArraySum& sum, llvm::BasicBlock* header) {
  auto* initial = Payload(sum.accumulator);
  const auto chunk = BeginArrayLoopChunk(sum.counter, sum.bound, header);
  auto* array = Reference(sum.array);
  auto* length = LoadArrayStorageField(array, ArrayStorageField::Length);
  auto* ready = llvm::BasicBlock::Create(module_.getContext(), "array.sum.ready", body_);
  auto* end = chunk.end;
  auto* in_bounds = builder_.CreateICmpULE(end, builder_.CreateZExt(length, builder_.getInt64Ty()));
  auto* safe_sum = CanSumNonnegative31Array(array, builder_, initial);
  builder_.CreateCondBr(builder_.CreateAnd(in_bounds, safe_sum), ready, header);
  builder_.SetInsertPoint(ready);
  auto* total =
      EmitNonnegativeArraySum(array, {.initial = initial, .first = chunk.first, .limit = end});
  Store(sum.accumulator, total, source_.value_types[sum.accumulator]);
  CommitArrayLoopChunk(sum.counter, end, sum.backedge);
}

void FunctionEmitter::EmitWeightedArraySum(const WeightedArraySum& sum, llvm::BasicBlock* header) {
  constexpr unsigned kLanes = 8;
  constexpr auto kMaximumItems = kNativeMaximumUnpolledIterations / 2;
  constexpr unsigned kFieldBits = std::numeric_limits<std::uint32_t>::digits;
  constexpr auto kSignBit = std::numeric_limits<std::int64_t>::digits;
  auto& context = module_.getContext();
  auto* word = builder_.getInt64Ty();
  auto* words = llvm::FixedVectorType::get(word, kLanes);
  auto* array = Reference(sum.array);
  auto* length = builder_.CreateZExt(LoadArrayStorageField(array, ArrayStorageField::Length), word);
  auto* first = Payload(sum.counter);
  auto* initial = Payload(sum.accumulator);
  auto* remaining = builder_.CreateSub(length, first);
  llvm::Value* count = builder_.CreateBinaryIntrinsic(llvm::Intrinsic::umin, remaining,
                                                      builder_.getInt64(kMaximumItems));
  count = builder_.CreateAnd(count, builder_.getInt64(~std::uint64_t{kLanes - 1}));
  auto* end = builder_.CreateAdd(first, count);
  // 每个字段先证明在 int32 域内，两字段之和的绝对值至多 2^32。总权重上界
  // 乘以该幅值必须落在初值到较近端点的距离内；这也覆盖先溢出再抵消的前缀。
  auto* magnitude = builder_.CreateXor(initial, builder_.CreateAShr(initial, kSignBit));
  auto* room =
      builder_.CreateSub(builder_.getInt64(std::numeric_limits<std::int64_t>::max()), magnitude);
  auto* fits =
      builder_.CreateICmpULE(builder_.CreateMul(end, count), builder_.CreateLShr(room, kFieldBits));
  auto* ready = builder_.CreateAnd(builder_.CreateICmpULT(first, length),
                                   builder_.CreateICmpNE(count, builder_.getInt64(0)));
  ready = builder_.CreateAnd(ready,
                             builder_.CreateICmpEQ(LoadSafepointRequests(), builder_.getInt8(0)));
  auto* start = llvm::BasicBlock::Create(context, "array.weighted.start", body_);
  auto* loop = llvm::BasicBlock::Create(context, "array.weighted.values", body_);
  auto* done = llvm::BasicBlock::Create(context, "array.weighted.done", body_);
  builder_.CreateCondBr(builder_.CreateAnd(ready, fits), start, header);

  builder_.SetInsertPoint(start);
  auto* data = LoadArrayStorageField(array, ArrayStorageField::Data);
  auto* offsets = builder_.CreateStepVector(words);
  auto* base = builder_.CreateVectorSplat(kLanes, builder_.CreateAdd(first, builder_.getInt64(1)));
  auto* weights = builder_.CreateAdd(base, offsets);
  builder_.CreateBr(loop);
  builder_.SetInsertPoint(loop);
  auto* index = builder_.CreatePHI(word, 2);
  auto* weight = builder_.CreatePHI(words, 2);
  auto* total = builder_.CreatePHI(words, 2);
  index->addIncoming(first, start);
  weight->addIncoming(weights, start);
  total->addIncoming(llvm::Constant::getNullValue(words), start);
  const auto load = [&](llvm::Type* storage, llvm::Type* elements) {
    auto* address = builder_.CreateInBoundsGEP(storage, data, index);
    auto* values = LoadMemory(elements, address, MemoryRegion::Elements);
    values->setAlignment(llvm::Align(alignof(std::int64_t)));
    return values;
  };
  llvm::Value* valid = nullptr;
  llvm::Value* values = nullptr;
  if (sum.scale) {
    auto* scalar = builder_.getDoubleTy();
    auto* doubles = llvm::FixedVectorType::get(scalar, kLanes);
    auto* scale = llvm::ConstantFP::get(doubles, *sum.scale);
    auto* scaled = builder_.CreateFMul(load(scalar, doubles), scale);
    constexpr double kLimit = std::uint64_t{1} << (kFieldBits - 1U);
    auto* inside =
        builder_.CreateAnd(builder_.CreateFCmpOGE(scaled, llvm::ConstantFP::get(doubles, -kLimit)),
                           builder_.CreateFCmpOLT(scaled, llvm::ConstantFP::get(doubles, kLimit)));
    valid = builder_.CreateAndReduce(inside);
    // 先屏蔽 NaN 和越界 lane；不能让 fptosi 的 poison 参与归约。
    auto* safe = builder_.CreateSelect(inside, scaled, llvm::Constant::getNullValue(doubles));
    auto* narrow =
        builder_.CreateFPToSI(safe, llvm::FixedVectorType::get(builder_.getInt32Ty(), kLanes));
    values = builder_.CreateSExt(narrow, words);
  } else {
    auto* pairs = load(llvm::ArrayType::get(word, 2), llvm::FixedVectorType::get(word, 2 * kLanes));
    std::array<int, kLanes> even{};
    std::array<int, kLanes> odd{};
    for (unsigned lane = 0; lane < kLanes; ++lane) {
      even[lane] = static_cast<int>(2 * lane);
      odd[lane] = even[lane] + 1;
    }
    auto* left = builder_.CreateShuffleVector(pairs, even);
    auto* right = builder_.CreateShuffleVector(pairs, odd);
    auto* bias = llvm::ConstantInt::get(words, std::uint64_t{1} << (kFieldBits - 1U));
    auto* bits = builder_.CreateOr(builder_.CreateAdd(left, bias), builder_.CreateAdd(right, bias));
    auto* limit = llvm::ConstantInt::get(words, std::uint64_t{1} << kFieldBits);
    valid = builder_.CreateAndReduce(builder_.CreateICmpULT(bits, limit));
    values = builder_.CreateAdd(left, right);
  }
  auto* updated = builder_.CreateAdd(total, builder_.CreateMul(weight, values));
  auto* next = builder_.CreateAdd(index, builder_.getInt64(kLanes));
  index->addIncoming(next, loop);
  weight->addIncoming(builder_.CreateAdd(weight, llvm::ConstantInt::get(words, kLanes)), loop);
  total->addIncoming(updated, loop);
  builder_.CreateCondBr(builder_.CreateAnd(valid, builder_.CreateICmpNE(next, end)), loop, done);
  builder_.SetInsertPoint(done);
  // 只提交连续成功块。第一个未证明的块从首项开始执行原受查循环，保留错误顺序。
  auto* accepted = builder_.CreateSelect(valid, updated, total);
  auto* result = builder_.CreateAdd(initial, builder_.CreateAddReduce(accepted));
  Store(sum.accumulator, result, source_.value_types[sum.accumulator]);
  Store(sum.counter, builder_.CreateSelect(valid, next, index), source_.value_types[sum.counter]);
  builder_.CreateCondBr(valid, blocks_.at(sum.backedge), header);
}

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
  constexpr unsigned kLanes = 8;
  auto* vector_type = llvm::FixedVectorType::get(word, kLanes);
  auto* needle = builder_.CreateVectorSplat(kLanes, key);
  auto* entry = builder_.GetInsertBlock();
  auto* scan = llvm::BasicBlock::Create(context, "array.search.range", body_);
  auto* header = llvm::BasicBlock::Create(context, "array.search", body_);
  auto* vector = llvm::BasicBlock::Create(context, "array.search.block", body_);
  auto* block_hit = llvm::BasicBlock::Create(context, "array.search.block.hit", body_);
  auto* tail = llvm::BasicBlock::Create(context, "array.search.tail", body_);
  auto* scalar = llvm::BasicBlock::Create(context, "array.search.element", body_);
  auto* advance = llvm::BasicBlock::Create(context, "array.search.next", body_);
  auto* done = llvm::BasicBlock::Create(context, "array.searched", body_);
  // 已证明所有元素都是非负 31 位整数时，域外的查询值必然缺失。
  auto* outside =
      builder_.CreateICmpUGT(key, builder_.getInt64(runtime::internal::kNonnegative31Mask));
  builder_.CreateCondBr(builder_.CreateAnd(outside, HasNonnegative31ArrayRange(builder_, array)),
                        done, scan);
  builder_.SetInsertPoint(scan);
  llvm::BasicBlock* first_element = nullptr;
  if (includes) {
    first_element = llvm::BasicBlock::Create(context, "array.search.first", body_);
    builder_.CreateCondBr(builder_.CreateICmpULT(start, limit), first_element, done);
    builder_.SetInsertPoint(first_element);
    auto* address = builder_.CreateInBoundsGEP(word, data, start);
    auto* initial = LoadMemory(word, address, MemoryRegion::Elements);
    // 短路命中无需构造向量掩码。长扫描仍从原起点读取完整块。
    builder_.CreateCondBr(builder_.CreateICmpEQ(initial, key), done, header);
  } else {
    builder_.CreateBr(header);
  }

  builder_.SetInsertPoint(header);
  auto* index = builder_.CreatePHI(word, 2);
  index->addIncoming(start, first_element != nullptr ? first_element : scan);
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
    // 比较结果每个元素占一位；在非零掩码上定位首个命中，避免向量最小值归约。
    auto* mask = builder_.CreateBitCast(matches, builder_.getIntNTy(kLanes));
    const auto count =
        module_.getDataLayout().isLittleEndian() ? llvm::Intrinsic::cttz : llvm::Intrinsic::ctlz;
    auto* first = builder_.CreateBinaryIntrinsic(count, mask, builder_.getTrue());
    hit = builder_.CreateNUWAdd(index, builder_.CreateZExt(first, word));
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
    auto* found = builder_.CreatePHI(builder_.getInt1Ty(), llvm::pred_size(done));
    found->addIncoming(builder_.getFalse(), entry);
    found->addIncoming(builder_.getFalse(), scan);
    found->addIncoming(builder_.getTrue(), first_element);
    found->addIncoming(builder_.getFalse(), tail);
    found->addIncoming(builder_.getTrue(), block_hit);
    found->addIncoming(builder_.getTrue(), scalar);
    Store(instruction.dst, found, {.kind = Kind::Bool, .name = frontend::kBoolTypeName});
  } else {
    auto* found = builder_.CreatePHI(word, 4);
    found->addIncoming(llvm::ConstantInt::getSigned(word, -1), entry);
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
