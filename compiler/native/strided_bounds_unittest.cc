#include "compiler/native/strided_bounds.h"

#include <cstdint>

#include <gtest/gtest.h>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/ValueSymbolTable.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>

#include "compiler/native/memory_regions.h"
#include "compiler/test_support/native_pass_test_support.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/value/object.h"

namespace vela::compiler::native {
namespace {

constexpr std::int64_t kByteStride = sizeof(std::int64_t);

enum class GuardShape : std::uint8_t {
  Plain,
  Inverted,
  CheckedMultiply,
  FrozenLength,
  ConstantUpperBound,
  MutableLength,
  UnsafePointer,
  Nonlinear,
  IndexedOwner,
  NegativeStride,
};

class StridedBoundsTest : public testing::TestWithParam<GuardShape> {};

TEST_P(StridedBoundsTest, RequiresMonotoneOffsetsAndSafeImmutableHeaderReads) {
  llvm::LLVMContext context;
  const auto module = test::ParseModule(R"(
define i64 @scan(ptr %view, ptr %values, i64 %start, i64 %count) {
entry:
  br label %header
header:
  %index = phi i64 [ %start, %entry ], [ %next, %write ]
  %more = icmp slt i64 %index, %count
  br i1 %more, label %bounds, label %done
bounds:
  %length.address = getelementptr i8, ptr %view, i64 0
  %length = load i32, ptr %length.address, align 4, !invariant.load !0
  %wide = zext i32 %length to i64
  %available = sub i64 %wide, 8
  %offset = shl i64 %index, 3
  %enough = icmp uge i64 %wide, 8
  %fits = icmp ule i64 %offset, %available
  %valid = and i1 %enough, %fits
  br i1 %valid, label %write, label %failed
write:
  %slot = getelementptr i8, ptr %values, i64 %offset
  store i64 %index, ptr %slot, align 1
  %next = add nsw i64 %index, 1
  br label %header
failed:
  ret i64 %index
done:
  ret i64 %index
}
!0 = !{}
)",
                                        context);
  ASSERT_NE(module, nullptr);
  auto& function = *module->getFunction("scan");
  const auto& symbols = *function.getValueSymbolTable();
  const auto shape = GetParam();
  auto* index = llvm::cast<llvm::PHINode>(symbols.lookup("index"));
  auto* address = llvm::cast<llvm::GetElementPtrInst>(symbols.lookup("length.address"));
  llvm::IRBuilder<> setup(function.getEntryBlock().getTerminator());
  if (shape != GuardShape::UnsafePointer) {
    setup.CreateAssumption({
        llvm::OperandBundleDef("dereferenceable",
                               llvm::ArrayRef<llvm::Value*>{
                                   function.getArg(0),
                                   setup.getInt64(sizeof(runtime::HeapObject)),
                               }),
        llvm::OperandBundleDef("align",
                               llvm::ArrayRef<llvm::Value*>{
                                   function.getArg(0),
                                   setup.getInt64(alignof(runtime::HeapObject)),
                               }),
    });
  }
  address->setOperand(1, setup.getInt64(runtime::NativeMemoryLayout::kObjectLength));
  auto* length = llvm::cast<llvm::LoadInst>(symbols.lookup("length"));
  length->setMetadata(llvm::LLVMContext::MD_tbaa,
                      NativeMemoryTag(context, MemoryRegion::HeapHeader));
  if (shape == GuardShape::MutableLength) {
    length->setMetadata(llvm::LLVMContext::MD_invariant_load, nullptr);
  }
  if (shape == GuardShape::FrozenLength) {
    auto* wide = llvm::cast<llvm::Instruction>(symbols.lookup("wide"));
    llvm::IRBuilder<> freeze(wide);
    wide->setOperand(0, freeze.CreateFreeze(length));
  }
  auto* branch = llvm::cast<llvm::CondBrInst>(length->getParent()->getTerminator());
  llvm::IRBuilder<> modify(branch);
  if (shape == GuardShape::Inverted) {
    auto* wide = symbols.lookup("wide");
    auto* offset = symbols.lookup("offset");
    auto* available = symbols.lookup("available");
    branch->setCondition(modify.CreateOr(modify.CreateICmpULT(wide, modify.getInt64(kByteStride)),
                                         modify.CreateICmpUGT(offset, available)));
    branch->swapSuccessors();
  } else if (shape == GuardShape::ConstantUpperBound) {
    constexpr auto kScaledIndexLimit = std::uint64_t{1} << 60U;
    branch->setCondition(modify.CreateICmpULT(index, modify.getInt64(kScaledIndexLimit)));
  } else if (shape == GuardShape::CheckedMultiply || shape == GuardShape::Nonlinear ||
             shape == GuardShape::NegativeStride) {
    auto* fits = llvm::cast<llvm::ICmpInst>(symbols.lookup("fits"));
    modify.SetInsertPoint(fits);
    llvm::Value* offset = nullptr;
    if (shape == GuardShape::CheckedMultiply) {
      auto* checked =
          modify.CreateIntrinsic(llvm::Intrinsic::smul_with_overflow, {modify.getInt64Ty()},
                                 {index, modify.getInt64(kByteStride)});
      offset = modify.CreateExtractValue(checked, 0);
    } else {
      offset = modify.CreateMul(
          index, shape == GuardShape::Nonlinear
                     ? static_cast<llvm::Value*>(index)
                     : llvm::ConstantInt::getSigned(modify.getInt64Ty(), -kByteStride));
    }
    fits->setOperand(0, offset);
  } else if (shape == GuardShape::IndexedOwner) {
    modify.SetInsertPoint(address);
    auto* offset = modify.CreateMul(index, modify.getInt64(sizeof(runtime::HeapObject)));
    address->setOperand(0, modify.CreateGEP(modify.getInt8Ty(), function.getArg(0), offset));
  }
  ASSERT_FALSE(llvm::verifyModule(*module));
  llvm::DominatorTree dominators(function);
  const llvm::LoopInfo loops(dominators);
  ASSERT_EQ(loops.getLoopsInPreorder().size(), 1U);
  llvm::AssumptionCache assumptions(function);
  const auto proof =
      AnalyzeStridedBounds(*branch, *index, **loops.begin(), assumptions, dominators);
  const auto accepted = shape == GuardShape::Plain || shape == GuardShape::Inverted ||
                        shape == GuardShape::CheckedMultiply || shape == GuardShape::FrozenLength ||
                        shape == GuardShape::ConstantUpperBound;
  ASSERT_EQ(proof.has_value(), accepted);
  if (proof) {
    EXPECT_EQ(proof->stride, shape == GuardShape::ConstantUpperBound ? 1U : kByteStride);
    EXPECT_EQ(proof->ready_edge, shape == GuardShape::Inverted ? 1U : 0U);
  }
}

INSTANTIATE_TEST_SUITE_P(StorageContracts,
                         StridedBoundsTest,
                         testing::Values(GuardShape::Plain,
                                         GuardShape::Inverted,
                                         GuardShape::CheckedMultiply,
                                         GuardShape::FrozenLength,
                                         GuardShape::ConstantUpperBound,
                                         GuardShape::MutableLength,
                                         GuardShape::UnsafePointer,
                                         GuardShape::Nonlinear,
                                         GuardShape::IndexedOwner,
                                         GuardShape::NegativeStride));

}  // namespace
}  // namespace vela::compiler::native
