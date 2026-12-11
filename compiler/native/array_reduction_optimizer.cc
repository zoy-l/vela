#include "compiler/native/array_reduction_optimizer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/VectorUtils.h>
#include <llvm/IR/Analysis.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Support/Casting.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/DCE.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/LICM.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/LCSSA.h>
#include <llvm/Transforms/Utils/LoopSimplify.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
#include <llvm/Transforms/Vectorize/LoopVectorize.h>

#include "compiler/native/integer_loop_optimizer.h"
#include "compiler/native/loop_hints.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/native_values.h"
#include "compiler/native/strided_bounds.h"
#include "runtime/heap/array_storage.h"
#include "runtime/native/native_memory_layout.h"

namespace vela::compiler::native {
namespace {

constexpr std::uint64_t kTrialInstructions = 16;
constexpr std::uint32_t kTrialInterleaveCount = 4;
constexpr unsigned kInlineReductionValues = 16;

struct ReductionState final {
  llvm::Value* index = nullptr;
  llvm::Value* total = nullptr;
  llvm::Value* increment = nullptr;
  llvm::Value* sum = nullptr;
  llvm::Value* element = nullptr;
  llvm::Value* product = nullptr;
};

struct ArrayReduction final {
  llvm::Loop* loop = nullptr;
  llvm::PHINode* index = nullptr;
  llvm::PHINode* total = nullptr;
  llvm::BinaryOperator* increment = nullptr;
  CheckedUpdate sum{};
  std::optional<CheckedUpdate> product;
  llvm::GetElementPtrInst* address = nullptr;
  llvm::LoadInst* element = nullptr;
  llvm::IntrinsicInst* reversed = nullptr;
  llvm::BinaryOperator* byte_offset = nullptr;
  llvm::Value* array = nullptr;
  llvm::Value* bound = nullptr;
  llvm::LoadInst* length = nullptr;
  llvm::BasicBlock* normal_exit = nullptr;
  llvm::SmallVector<llvm::StoreInst*, 4> stores;
  llvm::SmallVector<std::pair<llvm::CondBrInst*, StridedBounds>, 2> guards;
  std::uint64_t limit = 0;

