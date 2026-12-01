"""Stateful closure traversal through an independently linked AOT image."""

SOURCE = """let read: () => int = () => -1;

func accumulator(start: int): (int) => int {
  let current = start;
  let calls = 0;
  read = () => calls;
  return (value: int): int => {
    calls += 1;
    const sum = current + value;
    current = sum % 65521;
    return current;
  };
}

func pipeline(values: int[], start: int): int {
  const next = accumulator(start);
  const mapped = values.map(value => next(value));
  return mapped.reduce((total, value) => total + value, 0);
}

func select(add: bool, seed: int): (int) => int {
  if (add) { return value => seed + value; }
  return value => seed - value;
}

func selected(add: bool): int {
  const next = select(add, 10);
  const values = [1, 2].map(value => next(value));
  return values[0] + values[1];
}

export func calculate(mode: int): int {
  if (mode == 0) { const empty: int[] = []; return pipeline(empty, 7); }
  if (mode == 1) { return pipeline([1, 65513, 65520, 65521, 65522, 131042, 3], 7); }
  if (mode == 2) { return pipeline([-65523, 12, -131043, 131041, 131042, 0], -2); }
  if (mode == 3) { return pipeline([-9223372036854775807 - 1, 9223372036854775807], 0); }
  if (mode == 4) { return selected(true); }
  if (mode == 5) { return selected(false); }
  if (mode == 6) {
    const values: int[] = [];
    for (let index = 0; index < 2050; index++) { values.push(index); }
    return pipeline(values, 7);
  }
  if (mode == 7) {
    const values = [1, 2];
    return values.map(value => { values.push(value); return value; })[0];
  }
  return pipeline([2, 9223372036854775807, 9], 7);
}

export func readCalls(): int { return read(); }
"""

HOST_TESTS = r'''
#include <array>
#include <cstddef>
#include <cstdint>
#include <gtest/gtest.h>
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/value.h"

extern "C" const vela::runtime::NativeImage* CLOSURE_LOOP_IMAGE() noexcept;

TEST(ClosureLoopAotTest, PreservesSignedRemaindersCapturesAndObservation) {
  using vela::ExecutionStatus;
  using vela::runtime::ExecuteNativeFunction;
  using vela::runtime::Value;
  vela::runtime::Isolate isolate(1);
  const auto instance =
      vela::runtime::NativeInstance::Instantiate(isolate, *CLOSURE_LOOP_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  const auto calculate = (*instance)->FindFunction("calculate");
  const auto read = (*instance)->FindFunction("readCalls");
  ASSERT_TRUE(calculate);
  ASSERT_TRUE(read);
  const auto run = [&](std::int64_t mode) {
    const std::array arguments{Value::Integer(mode)};
    return ExecuteNativeFunction(**instance, *calculate, arguments);
  };
  std::int64_t current = 7;
  std::int64_t total = 0;
  for (std::int64_t index = 0; index < 2050; ++index) {
    current = (current + index) % 65521;
    total += current;
  }
  const std::array<std::int64_t, 7> expected{0, 131051, -65492, 7447, 23, 17, total};
  for (std::size_t mode = 0; mode < expected.size(); ++mode) {
    SCOPED_TRACE(mode);
    const auto result = run(static_cast<std::int64_t>(mode));
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), expected[mode]);
  }
  EXPECT_EQ(run(7).status, ExecutionStatus::ConcurrentModification);
  const auto failure = run(8);
  EXPECT_EQ(failure.status, ExecutionStatus::IntegerOverflow);
  ASSERT_GE(failure.stack_trace.size(), 3U);
  EXPECT_EQ(failure.stack_trace[0].line, 9U);
  EXPECT_EQ(failure.stack_trace[1].line, 17U);
  EXPECT_EQ(failure.stack_trace[2].function, "pipeline");
  isolate.heap().Collect();
  const auto calls = ExecuteNativeFunction(**instance, *read);
  ASSERT_TRUE(calls.Succeeded()) << calls.message;
  EXPECT_EQ(calls.value.AsInteger(), 2);

  bool observed = false;
  ASSERT_TRUE(isolate.native_control().ScheduleSafepoint([&] {
    observed = true;
    isolate.heap().Collect();
  }));
  const auto repeated = run(6);
  ASSERT_TRUE(repeated.Succeeded()) << repeated.message;
  EXPECT_TRUE(observed);
  EXPECT_EQ(repeated.value.AsInteger(), total);
  isolate.native_control().RequestStop();
  EXPECT_EQ(run(6).status, ExecutionStatus::ExecutionStopped);
}
'''
