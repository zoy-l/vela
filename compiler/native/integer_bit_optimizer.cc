#include "compiler/native/integer_bit_optimizer.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/ValueTracking.h>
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
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/KnownBits.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>

namespace vela::compiler::native {
namespace {

struct MaskedShift final {
  llvm::Value* input;
  const llvm::ConstantInt* amount;
  const llvm::ConstantInt* mask;
};

std::optional<MaskedShift> MatchShift(llvm::Value* value, unsigned opcode) {
  using namespace llvm::PatternMatch;
  llvm::ConstantInt* mask = nullptr;
  llvm::Value* unmasked = nullptr;
  if (match(value, m_c_And(m_Value(unmasked), m_ConstantInt(mask)))) {
    value = unmasked;
  }
  const auto* shift = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (shift == nullptr || shift->getOpcode() != opcode) {
    return std::nullopt;
  }
  const auto* amount = llvm::dyn_cast<llvm::ConstantInt>(shift->getOperand(1));
  if (amount == nullptr) {
    return std::nullopt;
  }
  return MaskedShift{.input = shift->getOperand(0), .amount = amount, .mask = mask};
}

struct WordRotation final {
  llvm::Value* input;
  unsigned width;
  unsigned right;
};

std::optional<WordRotation> MatchRotation(llvm::Instruction& instruction) {
  using namespace llvm::PatternMatch;
  if (!instruction.getType()->isIntegerTy()) {
    return std::nullopt;
  }
  llvm::Value* combined = &instruction;
  llvm::ConstantInt* mask = nullptr;
  llvm::Value* unmasked = nullptr;
  const auto masked = match(combined, m_c_And(m_Value(unmasked), m_ConstantInt(mask)));
  if (masked) {
    combined = unmasked;
  }
  const auto* operation = llvm::dyn_cast<llvm::BinaryOperator>(combined);
  if (operation == nullptr || operation->getOpcode() != llvm::Instruction::Or) {
    return std::nullopt;
  }
  auto left = MatchShift(operation->getOperand(0), llvm::Instruction::Shl);
  auto right = MatchShift(operation->getOperand(1), llvm::Instruction::LShr);
  if (!left || !right) {
    left = MatchShift(operation->getOperand(1), llvm::Instruction::Shl);
    right = MatchShift(operation->getOperand(0), llvm::Instruction::LShr);
  }
  if (!left || !right || left->input != right->input || (!masked && left->mask == nullptr)) {
    return std::nullopt;
  }
  const auto& width_mask = masked ? mask->getValue() : left->mask->getValue();
  const auto width = width_mask.getActiveBits();
  if (width != std::numeric_limits<std::uint8_t>::digits &&
      width != std::numeric_limits<std::uint16_t>::digits &&
      width != std::numeric_limits<std::uint32_t>::digits) {
    return std::nullopt;
  }
  const auto source_width = instruction.getType()->getIntegerBitWidth();
  const auto left_amount = left->amount->getLimitedValue(source_width);
  const auto right_amount = right->amount->getLimitedValue(source_width);
  if (width >= source_width || left_amount == 0 || right_amount == 0 ||
      left_amount + right_amount != width) {
    return std::nullopt;
  }
  const auto low_bits = llvm::APInt::getLowBitsSet(source_width, width);
  if (masked && width_mask != low_bits) {
    return std::nullopt;
  }
  const auto left_bits = low_bits.shl(static_cast<unsigned>(left_amount)) & low_bits;
  const auto right_bits = low_bits.lshr(static_cast<unsigned>(right_amount));
  if ((left->mask != nullptr && (left->mask->getValue() & left_bits) != left_bits) ||
      (right->mask != nullptr && (right->mask->getValue() & right_bits) != right_bits) ||
      (!masked && left->mask->getValue() != left_bits)) {
    return std::nullopt;
  }
  return WordRotation{
      .input = left->input,
      .width = width,
      .right = static_cast<unsigned>(right_amount),
  };
}

class IntegerBitPass : public llvm::PassInfoMixin<IntegerBitPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    auto& assumptions = analyses.getResult<llvm::AssumptionAnalysis>(function);
    auto& dominators = analyses.getResult<llvm::DominatorTreeAnalysis>(function);
    const auto& layout = function.getDataLayout();
    bool changed = false;
    for (auto& instruction : llvm::make_early_inc_range(llvm::instructions(function))) {
      const auto rotation = MatchRotation(instruction);
      if (!rotation) {
        continue;
      }
      const auto known =
          llvm::computeKnownBits(rotation->input, layout, &assumptions, &instruction, &dominators);
      // 高位参与逻辑右移，最终掩码不会抹去其影响；只有证明高位为零才能收窄为旋转。
      if (known.Zero.countLeadingOnes() <
          instruction.getType()->getIntegerBitWidth() - rotation->width) {
        continue;
      }
      llvm::IRBuilder<> builder(&instruction);
      auto* word = builder.getIntNTy(rotation->width);
      auto* input = builder.CreateTrunc(rotation->input, word);
      auto* result =
          builder.CreateIntrinsic(llvm::Intrinsic::fshr, {word},
                                  {input, input, llvm::ConstantInt::get(word, rotation->right)});
      instruction.replaceAllUsesWith(builder.CreateZExt(result, instruction.getType()));
      instruction.eraseFromParent();
      changed = true;
    }
    return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
  }
};