  [[nodiscard]] std::array<std::pair<llvm::Value*, llvm::Value*>, 6> ExitMapping(
      const ReductionState& replacement = {}) const {
    return std::to_array<std::pair<llvm::Value*, llvm::Value*>>({
        {index, replacement.index},
        {total, replacement.total},
        {increment, replacement.increment},
        {sum.value, replacement.sum},
        {element, replacement.element},
        {product ? product->value : nullptr, replacement.product},
    });
  }
};

using ArrayLengths = llvm::DenseMap<const llvm::Value*, llvm::SmallVector<llvm::LoadInst*, 2>>;

std::optional<ArrayReduction> MatchReductionPhis(ArrayReduction reduction) {
  auto& loop = *reduction.loop;
  std::size_t count = 0;
  for (auto& phi : loop.getHeader()->phis()) {
    ++count;
    if (!phi.getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits) ||
        phi.getNumIncomingValues() != 2) {
      return std::nullopt;
    }
    auto* incoming = phi.getIncomingValueForBlock(loop.getLoopLatch());
    if (auto* increment = llvm::dyn_cast<llvm::BinaryOperator>(incoming);
        increment != nullptr && increment->getOpcode() == llvm::Instruction::Add &&
        increment->getOperand(0) == &phi) {
      const auto* step = llvm::dyn_cast<llvm::ConstantInt>(increment->getOperand(1));
      if (step == nullptr || !step->isOne()) {
        return std::nullopt;
      }
      reduction.index = &phi;
      reduction.increment = increment;
      continue;
    }
    const auto update = MatchCheckedUpdate(incoming, loop, {llvm::Intrinsic::sadd_with_overflow});
    if (!update) {
      return std::nullopt;
    }
    reduction.total = &phi;
    reduction.sum = *update;
  }
  if (count != 2 || reduction.index == nullptr || reduction.total == nullptr) {
    return std::nullopt;
  }
  return reduction;
}

std::optional<ArrayReduction> MatchReductionExits(ArrayReduction reduction) {
  auto& loop = *reduction.loop;
  auto* latch = loop.getLoopLatch();
  auto* branch = llvm::dyn_cast<llvm::CondBrInst>(latch->getTerminator());
  auto* comparison =
      branch == nullptr ? nullptr : llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
  if (comparison == nullptr || !comparison->isEquality()) {
    return std::nullopt;
  }
  const auto continuing = branch->getSuccessor(0) == loop.getHeader() ? 0U : 1U;
  if (branch->getSuccessor(continuing) != loop.getHeader() ||
      loop.contains(branch->getSuccessor(1 - continuing)) ||
      (comparison->getPredicate() == llvm::CmpInst::ICMP_NE) != (continuing == 0)) {
    return std::nullopt;
  }
  auto* bound = comparison->getOperand(1);
  if (comparison->getOperand(0) != reduction.increment) {
    if (bound != reduction.increment) {
      return std::nullopt;
    }
    bound = comparison->getOperand(0);
  }
  if (!loop.isLoopInvariant(bound)) {
    return std::nullopt;
  }
  reduction.bound = bound;
  reduction.normal_exit = branch->getSuccessor(1 - continuing);
  if (reduction.sum.ready != latch) {
    return std::nullopt;
  }
  return reduction;
}

llvm::BinaryOperator* MatchByteOffset(llvm::Value* value, const llvm::PHINode& index) {
  auto* offset = llvm::dyn_cast<llvm::BinaryOperator>(value);
  const auto* factor =
      offset == nullptr ? nullptr : llvm::dyn_cast<llvm::ConstantInt>(offset->getOperand(1));
  if (offset == nullptr || offset->getOperand(0) != &index || factor == nullptr) {
    return nullptr;
  }
  const auto shifted = offset->getOpcode() == llvm::Instruction::Shl && factor->equalsInt(3);
  const auto multiplied =
      offset->getOpcode() == llvm::Instruction::Mul && factor->equalsInt(sizeof(std::int64_t));
  return shifted || multiplied ? offset : nullptr;
}

llvm::LoadInst* MatchReductionTerm(ArrayReduction& reduction) {
  const auto& loop = *reduction.loop;
  auto* left = reduction.sum.call->getArgOperand(0);
  auto* term = reduction.sum.call->getArgOperand(1);
  if (term == reduction.total) {
    std::swap(left, term);
  }
  if (left != reduction.total) {
    return nullptr;
  }
  const auto product = MatchCheckedUpdate(term, loop, {llvm::Intrinsic::smul_with_overflow});
  if (product) {
    if (product->branch->getParent() != loop.getHeader() ||
        product->ready != reduction.sum.branch->getParent()) {
      return nullptr;
    }
    auto* left_factor = product->call->getArgOperand(0);
    auto* right_factor = product->call->getArgOperand(1);
    if (right_factor == reduction.increment) {
      std::swap(left_factor, right_factor);
    }
    if (left_factor != reduction.increment) {
      return nullptr;
    }
    reduction.product = product;
    term = right_factor;
  }
  if (auto* reversed = llvm::dyn_cast<llvm::IntrinsicInst>(term);
      reversed != nullptr && reversed->getIntrinsicID() == llvm::Intrinsic::bswap) {
    reduction.reversed = reversed;
    term = reversed->getArgOperand(0);
  }
  return llvm::dyn_cast<llvm::LoadInst>(term);
}

std::optional<ArrayReduction> MatchNativeArrayStorage(ArrayReduction reduction,
                                                      const ArrayLengths& lengths,
                                                      llvm::DominatorTree& dominators) {
  auto& loop = *reduction.loop;
  auto* element = MatchReductionTerm(reduction);
  if (element == nullptr || !element->isSimple() ||
      !element->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits) ||
      !loop.contains(element)) {
    return std::nullopt;
  }
  if (element->getMetadata(llvm::LLVMContext::MD_tbaa) !=
      NativeMemoryTag(element->getContext(), MemoryRegion::Elements)) {
    return std::nullopt;
  }
  auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(element->getPointerOperand());
  if (address == nullptr || address->getNumIndices() != 1) {
    return std::nullopt;
  }
  const auto& layout = element->getModule()->getDataLayout();
  const auto stride = layout.getTypeAllocSize(address->getSourceElementType());
  auto* data = llvm::dyn_cast<llvm::LoadInst>(address->getPointerOperand());
  if (stride.isScalable() || data == nullptr || !data->isSimple() || !loop.isLoopInvariant(data)) {
    return std::nullopt;
  }
  if (stride.getFixedValue() == 1) {
    reduction.byte_offset = MatchByteOffset(address->getOperand(1), *reduction.index);
    if (reduction.byte_offset == nullptr) {
      return std::nullopt;
    }
  } else if (stride.getFixedValue() != sizeof(std::int64_t) ||
             address->getOperand(1) != reduction.index || reduction.reversed != nullptr) {
    return std::nullopt;
  }
  if (reduction.product && (reduction.byte_offset != nullptr || reduction.reversed != nullptr)) {
    return std::nullopt;
  }
  std::int64_t data_offset = 0;
  auto* data_owner =
      llvm::GetPointerBaseWithConstantOffset(data->getPointerOperand(), data_offset, layout);
  using runtime::NativeMemoryLayout;
  // Elements 的 int64 读取和同一对象的 data/uint32 length 共同证明完整读取范围；
  // 字节视图额外要求不可变长度，不能仅凭单次越界检查推断其余投机读取也有效。
  const auto expected_offset = reduction.byte_offset != nullptr
                                   ? NativeMemoryLayout::kObjectNativePayload
                                   : NativeMemoryLayout::kArrayData;
  if (std::cmp_not_equal(data_offset, expected_offset)) {
    return std::nullopt;
  }
  const auto found = lengths.find(data_owner);
  if (found == lengths.end()) {
    return std::nullopt;
  }
  for (auto* length : found->second) {
    if (loop.isLoopInvariant(length) &&
        (reduction.byte_offset == nullptr ||
         length->getMetadata(llvm::LLVMContext::MD_invariant_load) != nullptr) &&
        dominators.dominates(length, loop.getLoopPreheader()->getTerminator())) {
      reduction.length = length;
      break;
    }
  }
  if (reduction.length == nullptr) {
    return std::nullopt;
  }
  reduction.element = element;
  reduction.address = address;
  reduction.array = data_owner;
  return reduction;
}

