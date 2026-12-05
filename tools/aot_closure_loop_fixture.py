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
  if (mode == 9) {
    const box = ReferenceArgument(value: 21);
    return addReferences(box, box);
  }
  if (mode == 10) {
    return addReferences(ReferenceArgument(value: 20), ReferenceArgument(value: 22));
  }
  if (mode == 11) {
    const invoke = (reader: () => int): int => { collect(); return reader(); };
    return invoke(makeNullaryReader(0));
  }
  if (mode == 12) {
    const others = [ReferenceArgument(value: 22)];
    return addReferences(ReferenceArgument(value: 20), others[0]);
  }
  return pipeline([2, 9223372036854775807, 9], 7);
}

export func readCalls(): int { return read(); }

external func collect(): void;
class ReferenceArgument { value: int; }
func addReferences(box: ReferenceArgument, other: ReferenceArgument): int {
  collect();
  return box.value + other.value;
}
export func privateCapture(mode: int): int {
  let total = 0;
  if (mode == 2 || mode == 3) {
    const values: int[] = [];
    for (let index = 0; index < 1537; index++) { values.push(1); }
    values.push(mode == 2 ? 9223372036854775807 : -100);
    try { values.forEach(value => { total += value; }); }
    catch (error: Error) { collect(); return total; }
    collect();
    return total;
  }
  if (mode == 0) {
    [1, 2, 3].forEach(value => { total += value; });
    [4, 5].forEach(value => { total += value; });
    collect();
    return total;
  }
  try { [1, 9223372036854775807].forEach(value => { total += value; }); }
  catch (error: Error) { collect(); return total; }
  return -1;
}

export func privateReferenceCapture(): string {
  let text = 'start';
  [1, 2, 3].forEach(value => { text = '${text}${value}'; collect(); });
  collect();
  return text;
}

class Replacement {
  value: int;
  read(): int { return this.value; }
}
class Holder { value: Replacement; }
let published: Replacement? = null;
func replaceHolder(holder: Holder): void { holder.value = Replacement(value: 42); }
export func replacedBorrowedReference(): int {
  const previous = Replacement(value: 1);
  published = previous;
  const holder = Holder(value: previous);
  replaceHolder(holder);
  return holder.value == previous ? 0 : holder.value.value;
}

