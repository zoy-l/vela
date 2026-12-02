#include "compiler/native/runtime_helper_inliner.h"

#include <cstddef>
#include <string>

#include <gtest/gtest.h>

#include <llvm/IR/Attributes.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>

#include "compiler/test_support/native_pass_test_support.h"

namespace vela::compiler::native {
namespace {

TEST(RuntimeHelperInlinerTest, BoundsSequentialExpansionAndPreservesLoopInlining) {
  constexpr std::size_t kHelperInstructions = 100;
  constexpr std::size_t kSequentialCalls = 128;
  std::string source =
      "define internal i32 @helper(i32 %value) alwaysinline \"vela.runtime.helper\" {\n";
  auto operand = std::string("%value");
  for (std::size_t index = 0; index < kHelperInstructions; ++index) {
    const auto result = "%value" + std::to_string(index);
    source.append(result).append(" = add i32 ").append(operand).append(", 1\n");
    operand = result;
  }
  source += "ret i32 " + operand + "\n}\n";
  source += "define i32 @sequential(i32 %value) {\n";
  for (std::size_t index = 0; index < kSequentialCalls; ++index) {
    source += "%call" + std::to_string(index) + " = call i32 @helper(i32 %value)\n";
  }
  source.append("ret i32 %call").append(std::to_string(kSequentialCalls - 1)).append("\n}\n");
  source += R"(
define i32 @loop(i32 %count) {
entry:
  br label %body
body:
  %index = phi i32 [ 0, %entry ], [ %next, %body ]
  %value = call i32 @helper(i32 %index)
  %next = add i32 %index, 1
  %again = icmp ult i32 %next, %count
  br i1 %again, label %body, label %done
done:
  ret i32 %value
}
)";
  llvm::LLVMContext context;
  const auto module = test::ParseModule(source, context);
  ASSERT_NE(module, nullptr);
  BoundRuntimeHelperInlining(*module);
  EXPECT_FALSE(llvm::verifyModule(*module));
  std::size_t inlined = 0;
  std::size_t outlined = 0;
  for (const auto& instruction : llvm::instructions(module->getFunction("sequential"))) {
    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (call->getAttributes().hasFnAttr(llvm::Attribute::NoInline)) {
        ++outlined;
      } else {
        ++inlined;
      }
    }
  }
  EXPECT_GT(inlined, 0U);
  EXPECT_GT(outlined, 0U);
  EXPECT_EQ(inlined + outlined, kSequentialCalls);
  for (const auto& instruction : llvm::instructions(module->getFunction("loop"))) {
    if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      EXPECT_FALSE(call->getAttributes().hasFnAttr(llvm::Attribute::NoInline));
    }
  }
}

}  // namespace
}  // namespace vela::compiler::native