bool CanCommitReductionStore(const llvm::StoreInst* store, const ArrayReduction& reduction) {
  const auto& loop = *reduction.loop;
  if (store == nullptr || !store->isSimple() || !loop.isLoopInvariant(store->getPointerOperand())) {
    return false;
  }
  const auto* value = store->getValueOperand();
  const auto* constant = llvm::dyn_cast<llvm::Constant>(value);
  const auto clear = constant != nullptr && constant->isNullValue() &&
                     store->getMetadata(kNativeRootClearMetadata) != nullptr &&
                     HasStorageTag(*store, MemoryRegion::Roots);
  const auto field =
      value == reduction.element && HasStorageTag(*store, MemoryRegion::FieldPayloads);
  const auto kind = constant != nullptr && HasStorageTag(*store, MemoryRegion::FieldKinds);
  const auto capture = HasStorageTag(*store, MemoryRegion::CaptureCellPayloads) &&
                       (constant != nullptr || value == reduction.sum.value);
  // 整数归约提交原来的末项或捕获累加值及其标签；失败的试算不写捕获槽，
  // 原受查循环重建已完成的写入前缀。成功片段没有用户调用、GC 或轮询。
  const auto state =
      loop.isLoopInvariant(value) && (HasStorageTag(*store, MemoryRegion::Execution) ||
                                      HasStorageTag(*store, MemoryRegion::Roots));
  return clear || field || kind || capture || state;
}

void CollectGuardInputs(llvm::Value* value,
                        const llvm::Loop& loop,
                        llvm::SmallPtrSetImpl<const llvm::Value*>& allowed) {
  if (loop.isLoopInvariant(value) || !allowed.insert(value).second) {
    return;
  }
  for (auto* operand : llvm::cast<llvm::Instruction>(value)->operand_values()) {
    CollectGuardInputs(operand, loop, allowed);
  }
}

std::optional<std::uint64_t> CollectReductionStores(
    ArrayReduction& reduction,
    const llvm::SmallPtrSetImpl<const llvm::Value*>& allowed) {
  std::uint64_t instructions = kTrialInstructions;
  for (auto* block : reduction.loop->blocks()) {
    instructions += block->size();
    for (auto& instruction : *block) {
      if (allowed.contains(&instruction)) {
        continue;
      }
      if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction);
          intrinsic != nullptr &&
          intrinsic->getIntrinsicID() == llvm::Intrinsic::experimental_noalias_scope_decl) {
        continue;
      }
      auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (!CanCommitReductionStore(store, reduction)) {
        return std::nullopt;
      }
      reduction.stores.push_back(store);
    }
  }
  return instructions;
}

std::optional<ArrayReduction> MatchPureReductionBody(ArrayReduction reduction,
                                                     llvm::AssumptionCache& assumptions,
                                                     llvm::DominatorTree& dominators) {
  auto& loop = *reduction.loop;
  llvm::SmallPtrSet<const llvm::Value*, kInlineReductionValues> allowed{
      reduction.address,
      loop.getLoopLatch()->getTerminator(),
      llvm::cast<llvm::CondBrInst>(loop.getLoopLatch()->getTerminator())->getCondition(),
  };
  const auto allow_update = [&](const CheckedUpdate& update) {
    allowed.insert(update.call);
    allowed.insert(update.overflow);
    allowed.insert(update.branch);
    allowed.insert(update.branch->getCondition());
  };
  allow_update(reduction.sum);
  if (reduction.product) {
    allow_update(*reduction.product);
  }
  const auto exit_values = reduction.ExitMapping();
  for (const auto& value : exit_values) {
    if (value.first != nullptr) {
      allowed.insert(value.first);
    }
  }
  if (reduction.reversed != nullptr) {
    allowed.insert(reduction.reversed);
  }
  if (reduction.byte_offset != nullptr) {
    allowed.insert(reduction.byte_offset);
  }
  for (auto* block : loop.blocks()) {
    auto* branch = llvm::dyn_cast<llvm::CondBrInst>(block->getTerminator());
    if (branch == nullptr || allowed.contains(branch)) {
      continue;
    }
    const auto proof =
        AnalyzeStridedBounds(*branch, *reduction.index, loop, assumptions, dominators);
    if (!proof) {
      return std::nullopt;
    }
    reduction.guards.emplace_back(branch, *proof);
    CollectGuardInputs(branch->getCondition(), loop, allowed);
    allowed.insert(branch);
  }
  const auto instructions = CollectReductionStores(reduction, allowed);
  if (!instructions) {
    return std::nullopt;
  }
  const auto mapped = [&](const llvm::Value* value) {
    return loop.isLoopInvariant(value) || std::ranges::any_of(exit_values, [&](const auto& entry) {
             return entry.first == value;
           });
  };
  if (!std::ranges::all_of(reduction.normal_exit->phis(), [&](const auto& phi) {
        return mapped(phi.getIncomingValueForBlock(loop.getLoopLatch()));
      })) {
    return std::nullopt;
  }
  // 普通求和的未知范围路径可能先扫描再执行原循环，两个阶段共用免轮询预算。
  reduction.limit = NativePollBudget(*instructions) / (reduction.product ? 1 : 2);
  if (reduction.limit == 0) {
    return std::nullopt;
  }
  return reduction;
}