let nullaryTotal = 0;
func plainNullaryReader(): int { return 42; }
export func makeNullaryReader(mode: int): () => int {
  const holder = Replacement(value: 40);
  if (mode == 0) { return () => holder.value + 2; }
  if (mode == 1) {
    return () => { collect(); nullaryTotal++; return holder.value + nullaryTotal; };
  }
  if (mode == 3) { return () => holder.value + 3; }
  if (mode == 4) { return () => holder.value + 4; }
  if (mode == 5) { return () => holder.value + 5; }
  if (mode == 6) { return () => holder.value + 6; }
  if (mode == 7) { return () => holder.value + 7; }
  if (mode == 8) { return () => holder.value + 8; }
  if (mode == 9) { return () => holder.value + 9; }
  if (mode == 10) { return () => holder.value + 10; }
  if (mode == 11) { return () => holder.value + 11; }
  if (mode == 12) { return plainNullaryReader; }
  if (mode == 13) { return holder.read; }
  return () => { nullaryTotal++; let zero = 0; return holder.value / zero; };
}
export func invokeNullaryReader(reader: () => int): int {
  const readers: (() => int)[] = [reader];
  const retained = Replacement(value: 73);
  const invoke = (operation: () => int): int => operation();
  try { const result = invoke(readers[0]); return result + retained.value; }
  catch (error: Error) { collect(); return retained.value + nullaryTotal; }
}
export func readNullaryTotal(): int { return nullaryTotal; }
"""

HOST_TESTS = r'''
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <utility>
#include <memory>
#include <gtest/gtest.h>
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/strings/string.h"
#include "runtime/value/value.h"

extern "C" const vela::runtime::NativeImage* CLOSURE_LOOP_IMAGE() noexcept;

static void CollectCapture(vela::runtime::NativeContext& context) noexcept {
  context.isolate().heap().Collect();
}

class ClosureLoopAotTest : public testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(isolate.RegisterNative(
        vela::runtime::NativeFunction::Bind<CollectCapture>("collect")));
    instance = vela::runtime::NativeInstance::Instantiate(isolate, *CLOSURE_LOOP_IMAGE());
    ASSERT_TRUE(instance) << instance.error().message;
  }

  vela::runtime::Isolate isolate{1};
  std::expected<std::unique_ptr<vela::runtime::NativeInstance>,
                vela::runtime::NativeInstantiationError> instance;
};

TEST_F(ClosureLoopAotTest, PreservesSignedRemaindersCapturesAndObservation) {
  using vela::ExecutionStatus;
  using vela::runtime::ExecuteNativeFunction;
  using vela::runtime::Value;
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

TEST_F(ClosureLoopAotTest, PrivateCaptureLocationsSurviveCollectionAndFailure) {
  using vela::runtime::ExecuteNativeFunction;
  using vela::runtime::Value;
  const auto capture = (*instance)->FindFunction("privateCapture");
  const auto reference = (*instance)->FindFunction("privateReferenceCapture");
  const auto replaced = (*instance)->FindFunction("replacedBorrowedReference");
  ASSERT_TRUE(capture);
  ASSERT_TRUE(reference);
  ASSERT_TRUE(replaced);
  for (const auto& [mode, expected] : std::array{
           std::pair{0, 15}, std::pair{1, 1}, std::pair{2, 1537}, std::pair{3, 1437}}) {
    const std::array arguments{Value::Integer(mode)};
    const auto result = ExecuteNativeFunction(**instance, *capture, arguments);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), expected);
  }
  const auto result = ExecuteNativeFunction(**instance, *reference);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  ASSERT_TRUE(result.value.IsString());
  EXPECT_EQ(result.value.AsString()->value(), "start123");
  const auto updated = ExecuteNativeFunction(**instance, *replaced);
  ASSERT_TRUE(updated.Succeeded()) << updated.message;
  EXPECT_EQ(updated.value.AsInteger(), 42);
}

TEST_F(ClosureLoopAotTest, BorrowedReferenceArgumentsKeepAliasesAndRootsAcrossCollection) {
  using vela::runtime::ExecuteNativeFunction;
  using vela::runtime::Value;
  const auto calculate = (*instance)->FindFunction("calculate");
  ASSERT_TRUE(calculate);
  for (const auto mode : std::array{9, 10, 11, 12}) {
    SCOPED_TRACE(mode);
    const std::array arguments{Value::Integer(mode)};
    const auto result = ExecuteNativeFunction(**instance, *calculate, arguments);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
  }
}

TEST_F(ClosureLoopAotTest, IndirectNullaryReadsRetainRootsAndTheirOriginAcrossInstancesAndFailures) {
  using vela::runtime::ExecuteNativeFunction;
  using vela::runtime::Value;
  const auto& origin = instance;
  const auto caller =
      vela::runtime::NativeInstance::Instantiate(isolate, *CLOSURE_LOOP_IMAGE());
  ASSERT_TRUE(caller) << caller.error().message;
  const auto make = (*origin)->FindFunction("makeNullaryReader");
  const auto invoke = (*caller)->FindFunction("invokeNullaryReader");
  const auto total = (*origin)->FindFunction("readNullaryTotal");
  ASSERT_TRUE(make);
  ASSERT_TRUE(invoke);
  ASSERT_TRUE(total);
  for (const auto& [mode, expected] :
       std::array{std::pair{0, 115}, std::pair{1, 114}, std::pair{2, 73}}) {
    SCOPED_TRACE(mode);
    const std::array input{Value::Integer(mode)};
    const auto made = ExecuteNativeFunction(**origin, *make, input);
    ASSERT_TRUE(made.Succeeded()) << made.message;
    const std::array arguments{made.value};
    const vela::runtime::RootRange roots(isolate.heap(), arguments.data(), arguments.size());
    isolate.heap().Collect();
    const auto foreign = ExecuteNativeFunction(**caller, *invoke, arguments);
    ASSERT_TRUE(foreign.Succeeded()) << foreign.message;
    EXPECT_EQ(foreign.value.AsInteger(), expected);
    const auto local = ExecuteNativeFunction(**origin, *invoke, arguments);
    ASSERT_TRUE(local.Succeeded()) << local.message;
    EXPECT_EQ(local.value.AsInteger(), mode == 2 ? 77 : expected + mode);
  }
  const auto origin_total = ExecuteNativeFunction(**origin, *total);
  const auto caller_total = ExecuteNativeFunction(**caller, *total);
  ASSERT_TRUE(origin_total.Succeeded()) << origin_total.message;
  ASSERT_TRUE(caller_total.Succeeded()) << caller_total.message;
  EXPECT_EQ(origin_total.value.AsInteger(), 4);
  EXPECT_EQ(caller_total.value.AsInteger(), 0);
  // 超过小候选预算仍走同一调用语义；普通函数及绑定方法不能误入闭包 typed 体。
  for (std::int64_t mode = 3; mode < 14; ++mode) {
    SCOPED_TRACE(mode);
    const std::array input{Value::Integer(mode)};
    const auto made = ExecuteNativeFunction(**origin, *make, input);
    ASSERT_TRUE(made.Succeeded()) << made.message;
    const std::array arguments{made.value};
    const vela::runtime::RootRange roots(isolate.heap(), arguments.data(), arguments.size());
    isolate.heap().Collect();
    auto expected = 113 + mode;
    if (mode == 12) { expected = 115; }
    if (mode == 13) { expected = 113; }
    for (auto* instance : std::array{origin->get(), caller->get()}) {
      const auto result = ExecuteNativeFunction(*instance, *invoke, arguments);
      ASSERT_TRUE(result.Succeeded()) << result.message;
      EXPECT_EQ(result.value.AsInteger(), expected);
    }
  }
}
'''
