"""Typed integer async returns keep fresh Future identity and failure contracts."""

SOURCE = """export async func calculate(value: int): Future<int> { return value; }
export async func zero(): Future<int> { return 42; }
export async func divide(value: int): Future<int> { return 42 / value; }
"""

HOST_TESTS = r'''
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <gtest/gtest.h>
#include "base/execution_limits.h"
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/async/future_operations.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/value.h"

extern "C" const vela::runtime::NativeImage* INTEGER_FUTURE_IMAGE() noexcept;

TEST(IntegerFutureAotTest, KeepsFreshIdentitySignedPayloadsAndTypeMetadataUnderGc) {
  using namespace vela::runtime;
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_FUTURE_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  const auto entry = (*instance)->FindFunction("calculate");
  ASSERT_TRUE(entry);
  auto& heap = isolate.heap();
  std::array roots{Value::Null(), Value::Null()};
  const RootRange root(heap, roots.data(), roots.size());
  const auto& description = (*instance)->image().function(*entry);
  const auto& type = (*instance)->layouts().types[description.result_type];
  constexpr std::array<std::int64_t, 5> kValues{
      std::numeric_limits<std::int64_t>::min(), -1, 0, 1,
      std::numeric_limits<std::int64_t>::max()};
  for (const auto value : kValues) {
    const std::array arguments{Value::Integer(value)};
    for (auto& slot : roots) {
      const auto result = ExecuteNativeFunction(**instance, *entry, arguments);
      ASSERT_TRUE(result.Succeeded()) << result.message;
      slot = result.value;
      ASSERT_NE(AsFuture(slot), nullptr);
    }
    EXPECT_NE(roots[0].AsObject(), roots[1].AsObject());
    heap.Collect();
    for (const auto slot : roots) {
      EXPECT_TRUE(Heap::IsValueOfType(slot, type));
      const auto result = AsFuture(slot)->succeeded_value();
      ASSERT_TRUE(result);
      ASSERT_TRUE(result->IsInteger());
      EXPECT_EQ(result->AsInteger(), value);
    }
  }
}

TEST(IntegerFutureAotTest, PreservesAllocationFailureAndRetry) {
  using namespace vela::runtime;
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_FUTURE_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  const auto entry = (*instance)->FindFunction("calculate");
  ASSERT_TRUE(entry);
  const std::array arguments{Value::Integer(42)};
  const auto run = [&] { return ExecuteNativeFunction(**instance, *entry, arguments); };
  auto& heap = isolate.heap();
  heap.Collect();
  heap.SetAllocationLimit(heap.allocated_bytes());
  const auto failed = run();
  EXPECT_EQ(failed.status, vela::ExecutionStatus::OutOfMemory);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  const auto retried = run();
  ASSERT_TRUE(retried.Succeeded()) << retried.message;
  ASSERT_NE(AsFuture(retried.value), nullptr);
  EXPECT_EQ(AsFuture(retried.value)->succeeded_value()->AsInteger(), 42);
}

TEST(IntegerFutureAotTest, NullaryResultsKeepArgumentChecksAndStackBudgets) {
  using namespace vela::runtime;
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_FUTURE_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  const auto entry = (*instance)->FindFunction("zero");
  ASSERT_TRUE(entry);
  const auto& function = (*instance)->image().function(*entry);
  ASSERT_NE(function.nullary_entry, nullptr);
  NativeExecution execution(**instance);
  const std::array unexpected{EncodeNativeValue(Value::Integer(7))};
  const auto rejected = InvokeNativeTarget(execution, function, unexpected);
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error(), vela::ExecutionStatus::InvalidEntry);
  std::array<NativeTraceFrame, vela::kMaxCallFrames> frames;
  for (auto& frame : frames) { execution.MaterializeFrame(frame, *entry); }
  const auto overflow = InvokeNativeTarget(execution, function, {});
  ASSERT_FALSE(overflow);
  EXPECT_EQ(overflow.error(), vela::ExecutionStatus::StackOverflow);
  EXPECT_EQ(execution.current_frame(), &frames.back());
  while (execution.current_frame() != nullptr) { execution.Exit(); }
  const auto result = InvokeNativeTarget(execution, function, {});
  ASSERT_TRUE(result);
  ASSERT_NE(AsFuture(*result), nullptr);
  EXPECT_EQ(AsFuture(*result)->succeeded_value()->AsInteger(), 42);
  EXPECT_EQ(execution.current_frame(), nullptr);
}

TEST(IntegerFutureAotTest, InlinedEagerFailuresKeepTheirSourceFrameUnderGc) {
  using namespace vela::runtime;
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_FUTURE_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  const auto entry = (*instance)->FindFunction("divide");
  ASSERT_TRUE(entry);
  const std::array arguments{Value::Integer(0)};
  const auto result = ExecuteNativeFunction(**instance, *entry, arguments);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  auto value = result.value;
  const RootRange root(isolate.heap(), &value, 1);
  auto* future = AsFuture(value);
  ASSERT_NE(future, nullptr);
  future->MarkObserved();
  isolate.heap().Collect();
  const auto diagnostic = future->error_diagnostic();
  ASSERT_TRUE(diagnostic);
  EXPECT_EQ(diagnostic->status, vela::ExecutionStatus::DivisionByZero);
  ASSERT_FALSE(diagnostic->stack_trace.empty());
  const auto& frame = diagnostic->stack_trace.front();
  EXPECT_EQ(frame.function, "divide");
  EXPECT_GT(frame.line, 0U);
}
'''