std::optional<ArrayReduction> MatchReduction(llvm::Loop& loop,
                                             const ArrayLengths& lengths,
                                             llvm::DominatorTree& dominators,
                                             llvm::AssumptionCache& assumptions) {
  if (!loop.getSubLoops().empty() || loop.getLoopPreheader() == nullptr ||
      loop.getLoopLatch() == nullptr ||
      llvm::findOptionMDForLoop(&loop, kNativeArrayReductionFallbackMetadata) != nullptr) {
    return std::nullopt;
  }
  auto reduction = MatchReductionPhis({.loop = &loop, .product = {}, .stores = {}, .guards = {}});
  if (!reduction) {
    return std::nullopt;
  }
  reduction = MatchReductionExits(std::move(*reduction));
  if (!reduction) {
    return std::nullopt;
  }
  reduction = MatchNativeArrayStorage(std::move(*reduction), lengths, dominators);
  if (!reduction) {
    return std::nullopt;
  }
  return MatchPureReductionBody(std::move(*reduction), assumptions, dominators);
}

enum class ReductionRange : std::uint8_t { Scan, Certified };

llvm::BasicBlock* EmitTrial(const ArrayReduction& reduction,
                            llvm::BasicBlock* incoming,
                            ReductionRange range) {
  auto& loop = *reduction.loop;
  auto* header = loop.getHeader();
  auto* function = header->getParent();
  auto& context = function->getContext();
  const auto certified = range == ReductionRange::Certified;
  auto* trial = llvm::BasicBlock::Create(
      context, certified ? "array.sum.certified" : "array.sum.trial", function, header);
  auto* validate = certified
                       ? nullptr
                       : llvm::BasicBlock::Create(context, "array.sum.validate", function, header);
  auto* commit = llvm::BasicBlock::Create(context, "array.sum.commit", function, header);
  auto* preheader = loop.getLoopPreheader();
  auto* start = reduction.index->getIncomingValueForBlock(preheader);
  auto* initial = reduction.total->getIncomingValueForBlock(preheader);

  llvm::IRBuilder<> body(trial);
  auto* index = body.CreatePHI(body.getInt64Ty(), 2, "array.sum.index");
  auto* total = body.CreatePHI(body.getInt64Ty(), 2, "array.sum.total");
  auto* bits = certified ? nullptr : body.CreatePHI(body.getInt64Ty(), 2, "array.sum.bits");
  index->addIncoming(start, incoming);
  total->addIncoming(initial, incoming);
  if (bits != nullptr) {
    bits->addIncoming(initial, incoming);
  }
  auto* offset = reduction.byte_offset != nullptr
                     ? body.CreateMul(index, body.getInt64(sizeof(std::int64_t)))
                     : static_cast<llvm::Value*>(index);
  auto* address = body.CreateGEP(reduction.address->getSourceElementType(),
                                 reduction.address->getPointerOperand(), offset);
  auto* loaded = body.CreateAlignedLoad(body.getInt64Ty(), address, reduction.element->getAlign());
  loaded->setMetadata(llvm::LLVMContext::MD_tbaa,
                      reduction.element->getMetadata(llvm::LLVMContext::MD_tbaa));
  llvm::Value* value =
      reduction.reversed == nullptr
          ? static_cast<llvm::Value*>(loaded)
          : body.CreateIntrinsic(llvm::Intrinsic::bswap, {body.getInt64Ty()}, {loaded});
  auto* next = body.CreateNUWAdd(index, body.getInt64(1));
  auto* term = reduction.product ? body.CreateMul(value, next) : value;
  // 未验证时使用模加法；即使值超出窄域，丢弃的投机结果也不能产生 poison。
  auto* sum = body.CreateAdd(total, term);
  llvm::Value* combined = nullptr;
  if (bits != nullptr) {
    combined = body.CreateOr(bits, value);
  }
  auto* continued = body.CreateCondBr(body.CreateICmpNE(next, reduction.bound), trial,
                                      certified ? commit : validate);
  index->addIncoming(next, trial);
  total->addIncoming(sum, trial);
  if (bits != nullptr) {
    bits->addIncoming(combined, trial);
  }
  std::array<llvm::Metadata*, 3> properties{
      nullptr,
      llvm::MDNode::get(context,
                        {
                            llvm::MDString::get(context, "llvm.loop.vectorize.enable"),
                            llvm::ConstantAsMetadata::get(body.getTrue()),
                        }),
      llvm::MDNode::get(context,
                        {
                            llvm::MDString::get(context, "llvm.loop.interleave.count"),
                            llvm::ConstantAsMetadata::get(body.getInt32(kTrialInterleaveCount)),
                        }),
  };
  auto* metadata = llvm::MDNode::getDistinct(context, properties);
  metadata->replaceOperandWith(0, metadata);
  continued->setMetadata(llvm::LLVMContext::MD_loop, metadata);

  if (validate != nullptr) {
    llvm::IRBuilder<> checking(validate);
    checking.CreateCondBr(
        checking.CreateICmpULE(combined, checking.getInt64(runtime::internal::kNonnegative31Mask)),
        commit, header);
    reduction.index->addIncoming(start, validate);
    reduction.total->addIncoming(initial, validate);
  }
  llvm::IRBuilder<> committed(commit);
  // 只在全部前缀求和均安全后提交最终载荷、标签和根清空；原错误路径保留逐项写入顺序。
  for (auto* store : reduction.stores) {
    auto* original = store->getValueOperand();
    auto* stored = original;
    if (original == reduction.element) {
      stored = loaded;
    } else if (original == reduction.sum.value) {
      stored = sum;
    }
    auto* copied =
        committed.CreateAlignedStore(stored, store->getPointerOperand(), store->getAlign());
    copied->setMetadata(kNativeRootClearMetadata, store->getMetadata(kNativeRootClearMetadata));
    copied->setMetadata(llvm::LLVMContext::MD_tbaa, store->getMetadata(llvm::LLVMContext::MD_tbaa));
  }
  const auto exit_mapping = reduction.ExitMapping({
      .index = index,
      .total = total,
      .increment = next,
      .sum = sum,
      .element = loaded,
      .product = term,
  });
  const std::span mapped(exit_mapping);
  for (auto& phi : reduction.normal_exit->phis()) {
    auto* value_on_exit = phi.getIncomingValueForBlock(loop.getLoopLatch());
    if (const auto found = std::ranges::find_if(
            mapped, [&](const auto& entry) { return entry.first == value_on_exit; });
        found != mapped.end()) {
      value_on_exit = found->second;
    }
    phi.addIncoming(value_on_exit, commit);
  }
  committed.CreateBr(reduction.normal_exit);
  return trial;
}