std::optional<std::array<llvm::Value*, 2>> RemainderSum(llvm::Value* dividend) {
  if (auto* add = llvm::dyn_cast<llvm::BinaryOperator>(dividend);
      add != nullptr && add->getOpcode() == llvm::Instruction::Add) {
    return std::array{add->getOperand(0), add->getOperand(1)};
  }
  const auto* value = llvm::dyn_cast<llvm::ExtractValueInst>(dividend);
  if (value == nullptr || value->getNumIndices() != 1 || value->getIndices().front() != 0) {
    return std::nullopt;
  }
  const auto* aggregate = value->getAggregateOperand();
  if (const auto* frozen = llvm::dyn_cast<llvm::FreezeInst>(aggregate)) {
    aggregate = frozen->getOperand(0);
  }
  const auto* add = llvm::dyn_cast<llvm::WithOverflowInst>(aggregate);
  if (add == nullptr || add->getIntrinsicID() != llvm::Intrinsic::sadd_with_overflow) {
    return std::nullopt;
  }
  return std::array{add->getArgOperand(0), add->getArgOperand(1)};
}

bool IsLoopRemainder(llvm::Value* value, const llvm::Loop& loop, llvm::Value* divisor) {
  const auto* remainder = llvm::dyn_cast<llvm::BinaryOperator>(value);
  return remainder != nullptr && remainder->getOpcode() == llvm::Instruction::SRem &&
         remainder->getOperand(1) == divisor && loop.contains(remainder);
}

bool HasRemainderRecurrence(const llvm::BinaryOperator& remainder, const llvm::Loop& loop) {
  const auto sum = RemainderSum(remainder.getOperand(0));
  if (!sum) {
    return false;
  }
  auto* divisor = remainder.getOperand(1);
  const auto* latch = loop.getLoopLatch();
  return std::ranges::any_of(*sum, [&](auto* operand) {
    // 展开后的下一次迭代直接消费前一项；第一项通过回边 PHI 接收相同的余数。
    if (IsLoopRemainder(operand, loop, divisor)) {
      return true;
    }
    const auto* phi = llvm::dyn_cast<llvm::PHINode>(operand);
    return phi != nullptr && phi->getParent() == loop.getHeader() && latch != nullptr &&
           IsLoopRemainder(phi->getIncomingValueForBlock(latch), loop, divisor);
  });
}

void SpecializeRemainder(llvm::BinaryOperator& remainder) {
  llvm::IRBuilder<> entry(&remainder);
  auto* dividend = entry.CreateFreeze(remainder.getOperand(0));
  remainder.setOperand(0, dividend);
  auto* divisor = llvm::cast<llvm::ConstantInt>(remainder.getOperand(1));
  auto* limit = entry.getInt64(divisor->getZExtValue() * 2);
  // 无符号范围检查同时排除负数。这个区间内只需减一次，完整 srem 处理其余输入。
  auto* in_range = entry.CreateICmpULT(dividend, limit);
  llvm::Instruction* small = nullptr;
  llvm::Instruction* full = nullptr;
  llvm::SplitBlockAndInsertIfThenElse(
      in_range, &remainder, &small, &full,
      llvm::MDBuilder(entry.getContext()).createLikelyBranchWeights());
  llvm::IRBuilder<> fast(small);
  auto* reduced = fast.CreateSub(dividend, divisor);
  auto* value = fast.CreateSelect(fast.CreateICmpULT(dividend, divisor), dividend, reduced);
  auto* result =
      llvm::PHINode::Create(remainder.getType(), 2, "remainder", remainder.getIterator());
  remainder.replaceAllUsesWith(result);
  remainder.moveBefore(full->getIterator());
  result->addIncoming(value, small->getParent());
  result->addIncoming(&remainder, full->getParent());
}

class LoopIntegerRemainderPass : public llvm::PassInfoMixin<LoopIntegerRemainderPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    constexpr auto kDivisorBits = std::numeric_limits<std::int64_t>::digits - 1;
    const auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
    llvm::SmallVector<llvm::BinaryOperator*, 4> remainders;
    for (auto& instruction : llvm::instructions(function)) {
      auto* remainder = llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
      if (remainder == nullptr || remainder->getOpcode() != llvm::Instruction::SRem ||
          !remainder->getType()->isIntegerTy(std::numeric_limits<std::uint64_t>::digits)) {
        continue;
      }
      const auto* divisor = llvm::dyn_cast<llvm::ConstantInt>(remainder->getOperand(1));
      const auto* loop = loops.getLoopFor(remainder->getParent());
      if (divisor != nullptr && divisor->getValue().isIntN(kDivisorBits) && !divisor->isZero() &&
          !divisor->getValue().isPowerOf2() && loop != nullptr &&
          HasRemainderRecurrence(*remainder, *loop)) {
        remainders.push_back(remainder);
      }
    }
    for (auto* remainder : remainders) {
      SpecializeRemainder(*remainder);
    }
    return remainders.empty() ? llvm::PreservedAnalyses::all() : llvm::PreservedAnalyses::none();
  }
};

}  // namespace

void AddIntegerBitPasses(llvm::FunctionPassManager& passes) {
  passes.addPass(IntegerBitPass());
}

void AddLoopIntegerRemainderPass(llvm::FunctionPassManager& passes) {
  passes.addPass(LoopIntegerRemainderPass());
}

}  // namespace vela::compiler::native
