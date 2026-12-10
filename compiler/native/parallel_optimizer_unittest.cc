#include "compiler/native/parallel_optimizer.h"

#include <atomic>
#include <cstdint>
#include <expected>
#include <string>

#include <gtest/gtest.h>

#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>

#include "compiler/test_support/native_pass_test_support.h"

namespace vela::compiler::native {
namespace {

constexpr auto kPartitionSource = R"(
@counter = internal global i32 0
@read_alias = alias i32 (), ptr @read
define internal i32 @read() {
  %value = load i32, ptr @counter
  ret i32 %value
}
define i32 @first() {
  store i32 42, ptr @counter
  %value = call i32 @read()
  ret i32 %value
}
define i32 @second() {
  %value = call i32 @read_alias()
  ret i32 %value
}
define i32 @third() {
  %value = call i32 @second()
  ret i32 %value
}
)";

TEST(ParallelOptimizerTest, IsolatesContextsAndRestoresSharedDefinitionsAndLinkage) {
  llvm::LLVMContext context;
  auto module = test::ParseModule(kPartitionSource, context);
  ASSERT_NE(module, nullptr);
  std::atomic<std::uint32_t> invocations = 0;
  const auto optimized = OptimizeModulePartitions(
      module, 4, [&](llvm::Module& partition) -> std::expected<void, std::string> {
        if (&partition.getContext() == &context) {
          return std::unexpected("partition borrowed the source context");
        }
        invocations.fetch_add(1);
        for (auto& function : partition) {
          if (!function.isDeclaration()) {
            function.addFnAttr("vela.partition.optimized");
          }
        }
        return {};
      });
  ASSERT_TRUE(optimized) << optimized.error();
  EXPECT_EQ(invocations.load(), 4U);
  EXPECT_FALSE(llvm::verifyModule(*module));
  const auto* counter = module->getGlobalVariable("counter", true);
  ASSERT_NE(counter, nullptr);
  EXPECT_TRUE(counter->hasInitializer());
  EXPECT_EQ(counter->getLinkage(), llvm::GlobalValue::InternalLinkage);
  const auto* reader = module->getFunction("read");
  ASSERT_NE(reader, nullptr);
  EXPECT_EQ(reader->getLinkage(), llvm::GlobalValue::InternalLinkage);
  EXPECT_NE(module->getNamedAlias("read_alias"), nullptr);
  for (const auto& function : *module) {
    EXPECT_FALSE(function.isDeclaration());
    EXPECT_TRUE(function.hasFnAttribute("vela.partition.optimized"));
  }
}

TEST(ParallelOptimizerTest, JoinsAllWorkersBeforeReturningAnOptimizationFailure) {
  llvm::LLVMContext context;
  auto module = test::ParseModule(kPartitionSource, context);
  ASSERT_NE(module, nullptr);
  std::atomic<std::uint32_t> invocations = 0;
  const auto optimized = OptimizeModulePartitions(
      module, 4, [&](llvm::Module& /*partition*/) -> std::expected<void, std::string> {
        invocations.fetch_add(1);
        return std::unexpected("partition optimization failed");
      });
  ASSERT_FALSE(optimized);
  EXPECT_EQ(optimized.error(), "partition optimization failed");
  EXPECT_EQ(invocations.load(), 4U);
}

TEST(ParallelOptimizerTest, ImportsTransitiveCalleesBeforeTheirCallersInSourceOrder) {
  llvm::LLVMContext context;
  auto module = test::ParseModule(R"(
define internal i32 @leaf() alwaysinline { ret i32 42 }
define internal i32 @middle() alwaysinline {
  %value = call i32 @leaf()
  ret i32 %value
}
define internal i32 @outer() alwaysinline {
  %value = call i32 @middle()
  ret i32 %value
}
define i32 @entry() {
  %value = call i32 @outer()
  ret i32 %value
}
)",
                                  context);
  ASSERT_NE(module, nullptr);
  const auto optimized = OptimizeModulePartitions(
      module, 4, [](llvm::Module& partition) -> std::expected<void, std::string> {
        for (const auto& function : partition) {
          for (const auto& instruction : llvm::instructions(function)) {
            const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            const auto* callee = call == nullptr ? nullptr : call->getCalledFunction();
            if (callee != nullptr && callee->isDeclaration()) {
              return std::unexpected("missing transitive definition: " + callee->getName().str());
            }
          }
        }
        return {};
      });
  ASSERT_TRUE(optimized) << optimized.error();
  EXPECT_FALSE(llvm::verifyModule(*module));
}