llvm::Value* CopyGuardInput(llvm::Value* value,
                            const llvm::Loop& loop,
                            llvm::IRBuilder<>& builder,
                            llvm::DenseMap<llvm::Value*, llvm::Value*>& copied) {
  if (const auto found = copied.find(value); found != copied.end()) {
    return found->second;
  }
  if (loop.isLoopInvariant(value)) {
    return value;
  }
  auto* original = llvm::cast<llvm::Instruction>(value);
  auto* clone = original->clone();
  for (unsigned operand = 0; operand < clone->getNumOperands(); ++operand) {
    clone->setOperand(operand,
                      CopyGuardInput(original->getOperand(operand), loop, builder, copied));
  }
  clone->dropPoisonGeneratingFlags();
  builder.Insert(clone);
  copied.insert({value, clone});
  return clone;
}

llvm::Value* WeightedPrefixBudget(llvm::IRBuilder<>& builder,
                                  llvm::Value* magnitude,
                                  std::uint64_t maximum_element) {
  auto* headroom =
      builder.CreateSub(builder.getInt64(std::numeric_limits<std::int64_t>::max()), magnitude);
  return builder.CreateUDiv(headroom, builder.getInt64(maximum_element));
}

void EmitTrials(const ArrayReduction& reduction) {
  auto& loop = *reduction.loop;
  auto* header = loop.getHeader();
  auto* preheader = loop.getLoopPreheader();
  auto* old_entry = preheader->getTerminator();
  auto* function = header->getParent();
  auto* dispatch =
      llvm::BasicBlock::Create(function->getContext(), "array.sum.range", function, header);
  auto* start = reduction.index->getIncomingValueForBlock(preheader);
  auto* initial = reduction.total->getIncomingValueForBlock(preheader);
  // 在修改循环入口前生成试算路径，保留匹配时的 PHI 前驱以读取初值。
  auto* certified = reduction.byte_offset == nullptr
                        ? EmitTrial(reduction, dispatch, ReductionRange::Certified)
                        : nullptr;
  auto* scanned =
      reduction.product ? nullptr : EmitTrial(reduction, dispatch, ReductionRange::Scan);
  llvm::IRBuilder<> guard(old_entry);
  auto* distance = guard.CreateSub(reduction.bound, start);
  auto* nonempty = guard.CreateICmpULT(start, reduction.bound);
  auto* length = guard.CreateZExt(reduction.length, guard.getInt64Ty());
  auto* capacity = reduction.byte_offset != nullptr
                       ? guard.CreateUDiv(length, guard.getInt64(sizeof(std::int64_t)))
                       : length;
  auto* within_array = guard.CreateICmpULE(reduction.bound, capacity);
  auto* bounded = guard.CreateICmpULE(distance, guard.getInt64(reduction.limit));
  auto* ready = guard.CreateAnd(guard.CreateAnd(nonempty, within_array), bounded);
  auto* last = guard.CreateSub(reduction.bound, guard.getInt64(1));
  llvm::DenseMap<llvm::Value*, llvm::Value*> copied{{reduction.index, last}};
  for (const auto& [branch, proof] : reduction.guards) {
    auto* condition = CopyGuardInput(branch->getCondition(), loop, guard, copied);
    if (proof.ready_edge != 0) {
      condition = guard.CreateNot(condition);
    }
    auto* no_wrap = guard.CreateICmpULE(
        last, guard.getInt64(std::numeric_limits<std::uint32_t>::max() / proof.stride));
    ready = guard.CreateAnd(ready, guard.CreateAnd(no_wrap, condition));
  }
  guard.CreateCondBr(ready, dispatch, header);
  old_entry->eraseFromParent();
  llvm::IRBuilder<> select(dispatch);
  if (certified == nullptr) {
    select.CreateBr(scanned);
    return;
  }
  if (reduction.product) {
    using runtime::internal::IntegerArrayRange;
    auto* range = LoadArrayIntegerRange(select, reduction.array);
    auto* nonnegative = IsNonnegative31Range(select, range);
    auto* weight = select.CreateMul(distance, reduction.bound);
    auto* positive_initial =
        select.CreateBinaryIntrinsic(llvm::Intrinsic::smax, initial, select.getInt64(0));
    auto* positive_fits = select.CreateICmpULE(
        weight,
        WeightedPrefixBudget(select, positive_initial, runtime::internal::kNonnegative31Mask));
    // 每个有符号项的绝对值至多为 2^31。取累加器到较近端点的距离可证明每个前缀安全，
    // 包括先溢出后抵消的情况。距离与最大权重均为 uint32，二者的乘积在 uint64 内。
    constexpr auto kSignBit = std::numeric_limits<std::int64_t>::digits;
    constexpr auto kElementBits =
        static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::digits);
    auto* magnitude = select.CreateXor(initial, select.CreateAShr(initial, kSignBit));
    auto* signed_fits = select.CreateICmpULE(
        weight, WeightedPrefixBudget(select, magnitude, std::uint64_t{1} << kElementBits));
    auto* certified_range =
        select.CreateICmpNE(range, IntegerArrayRangeConstant(range, IntegerArrayRange::Unknown));
    select.CreateCondBr(
        select.CreateAnd(certified_range,
                         select.CreateSelect(nonnegative, positive_fits, signed_fits)),
        certified, header);
    reduction.index->addIncoming(start, dispatch);
    reduction.total->addIncoming(initial, dispatch);
    return;
  }
  select.CreateCondBr(CanSumNonnegative31Array(reduction.array, select, initial), certified,
                      scanned);
}

