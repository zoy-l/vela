#include "compiler/native/strided_bounds.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/Support/Casting.h>

#include "compiler/native/memory_regions.h"
#include "runtime/native/native_memory_layout.h"

namespace vela::compiler::native {
namespace {

constexpr unsigned kIndexBits = std::numeric_limits<std::uint64_t>::digits;
constexpr auto kMaximumSpan = std::numeric_limits<std::uint32_t>::max();
constexpr unsigned kInlineConditionValues = 16;
enum class GuardTruth : std::uint8_t { True, False };

std::optional<std::uint64_t> IndexStride(llvm::Value* value, const llvm::PHINode& index) {
  if (value == &index) {
    return 1;
  }
  if (const auto* extracted = llvm::dyn_cast<llvm::ExtractValueInst>(value);
      extracted != nullptr && extracted->getNumIndices() == 1 &&
      extracted->getIndices().front() == 0) {
    const auto* multiply = llvm::dyn_cast<llvm::IntrinsicInst>(extracted->getAggregateOperand());
    if (multiply != nullptr && multiply->getIntrinsicID() == llvm::Intrinsic::smul_with_overflow &&
        multiply->getArgOperand(0) == &index) {
      if (const auto* factor = llvm::dyn_cast<llvm::ConstantInt>(multiply->getArgOperand(1))) {
        const auto stride = factor->getValue().getLimitedValue();
        if (stride > 0 && stride <= kMaximumSpan) {
          return stride;
        }
      }
    }
    return std::nullopt;
  }
  const auto* scaled = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (scaled == nullptr || scaled->getOperand(0) != &index) {
    return std::nullopt;
  }
  const auto* factor = llvm::dyn_cast<llvm::ConstantInt>(scaled->getOperand(1));
  if (factor == nullptr) {
    return std::nullopt;
  }
  const auto amount = factor->getValue().getLimitedValue();
  if (scaled->getOpcode() == llvm::Instruction::Shl && amount < kIndexBits) {
    const auto stride = std::uint64_t{1} << amount;
    return stride <= kMaximumSpan ? std::optional(stride) : std::nullopt;
  }
  if (scaled->getOpcode() == llvm::Instruction::Mul && amount > 0 && amount <= kMaximumSpan) {
    return amount;
  }
  return std::nullopt;
}

bool HasImmutableLength(llvm::Value* value) {
  const auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (binary != nullptr &&
      (binary->getOpcode() == llvm::Instruction::Add ||
       binary->getOpcode() == llvm::Instruction::Sub) &&
      llvm::isa<llvm::ConstantInt>(binary->getOperand(1))) {
    value = binary->getOperand(0);
  }
  const auto* wide = llvm::dyn_cast<llvm::ZExtInst>(value);
  if (wide == nullptr) {
    return false;
  }
  auto* narrow = wide->getOperand(0);
  if (const auto* frozen = llvm::dyn_cast<llvm::FreezeInst>(narrow)) {
    narrow = frozen->getOperand(0);
  }
  const auto* length = llvm::dyn_cast<llvm::LoadInst>(narrow);
  if (length == nullptr ||
      !length->getType()->isIntegerTy(std::numeric_limits<std::uint32_t>::digits) ||
      length->getMetadata(llvm::LLVMContext::MD_invariant_load) == nullptr ||
      !HasStorageTag(*length, MemoryRegion::HeapHeader)) {
    return false;
  }
  std::int64_t offset = 0;
  llvm::GetPointerBaseWithConstantOffset(length->getPointerOperand(), offset,
                                         length->getDataLayout());
  return std::cmp_equal(offset, runtime::NativeMemoryLayout::kObjectLength);
}

bool CanCopy(llvm::Value* value,
             const llvm::Loop& loop,
             llvm::SmallPtrSetImpl<llvm::Value*>& copied,
             llvm::AssumptionCache& assumptions,
             llvm::DominatorTree& dominators) {
  if (loop.isLoopInvariant(value) || copied.contains(value)) {
    return true;
  }
  auto* instruction = llvm::dyn_cast<llvm::Instruction>(value);
  if (instruction == nullptr || llvm::isa<llvm::PHINode>(instruction)) {
    return false;
  }
  if (auto* load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
    llvm::SmallPtrSet<llvm::Value*, kInlineConditionValues> pointer_inputs;
    if (!load->isSimple() || load->getMetadata(llvm::LLVMContext::MD_invariant_load) == nullptr ||
        !CanCopy(load->getPointerOperand(), loop, pointer_inputs, assumptions, dominators) ||
        !llvm::isSafeToSpeculativelyExecute(load, loop.getLoopPreheader()->getTerminator(),
                                            &assumptions, &dominators)) {
      return false;
    }
  } else if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(instruction)) {
    if (intrinsic->getIntrinsicID() != llvm::Intrinsic::smul_with_overflow) {
      return false;
    }
  } else {
    if (!llvm::isa<llvm::GetElementPtrInst, llvm::CastInst, llvm::BinaryOperator, llvm::ICmpInst,
                   llvm::ExtractValueInst, llvm::FreezeInst>(instruction) ||
        !llvm::isSafeToSpeculativelyExecuteWithVariableReplaced(instruction)) {
      return false;
    }
  }
  for (auto* operand : instruction->operand_values()) {
    if (!CanCopy(operand, loop, copied, assumptions, dominators)) {
      return false;
    }
  }
  copied.insert(value);
  return true;
}

std::optional<std::uint64_t> MonotoneCondition(llvm::Value* value,
                                               GuardTruth truth,
                                               const llvm::Loop& loop,
                                               const llvm::PHINode& index,
                                               llvm::AssumptionCache& assumptions,
                                               llvm::DominatorTree& dominators) {
  llvm::SmallPtrSet<llvm::Value*, kInlineConditionValues> independent;
  if (CanCopy(value, loop, independent, assumptions, dominators)) {
    return 0;
  }
  const auto ready = truth == GuardTruth::True;
  if (const auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    if ((ready && binary->getOpcode() == llvm::Instruction::And) ||
        (!ready && binary->getOpcode() == llvm::Instruction::Or)) {
      const auto left =
          MonotoneCondition(binary->getOperand(0), truth, loop, index, assumptions, dominators);
      const auto right =
          MonotoneCondition(binary->getOperand(1), truth, loop, index, assumptions, dominators);
      return left && right ? std::optional(std::max(*left, *right)) : std::nullopt;
    }
    return std::nullopt;
  }
  const auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(value);
  if (comparison == nullptr) {
    return std::nullopt;
  }
  const auto predicate = ready ? comparison->getPredicate() : comparison->getInversePredicate();
  if (predicate != llvm::CmpInst::ICMP_ULT && predicate != llvm::CmpInst::ICMP_ULE) {
    return std::nullopt;
  }
  auto* bound = comparison->getOperand(1);
  const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(bound);
  // 正常乘法溢出检查经 LLVM 化简为 index 的固定无符号上界，与字节边界一样
  // 可在片段末项验证。freeze 只稳定已初始化长度的读值，不改变 uint32 范围。
  if (!HasImmutableLength(bound) &&
      (constant == nullptr || constant->isNegative() || constant->isZero())) {
    return std::nullopt;
  }
  return IndexStride(comparison->getOperand(0), index);
}

}  // namespace

std::optional<StridedBounds> AnalyzeStridedBounds(llvm::CondBrInst& branch,
                                                  llvm::PHINode& index,
                                                  const llvm::Loop& loop,
                                                  llvm::AssumptionCache& assumptions,
                                                  llvm::DominatorTree& dominators) {
  const auto first = loop.contains(branch.getSuccessor(0));
  if (first == loop.contains(branch.getSuccessor(1))) {
    return std::nullopt;
  }
  const auto stride =
      MonotoneCondition(branch.getCondition(), first ? GuardTruth::True : GuardTruth::False, loop,
                        index, assumptions, dominators);
  if (!stride || *stride == 0) {
    return std::nullopt;
  }
  llvm::SmallPtrSet<llvm::Value*, kInlineConditionValues> copied{&index};
  if (!CanCopy(branch.getCondition(), loop, copied, assumptions, dominators)) {
    return std::nullopt;
  }
  return StridedBounds{.stride = *stride, .ready_edge = first ? 0U : 1U};
}

}  // namespace vela::compiler::native