TEST(ParallelOptimizerTest, ImportsLoadedConstantsAndLeavesAddressOnlyFunctionsDeclared) {
  llvm::LLVMContext context;
  auto module = test::ParseModule(R"(
@addresses = internal constant [1 x ptr] [ptr @address_only]
@value = internal constant i32 42
declare void @publish(ptr)
define i32 @entry() {
  call void @publish(ptr @addresses)
  %result = load i32, ptr @value
  ret i32 %result
}
define internal i32 @address_only() {
  %result = load i32, ptr @value
  ret i32 %result
}
)",
                                  context);
  ASSERT_NE(module, nullptr);
  const auto optimized = OptimizeModulePartitions(
      module, 2, [](llvm::Module& partition) -> std::expected<void, std::string> {
        EXPECT_TRUE(partition.getGlobalVariable("value", true)->hasInitializer());
        if (!partition.getFunction("entry")->isDeclaration()) {
          EXPECT_TRUE(partition.getFunction("address_only")->isDeclaration());
        }
        return {};
      });
  ASSERT_TRUE(optimized) << optimized.error();
  EXPECT_FALSE(llvm::verifyModule(*module));
  EXPECT_TRUE(module->getGlobalVariable("addresses", true)->hasInitializer());
  EXPECT_FALSE(module->getFunction("address_only")->isDeclaration());
}

TEST(ParallelOptimizerTest, ImportsAccessorsStoredInLocalDescriptors) {
  llvm::LLVMContext context;
  auto module = test::ParseModule(R"(
define internal i32 @read(ptr %value) {
  %result = load i32, ptr %value
  ret i32 %result
}
define internal void @write(ptr %value, i32 %replacement) {
  store i32 %replacement, ptr %value
  ret void
}
define internal i32 @invoke(ptr %descriptor, ptr %value) alwaysinline {
  %target = load ptr, ptr %descriptor
  %result = call i32 %target(ptr %value)
  ret i32 %result
}
define i32 @entry(ptr %value) {
  %descriptor = alloca [2 x ptr]
  store ptr @read, ptr %descriptor
  %writer = getelementptr [2 x ptr], ptr %descriptor, i64 0, i64 1
  store ptr @write, ptr %writer
  %result = call i32 @invoke(ptr %descriptor, ptr %value)
  ret i32 %result
}
)",
                                  context);
  ASSERT_NE(module, nullptr);
  const auto optimized = OptimizeModulePartitions(
      module, 4, [](llvm::Module& partition) -> std::expected<void, std::string> {
        if (!partition.getFunction("entry")->isDeclaration()) {
          EXPECT_FALSE(partition.getFunction("read")->isDeclaration());
          EXPECT_FALSE(partition.getFunction("write")->isDeclaration());
          EXPECT_FALSE(partition.getFunction("invoke")->isDeclaration());
        }
        return {};
      });
  ASSERT_TRUE(optimized) << optimized.error();
  EXPECT_FALSE(llvm::verifyModule(*module));
}

TEST(ParallelOptimizerTest, ATrivialModuleUsesOneTask) {
  llvm::LLVMContext context;
  auto module = test::ParseModule("define i32 @answer() { ret i32 42 }", context);
  ASSERT_NE(module, nullptr);
  std::uint32_t invocations = 0;
  const auto optimized = OptimizeModulePartitions(
      module, 0, [&](llvm::Module& partition) -> std::expected<void, std::string> {
        ++invocations;
        EXPECT_EQ(&partition.getContext(), &context);
        return {};
      });
  ASSERT_TRUE(optimized) << optimized.error();
  EXPECT_EQ(invocations, 1U);
}

}  // namespace
}  // namespace vela::compiler::native