bool HasConsecutiveLanes(llvm::Value* value,
                         llvm::SmallPtrSetImpl<llvm::Value*>& active,
                         bool& has_seed) {
  if (const auto* constant = llvm::dyn_cast<llvm::Constant>(value)) {
    const auto* type = llvm::dyn_cast<llvm::FixedVectorType>(value->getType());
    if (type == nullptr) {
      return false;
    }
    const auto* first =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(constant->getAggregateElement(0U));
    if (first == nullptr) {
      return false;
    }
    for (unsigned lane = 1; lane < type->getNumElements(); ++lane) {
      const auto* item =
          llvm::dyn_cast_or_null<llvm::ConstantInt>(constant->getAggregateElement(lane));
      if (item == nullptr || item->getValue() != first->getValue() + lane) {
        return false;
      }
    }
    has_seed = true;
    return true;
  }
  if (auto* phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (!active.insert(phi).second) {
      return true;
    }
    const auto valid = std::ranges::all_of(phi->incoming_values(), [&](auto& incoming) {
      return HasConsecutiveLanes(incoming.get(), active, has_seed);
    });
    active.erase(phi);
    return valid;
  }
  const auto* operation = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (operation == nullptr) {
    return false;
  }
  auto* left = operation->getOperand(0);
  auto* right = operation->getOperand(1);
  if ((operation->getOpcode() == llvm::Instruction::Add ||
       operation->getOpcode() == llvm::Instruction::Sub) &&
      llvm::getSplatValue(right) != nullptr) {
    return HasConsecutiveLanes(left, active, has_seed);
  }
  return operation->getOpcode() == llvm::Instruction::Add && llvm::getSplatValue(left) != nullptr &&
         HasConsecutiveLanes(right, active, has_seed);
}

struct ArrayLoopShape final {
  std::size_t instructions = 0;
  bool has_records = false;
  bool has_floating_element_writes = false;
  bool has_calls = false;
};

std::optional<ArrayLoopShape> AnalyzeArrayLoopShape(const llvm::Loop& loop) {
  ArrayLoopShape shape;
  bool has_elements = false;
  bool has_fields = false;
  for (const auto* block : loop.blocks()) {
    shape.instructions += block->size();
    for (const auto& instruction : *block) {
      const auto element = HasStorageTag(instruction, MemoryRegion::Elements);
      has_elements |= element;
      has_fields |= IsFloatingFieldStore(instruction);
      shape.has_records |= instruction.getMetadata(kNativeRecordFieldMetadata) != nullptr;
      shape.has_calls |= llvm::isa<llvm::CallBase>(instruction);
      if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction); store != nullptr) {
        shape.has_floating_element_writes |=
            element && store->isSimple() && store->getValueOperand()->getType()->isFPOrFPVectorTy();
      }
    }
  }
  return has_elements && !has_fields ? std::optional(shape) : std::nullopt;
}

class ArrayAccessUnrollHintsPass : public llvm::PassInfoMixin<ArrayAccessUnrollHintsPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    constexpr unsigned kPartialUnrollCount = 4;
    constexpr unsigned kRecordUnrollCount = 16;
    constexpr std::size_t kExpandedInstructionBudget = 512;
    const auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
    bool changed = false;
    for (auto* loop : loops.getLoopsInPreorder()) {
      if (!loop->getSubLoops().empty() || HasLoopUnrollHints(*loop)) {
        continue;
      }
      const auto shape = AnalyzeArrayLoopShape(*loop);
      if (!shape) {
        continue;
      }
      const auto instructions = shape->instructions;
      auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(function);
      const auto trips = evolution.getSmallConstantMaxTripCount(loop);
      if (trips != 0 && trips <= kPartialUnrollCount) {
        continue;
      }
      // 无调用的单出口内层可以分摊连续更新的循环控制；轮询仍留在外层片段边界。
      const auto contiguous_update = shape->has_floating_element_writes && !shape->has_calls &&
                                     loop->getExitingBlock() != nullptr;
      const auto bounded_record = (shape->has_records || contiguous_update) && trips == 0 &&
                                  instructions <= kExpandedInstructionBudget / kPartialUnrollCount;
      const auto large_known = trips != 0 && instructions > kExpandedInstructionBudget / trips;
      if (bounded_record || large_known) {
        // 受查数组访问的冷错误块会随全展开一起复制；限制体积，保留每次访问的检查。
        auto unroll = kPartialUnrollCount;
        if (bounded_record) {
          while (unroll < kRecordUnrollCount &&
                 instructions <=
                     kExpandedInstructionBudget / (static_cast<std::size_t>(unroll) * 2)) {
            unroll *= 2;
          }
        }
        SetLoopUnrollCount(*loop, unroll, LoopUnrollHints::Retain);
        changed = true;
      }
    }
    return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
  }
};

class ConsecutiveArrayLoadPass : public llvm::PassInfoMixin<ConsecutiveArrayLoadPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    const auto& layout = function.getParent()->getDataLayout();
    bool changed = false;
    for (auto current = llvm::inst_begin(function); current != llvm::inst_end(function);) {
      auto* gather = llvm::dyn_cast<llvm::IntrinsicInst>(&*current++);
      if (gather == nullptr || gather->getIntrinsicID() != llvm::Intrinsic::masked_gather ||
          !HasStorageTag(*gather, MemoryRegion::Elements)) {
        continue;
      }
      const auto* mask = llvm::dyn_cast<llvm::Constant>(gather->getArgOperand(1));
      auto* address = llvm::dyn_cast<llvm::GetElementPtrInst>(gather->getArgOperand(0));
      auto* type = llvm::dyn_cast<llvm::FixedVectorType>(gather->getType());
      if (address == nullptr || address->getNumIndices() != 1 || !address->isInBounds() ||
          !address->getPointerOperand()->getType()->isPointerTy() || type == nullptr ||
          mask == nullptr || !mask->isAllOnesValue() ||
          layout.getTypeAllocSize(address->getSourceElementType()) !=
              layout.getTypeAllocSize(type->getElementType())) {
        continue;
      }
      auto* indices = address->getOperand(1);
      // 窄索引的回绕会跨越 GEP 的符号扩展边界，不能据其模整数 lane 差推导连续地址。
      if (indices->getType()->getScalarSizeInBits() !=
          layout.getIndexSizeInBits(address->getPointerAddressSpace())) {
        continue;
      }
      constexpr unsigned kInlineGatherProvenanceValues = 8;
      llvm::SmallPtrSet<llvm::Value*, kInlineGatherProvenanceValues> active;
      bool has_seed = false;
      if (!HasConsecutiveLanes(indices, active, has_seed) || !has_seed) {
        continue;
      }
      // 每个 PHI 入口及回边都保持相邻 lane 差为一；全有效 mask 和 inbounds 证明
      // 这一整段均可读。恢复连续加载，避免 LLVM 对 byte 数组 GEP 选择硬件 gather。
      llvm::IRBuilder<> builder(gather);
      auto* first = builder.CreateExtractElement(indices, builder.getInt32(0));
      auto* pointer = builder.CreateInBoundsGEP(address->getSourceElementType(),
                                                address->getPointerOperand(), first);
      auto* loaded =
          builder.CreateAlignedLoad(type, pointer, gather->getParamAlign(0).valueOrOne());
      loaded->copyMetadata(*gather);
      gather->replaceAllUsesWith(loaded);
      gather->eraseFromParent();
      changed = true;
    }
    if (!changed) {
      return llvm::PreservedAnalyses::all();
    }
    analyses.invalidate(function, llvm::PreservedAnalyses::none());
    llvm::FunctionPassManager cleanup;
    cleanup.addPass(llvm::InstCombinePass());
    cleanup.addPass(llvm::DCEPass());
    cleanup.run(function, analyses);
    return llvm::PreservedAnalyses::none();
  }
};

class ArrayReductionPass : public llvm::PassInfoMixin<ArrayReductionPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    if (!function.hasFnAttribute(kNativeArrayReductionCandidateAttribute)) {
      return llvm::PreservedAnalyses::all();
    }
    const auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
    auto& dominators = analyses.getResult<llvm::DominatorTreeAnalysis>(function);
    auto& assumptions = analyses.getResult<llvm::AssumptionAnalysis>(function);
    ArrayLengths lengths;
    for (auto& instruction : llvm::instructions(function)) {
      auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (const auto* owner = load == nullptr ? nullptr : ArrayLengthOwner(*load)) {
        lengths[owner].push_back(load);
      }
    }
    llvm::SmallVector<ArrayReduction, 4> reductions;
    for (auto* loop : loops.getLoopsInPreorder()) {
      if (auto reduction = MatchReduction(*loop, lengths, dominators, assumptions)) {
        reductions.push_back(std::move(*reduction));
      }
    }
    for (const auto& reduction : reductions) {
      EmitTrials(reduction);
      // 失败后的原循环已消费一次试算预算；后续流水线不得再向其叠加试算，
      // 否则未知范围会在一次安全点间隔内重复扫描并突破最大免轮询工作量。
      llvm::addStringMetadataToLoop(reduction.loop, kNativeArrayReductionFallbackMetadata, 1);
    }
    if (reductions.empty()) {
      return llvm::PreservedAnalyses::all();
    }
    analyses.invalidate(function, llvm::PreservedAnalyses::none());
    llvm::FunctionPassManager cleanup;
    cleanup.addPass(llvm::EarlyCSEPass(true));
    cleanup.addPass(llvm::SimplifyCFGPass());
    cleanup.addPass(llvm::LoopSimplifyPass());
    cleanup.addPass(llvm::LCSSAPass());
    auto options =
        llvm::LoopVectorizeOptions().setVectorizeOnlyWhenForced(true).setInterleaveOnlyWhenForced(
            true);
    cleanup.addPass(llvm::LoopVectorizePass(options));
    cleanup.addPass(llvm::InstCombinePass());
    cleanup.addPass(llvm::SimplifyCFGPass());
    cleanup.addPass(llvm::DCEPass());
    cleanup.run(function, analyses);
    return llvm::PreservedAnalyses::none();
  }
};

}  // namespace

void AddArrayReductionPasses(llvm::FunctionPassManager& passes) {
  passes.addPass(llvm::LoopSimplifyPass());
  passes.addPass(llvm::LCSSAPass());
  // 分块与内联产生的新循环先提升稳定存储，归约器才能识别连续数组的基址和长度。
  passes.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LICMPass(llvm::LICMOptions()), true));
  passes.addPass(ArrayReductionPass());
  passes.addPass(ConsecutiveArrayLoadPass());
  passes.addPass(ArrayAccessUnrollHintsPass());
  passes.addPass(llvm::LCSSAPass());
}

}  // namespace vela::compiler::native
