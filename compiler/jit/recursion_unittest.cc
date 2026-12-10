#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "base/execution_limits.h"
#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/jit/compiler.h"
#include "compiler/jit/source_compiler.h"
#include "compiler/jit/test_support.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_stack.h"
#include "runtime/value/value.h"

namespace vela::compiler::jit {
namespace {

void CollectSegmentValue(runtime::NativeContext& context, std::string_view text) noexcept {
  context.isolate().heap().Collect();
  EXPECT_FALSE(text.empty());
}

void StopSegmentExecution(runtime::NativeContext& context) noexcept {
  context.isolate().native_control().RequestStop();
}

std::int64_t ReenterSegmentExecution(runtime::NativeContext& context) noexcept {
  auto* execution = context.isolate().native_control().state().host_execution;
  EXPECT_NE(execution, nullptr);
  if (execution == nullptr) {
    return 0;
  }
  auto& instance = execution->instance();
  const auto function = instance.FindFunction("answer");
  EXPECT_TRUE(function);
  if (!function) {
    return 0;
  }
  const auto result = runtime::ExecuteNativeFunction(instance, *function);
  EXPECT_TRUE(result.Succeeded()) << result.message;
  return result.Succeeded() ? result.value.AsInteger() : 0;
}

constexpr auto kSegmentedComputedSource = R"(
external func keep(value: string): void;
external func reenter(): int;
external func stop(): void;
class Shared {
  signal value: int = 1;
  signal failing: bool = false;
  signal stopping: bool = false;
}
class Token { value: int; text: string; }
const shared = Shared();
let bodies = 0;
class Node {
  const previous: Node?;
  const ordinal: int;
  computed total: int {
    bodies++;
    const token = Token(value: shared.value, text: 'kept:${shared.value}:${this.ordinal}');
    const previous = this.previous;
    if (previous == null) {
      if (shared.stopping) { stop(); while (true) { bodies++; } }
      if (shared.failing) { throw Error(message: 'deep failure'); }
      if (reenter() != 42) { return -10000; }
    }
    const total = previous == null ? 0 : previous.total;
    keep(token.text);
    if (token.text != 'kept:${shared.value}:${this.ordinal}') { return -100000; }
    return total + token.value;
  }
}
let root = Node(previous: null, ordinal: 0);
export func setup(): int {
  root = Node(previous: null, ordinal: 0);
  for (let index = 1; index < 512; index++) { root = Node(previous: root, ordinal: index); }
  return 42;
}
export func exercise(): int {
  bodies = 0;
  for (let round = 1; round <= 3; round++) {
    Reactive.update(() => { shared.value = round; });
    if (root.total != 512 * round) { return -1; }
  }
  return bodies == 1536 ? 42 : -2;
}
export func fail(): int {
  bodies = 0;
  Reactive.update(() => { shared.failing = true; shared.value = 7; });
  return root.total;
}
export func recover(): int {
  bodies = 0;
  Reactive.update(() => { shared.failing = false; shared.value = 1; });
  return root.total == 512 && bodies == 512 ? 42 : -1;
}
export func stopped(): int {
  Reactive.update(() => { shared.stopping = true; });
  return root.total;
}
export func answer(): int {
  const token = Token(value: 42, text: 'answer'); keep(token.text); return token.value;
}
)";

struct SegmentInvocation final {
  runtime::NativeExecution* execution;
  std::uint32_t function;
  std::uintptr_t original_limit;
  std::expected<runtime::Value, ExecutionStatus> result =
      std::unexpected(ExecutionStatus::NativeFailure);
};

std::uint8_t InvokeSegmentFunction(void* argument, runtime::NativeExecution* context) noexcept {
  auto& invocation = *static_cast<SegmentInvocation*>(argument);
  auto& execution = *context;
  EXPECT_NE(context, invocation.execution);
  EXPECT_NE(execution.stack_limit(), invocation.original_limit);
  EXPECT_EQ(invocation.execution->stack_limit(), invocation.original_limit);
  invocation.result = runtime::InvokeNativeFunction(execution, invocation.function);
  return runtime::ToNativeStatus(invocation.result ? ExecutionStatus::Returned
                                                   : invocation.result.error());
}

class RecursiveCallTest
    : public testing::TestWithParam<std::tuple<NativeProgramMode, NativeCodeTier>> {
 protected:
  void Load(const std::string& source) {
    auto compiler = Compiler::Create();
    ASSERT_TRUE(compiler);
    const auto [mode, tier] = GetParam();
    if (mode == NativeProgramMode::Closed) {
      const auto compiled = CompileSource(
          **compiler, source,
          {.diagnostics = {}, .compilation = {.tier = tier}, .reflection = {}, .imports = {}});
      ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
      auto instance = runtime::NativeInstance::Instantiate(isolate_, compiled.code.image);
      ASSERT_TRUE(instance);
      closed_instance_ = std::move(*instance);
    } else {
      const auto compiled = test::CompileText(**compiler, source, tier);
      ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
      ASSERT_TRUE(test::PublishImage(isolate_, compiled->image));
    }
  }

  runtime::NativeInstance BorrowInstance() {
    return runtime::NativeInstance::Borrow(closed_instance_ != nullptr
                                               ? *closed_instance_->state().front().AsObject()
                                               : isolate_.native_dispatch().current_state());
  }
  runtime::Isolate& isolate() { return isolate_; }

  void LoadSegmentedSource() {
    ASSERT_TRUE(
        isolate_.RegisterNative(runtime::NativeFunction::Bind<CollectSegmentValue>("keep")));
    ASSERT_TRUE(
        isolate_.RegisterNative(runtime::NativeFunction::Bind<ReenterSegmentExecution>("reenter")));
    ASSERT_TRUE(
        isolate_.RegisterNative(runtime::NativeFunction::Bind<StopSegmentExecution>("stop")));
    Load(kSegmentedComputedSource);
  }

 private:
  runtime::Isolate isolate_{1};
  std::unique_ptr<runtime::NativeInstance> closed_instance_;
};

void MaterializeOuterFrames(runtime::NativeExecution& execution,
                            std::uint32_t function,
                            std::span<runtime::NativeTraceFrame> frames) {
  // 帧存储由调用方持有，退出这些帧后才能销毁。
  for (auto& frame : frames) {
    execution.MaterializeFrame(frame, function);
  }
}

void ExitAllFrames(runtime::NativeExecution& execution) {
  while (execution.current_frame() != nullptr) {
    execution.Exit();
  }
}

TEST_P(RecursiveCallTest, EarlyReturnsPreserveRecursiveFailuresAndInstanceReuse) {
  ASSERT_NO_FATAL_FAILURE(Load(R"(
export func fibonacci(value: int): int {
  if (value < 2) { return value; }
  return fibonacci(value - 1) + fibonacci(value - 2);
}
func divide(depth: int, divisor: int): int {
  if (depth == 0) { return 84 / divisor; }
  return divide(depth - 1, divisor);
}
export func fail(depth: int): int { return divide(depth, 0); }
export func caught(): int {
  try { return divide(3, 0); }
  catch (error: Error) { return error.code == 'DivisionByZero' ? fibonacci(10) : 0; }
}
export func overflow(depth: int): int {
  if (depth == 0) { return 9223372036854775807; }
  return overflow(depth - 1) + 1;
}
)"));
  auto instance = BorrowInstance();
  const auto fail = instance.FindFunction("fail");
  const auto caught = instance.FindFunction("caught");
  const auto fibonacci = instance.FindFunction("fibonacci");
  const auto overflow = instance.FindFunction("overflow");
  if (!fail || !caught || !fibonacci || !overflow) {
    FAIL() << "missing recursion entry";
  }
  for (const std::int64_t depth : {0, 3, 4, 7, 8}) {
    const std::array arguments{runtime::Value::Integer(depth)};
    const auto failed = runtime::ExecuteNativeFunction(instance, *fail, arguments);
    EXPECT_EQ(failed.status, ExecutionStatus::DivisionByZero);
    const auto recursive_frames = static_cast<std::size_t>(depth) + 1;
    ASSERT_EQ(failed.stack_trace.size(), recursive_frames + 1);
    for (std::size_t index = 0; index < recursive_frames; ++index) {
      EXPECT_EQ(failed.stack_trace.at(index).function, "divide");
    }
    EXPECT_EQ(failed.stack_trace.back().function, "fail");
  }
  const auto handled = runtime::ExecuteNativeFunction(instance, *caught);
  ASSERT_TRUE(handled.Succeeded());
  EXPECT_EQ(handled.value.AsInteger(), 55);
  runtime::NativeExecution execution(instance);
  const std::array depth{runtime::Value::Integer(3)};
  const auto exceeded = runtime::InvokeNativeFunction(execution, *overflow, depth);
  ASSERT_FALSE(exceeded);
  EXPECT_EQ(exceeded.error(), ExecutionStatus::IntegerOverflow);
  const auto overflow_trace = runtime::ExecuteNativeFunction(instance, *overflow, depth);
  EXPECT_EQ(overflow_trace.status, ExecutionStatus::IntegerOverflow);
  ASSERT_EQ(overflow_trace.stack_trace.size(), 3U);
  for (const auto& frame : overflow_trace.stack_trace) {
    EXPECT_EQ(frame.function, "overflow");
  }
  for (const auto [input, expected] : {std::pair{-1, -1}, {0, 0}, {1, 1}, {2, 1}, {10, 55}}) {
    const std::array arguments{runtime::Value::Integer(input)};
    const auto result = runtime::InvokeNativeFunction(execution, *fibonacci, arguments);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->AsInteger(), expected);
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
}

TEST_P(RecursiveCallTest, EarlyReturnsAndInlinedCallsKeepTheExactDepthLimit) {
  ASSERT_NO_FATAL_FAILURE(Load(R"(
func leaf(value: int): int { return value + 1; }
export func descend(depth: int): int {
  if (depth == 0) { return 42; }
  return descend(depth - 1);
}
export func throughLeaf(): int { return leaf(41); }
export func throughLoop(count: int): int {
  let result = 0;
  for (let index = 0; index < count; index++) { result = leaf(result); }
  return result;
}
)"));
  auto instance = BorrowInstance();
  const auto descend = instance.FindFunction("descend");
  const auto through_leaf = instance.FindFunction("throughLeaf");
  const auto through_loop = instance.FindFunction("throughLoop");
  if (!descend || !through_leaf || !through_loop) {
    FAIL() << "missing stack depth entry";
  }
  for (const std::size_t remaining : {1U, 3U, 4U, 5U, 8U}) {
    runtime::NativeExecution execution(instance);
    std::vector<runtime::NativeTraceFrame> outer(kMaxCallFrames - remaining);
    MaterializeOuterFrames(execution, *descend, outer);
    const auto fitting_depth = static_cast<std::int64_t>(remaining - 1);
    const std::array fitting{runtime::Value::Integer(fitting_depth)};
    const auto returned = runtime::InvokeNativeFunction(execution, *descend, fitting);
    ASSERT_TRUE(returned);
    EXPECT_EQ(returned->AsInteger(), 42);
    for (const auto depth : {remaining, remaining + 1}) {
      const std::array arguments{runtime::Value::Integer(static_cast<std::int64_t>(depth))};
      const auto exceeded = runtime::InvokeNativeFunction(execution, *descend, arguments);
      ASSERT_FALSE(exceeded);
      EXPECT_EQ(exceeded.error(), ExecutionStatus::StackOverflow);
      EXPECT_EQ(execution.current_frame(), &outer.back());
    }
    if (remaining == 1) {
      const auto leaf_exceeded = runtime::InvokeNativeFunction(execution, *through_leaf);
      ASSERT_FALSE(leaf_exceeded);
      EXPECT_EQ(leaf_exceeded.error(), ExecutionStatus::StackOverflow);
      EXPECT_EQ(execution.current_frame(), &outer.back());
    }
    const std::array empty{runtime::Value::Integer(0)};
    const auto empty_loop = runtime::InvokeNativeFunction(execution, *through_loop, empty);
    ASSERT_TRUE(empty_loop);
    EXPECT_EQ(empty_loop->AsInteger(), 0);
    const std::array iterations{runtime::Value::Integer(4096)};
    const auto loop_result = runtime::InvokeNativeFunction(execution, *through_loop, iterations);
    if (remaining == 1) {
      ASSERT_FALSE(loop_result);
      EXPECT_EQ(loop_result.error(), ExecutionStatus::StackOverflow);
    } else {
      ASSERT_TRUE(loop_result);
      EXPECT_EQ(loop_result->AsInteger(), 4096);
    }
    EXPECT_EQ(execution.current_frame(), &outer.back());
    ExitAllFrames(execution);
    const std::array zero{runtime::Value::Integer(0)};
    const auto reused = runtime::InvokeNativeFunction(execution, *descend, zero);
    ASSERT_TRUE(reused);
    EXPECT_EQ(reused->AsInteger(), 42);
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
}

TEST_P(RecursiveCallTest, ScalarFieldMethodsCheckDepthBeforeMutatingTheReceiver) {
  ASSERT_NO_FATAL_FAILURE(Load(R"(
class Counter {
  value: int = 0;
  increment(): int { this.value++; return this.value; }
}
const counter = Counter();
export func setup(): int { counter.value = 0; return 42; }
export func state(): int { return counter.value; }
export func run(): int {
  let result = 0;
  for (let index = 0; index < 2; index++) { result = counter.increment(); }
  return result;
}
)"));
  auto instance = BorrowInstance();
  const auto setup = instance.FindFunction("setup");
  const auto state = instance.FindFunction("state");
  const auto run = instance.FindFunction("run");
  ASSERT_TRUE(setup);
  ASSERT_TRUE(state);
  ASSERT_TRUE(run);
  for (const std::size_t remaining : {1U, 2U}) {
    ASSERT_TRUE(runtime::ExecuteNativeFunction(instance, *setup).Succeeded());
    runtime::NativeExecution execution(instance);
    std::vector<runtime::NativeTraceFrame> outer(kMaxCallFrames - remaining);
    MaterializeOuterFrames(execution, *run, outer);
    const auto result = runtime::InvokeNativeFunction(execution, *run);
    if (remaining == 1) {
      ASSERT_FALSE(result);
      EXPECT_EQ(result.error(), ExecutionStatus::StackOverflow);
    } else {
      ASSERT_TRUE(result);
      EXPECT_EQ(result->AsInteger(), 2);
    }
    EXPECT_EQ(execution.current_frame(), &outer.back());
    ExitAllFrames(execution);
    const auto current = runtime::InvokeNativeFunction(execution, *state);
    ASSERT_TRUE(current);
    EXPECT_EQ(current->AsInteger(), remaining == 1 ? 0 : 2);
  }
}

TEST_P(RecursiveCallTest, IntegerSortOrdersRetainComparatorDepthForNontrivialInputs) {
  ASSERT_NO_FATAL_FAILURE(Load(R"(
export func sorted(count: int): int {
  const values = [2, 1].slice(0, count);
  values.sort((a, b) => a < b ? -1 : (a > b ? 1 : 0));
  return values.length == 2 ? values[0] + values[1] : values.length;
}
)"));
  auto instance = BorrowInstance();
  const auto sorted = instance.FindFunction("sorted");
  ASSERT_TRUE(sorted);
  for (const std::size_t remaining : {1U, 2U}) {
    runtime::NativeExecution execution(instance);
    std::vector<runtime::NativeTraceFrame> outer(kMaxCallFrames - remaining);
    MaterializeOuterFrames(execution, *sorted, outer);
    for (const std::int64_t count : {0, 1, 2}) {
      const std::array arguments{runtime::Value::Integer(count)};
      const auto result = runtime::InvokeNativeFunction(execution, *sorted, arguments);
      if (remaining == 1 && count == 2) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), ExecutionStatus::StackOverflow);
      } else {
        ASSERT_TRUE(result);
        EXPECT_EQ(result->AsInteger(), count == 2 ? 3 : count);
      }
      EXPECT_EQ(execution.current_frame(), &outer.back());
    }
    ExitAllFrames(execution);
  }
}

TEST_P(RecursiveCallTest, RawEntryValidatesExecutionAndPreservesNestedExceptions) {
  ASSERT_NO_FATAL_FAILURE(Load("export func identity(value: int): int { return value; }"));
  auto instance = BorrowInstance();
  const auto identity = instance.FindFunction("identity");
  if (!identity) {
    FAIL() << "missing identity entry";
  }
  const auto entry = instance.image().functions.values()[*identity].entry;
  const std::array arguments{runtime::EncodeNativeValue(runtime::Value::Integer(42))};
  runtime::NativeValue result;
  EXPECT_EQ(entry(nullptr, arguments.data(), arguments.size(), &result),
            static_cast<std::uint8_t>(ExecutionStatus::InvalidIsolate));
  runtime::NativeExecution execution(instance);
  EXPECT_EQ(entry(&execution, arguments.data(), 0, &result),
            static_cast<std::uint8_t>(ExecutionStatus::InvalidEntry));
  EXPECT_EQ(entry(&execution, arguments.data(), arguments.size(), nullptr),
            static_cast<std::uint8_t>(ExecutionStatus::InvalidEntry));
  runtime::NativeTraceFrame outer;
  execution.MaterializeFrame(outer, *identity);
  ASSERT_EQ(execution.HandleFailure(ExecutionStatus::DivisionByZero),
            ExecutionStatus::DivisionByZero);
  const auto exception = execution.TakeException();
  ASSERT_FALSE(exception.IsNull());
  EXPECT_EQ(execution.Rethrow(exception), ExecutionStatus::DivisionByZero);
  ASSERT_EQ(entry(&execution, arguments.data(), arguments.size(), &result),
            static_cast<std::uint8_t>(ExecutionStatus::Returned));
  EXPECT_EQ(runtime::DecodeNativeValue(result).AsInteger(), 42);
  const auto preserved = execution.TakeException();
  EXPECT_EQ(preserved.AsObject(), exception.AsObject());
  EXPECT_EQ(execution.Rethrow(preserved), ExecutionStatus::DivisionByZero);
  EXPECT_EQ(execution.current_frame(), &outer);
  execution.Exit();
  ASSERT_EQ(entry(&execution, arguments.data(), arguments.size(), &result),
            static_cast<std::uint8_t>(ExecutionStatus::Returned));
  EXPECT_FALSE(execution.HasException());
  EXPECT_EQ(execution.current_frame(), nullptr);
}

TEST_P(RecursiveCallTest, ReferenceEarlyReturnsAndAllocatingCallersKeepRootsUntilCleanup) {
  ASSERT_NO_FATAL_FAILURE(Load(R"(
class Link { text: string; next: Link? = null; }
func retain(value: Link, depth: int): Link {
  if (depth == 0) { return value; }
  const next = retain(value, depth - 1);
  return Link(text: 'branch', next: next);
}
export func walk(depth: int): int {
  let node = retain(Link(text: 42.toString()), depth);
  while (true) {
    const next = node.next;
    if (next == null) { return node.text.length; }
    node = next;
  }
}
export func fail(depth: int): int { return 8 / (walk(depth) - 2); }
)"));
  auto instance = BorrowInstance();
  const auto walk = instance.FindFunction("walk");
  const auto fail = instance.FindFunction("fail");
  if (!walk || !fail) {
    FAIL() << "missing walk entry";
  }
  auto& heap = isolate().heap();
  heap.FinishCollection();
  heap.Collect();
  const auto baseline = heap.object_count();
  runtime::NativeExecution execution(instance);
  for (const std::int64_t depth : {0, 1, 32, 0}) {
    const std::array arguments{runtime::Value::Integer(depth)};
    const auto value = runtime::InvokeNativeFunction(execution, *walk, arguments);
    ASSERT_TRUE(value);
    EXPECT_EQ(value->AsInteger(), 2);
    EXPECT_EQ(execution.current_frame(), nullptr);
    // 先完成调用期间已标记旧根的增量周期，再检查下一周期确实回收已退出帧的对象。
    heap.FinishCollection();
    heap.Collect();
    EXPECT_EQ(heap.object_count(), baseline);
  }
  const std::array arguments{runtime::Value::Integer(32)};
  const auto failed = runtime::InvokeNativeFunction(execution, *fail, arguments);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ExecutionStatus::DivisionByZero);
  const auto reused = runtime::InvokeNativeFunction(execution, *walk, arguments);
  ASSERT_TRUE(reused);
  EXPECT_EQ(reused->AsInteger(), 2);
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST_P(RecursiveCallTest, GrownSegmentsKeepRootsThroughGcAndHostReentryWithoutReplayingGetters) {
  ASSERT_NO_FATAL_FAILURE(LoadSegmentedSource());
  auto instance = BorrowInstance();
  runtime::NativeExecution execution(instance);
  const auto setup = instance.FindFunction("setup");
  const auto exercise = instance.FindFunction("exercise");
  ASSERT_TRUE(setup);
  ASSERT_TRUE(exercise);
  ASSERT_TRUE(runtime::InvokeNativeFunction(execution, *setup));
  const auto original_limit = execution.stack_limit();
  SegmentInvocation invocation{
      .execution = &execution,
      .function = *exercise,
      .original_limit = original_limit,
  };
  ASSERT_EQ(execution.GrowStack(&InvokeSegmentFunction, &invocation),
            runtime::ToNativeStatus(ExecutionStatus::Returned));
  ASSERT_TRUE(invocation.result);
  EXPECT_EQ(invocation.result->AsInteger(), 42);
  auto& owner = isolate();
  auto& pool = owner.native_control().state().stack_pool;
  const auto segments = pool.segment_count();
  EXPECT_GE(segments, 2U);
  auto& heap = owner.heap();
  heap.FinishCollection();
  heap.Collect();
  const auto baseline = heap.object_count();
  ASSERT_EQ(execution.GrowStack(&InvokeSegmentFunction, &invocation),
            runtime::ToNativeStatus(ExecutionStatus::Returned));
  ASSERT_TRUE(invocation.result);
  EXPECT_EQ(invocation.result->AsInteger(), 42);
  EXPECT_EQ(pool.segment_count(), segments);
  EXPECT_EQ(execution.stack_limit(), original_limit);
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*heap.native_stack_roots_head(), nullptr);
  EXPECT_FALSE(owner.native_control().HasHostBorrow());
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST_P(RecursiveCallTest, SegmentContextsTransferExceptionOwnershipAndPreserveLogicalFrames) {
  ASSERT_NO_FATAL_FAILURE(Load("export func identity(value: int): int { return value; }"));
  auto instance = BorrowInstance();
  const auto identity = instance.FindFunction("identity");
  ASSERT_TRUE(identity);
  runtime::NativeExecution execution(instance);
  runtime::NativeTraceFrame outer;
  execution.MaterializeFrame(outer, *identity);
  ASSERT_EQ(execution.HandleFailure(ExecutionStatus::DivisionByZero),
            ExecutionStatus::DivisionByZero);
  const auto payload = execution.ExceptionPayload();
  const auto original_limit = execution.stack_limit();
  struct Probe {
    runtime::NativeExecution* parent = nullptr;
    runtime::Value payload;
    std::uint32_t function = 0;
  } probe{.parent = &execution, .payload = payload, .function = *identity};
  const auto preserve =
      +[](void* argument, runtime::NativeExecution* context) noexcept -> std::uint8_t {
    const auto& probe = *static_cast<Probe*>(argument);
    auto& active = *context;
    const auto& parent = *probe.parent;
    EXPECT_NE(active.stack_limit(), parent.stack_limit());
    EXPECT_EQ(active.current_frame(), parent.current_frame());
    EXPECT_EQ(active.frame_count(), parent.frame_count());
    EXPECT_FALSE(parent.HasException());
    EXPECT_TRUE(active.HasException());
    active.isolate().heap().Collect();
    EXPECT_EQ(active.ExceptionPayload().AsObject(), probe.payload.AsObject());
    EXPECT_EQ(active.HandleFailure(ExecutionStatus::TypeError), ExecutionStatus::DivisionByZero);
    runtime::NativeTraceFrame inner;
    active.MaterializeFrame(inner, probe.function);
    active.Exit();
    return runtime::ToNativeStatus(ExecutionStatus::Returned);
  };
  ASSERT_EQ(execution.GrowStack(preserve, &probe),
            runtime::ToNativeStatus(ExecutionStatus::Returned));
  EXPECT_EQ(execution.stack_limit(), original_limit);
  ASSERT_TRUE(execution.HasException());
  EXPECT_EQ(execution.ExceptionPayload().AsObject(), payload.AsObject());
  const auto consume = +[](void*, runtime::NativeExecution* context) noexcept -> std::uint8_t {
    EXPECT_FALSE(context->TakeException().IsNull());
    return runtime::ToNativeStatus(ExecutionStatus::Returned);
  };
  ASSERT_EQ(execution.GrowStack(consume, nullptr),
            runtime::ToNativeStatus(ExecutionStatus::Returned));
  EXPECT_FALSE(execution.HasException());
  execution.AbortWithOutOfMemory();
  const auto fail = +[](void*, runtime::NativeExecution* context) noexcept -> std::uint8_t {
    return runtime::ToNativeStatus(context->HandleFailure(ExecutionStatus::TypeError));
  };
  EXPECT_EQ(execution.GrowStack(fail, nullptr),
            runtime::ToNativeStatus(ExecutionStatus::OutOfMemory));
  EXPECT_EQ(execution.HandleFailure(ExecutionStatus::DivisionByZero), ExecutionStatus::OutOfMemory);
  EXPECT_EQ(execution.current_frame(), &outer);
  execution.Exit();
}

TEST_P(RecursiveCallTest, ExceptionsAcrossSegmentsKeepTheirTraceAndTheExecutionCanBeReused) {
  ASSERT_NO_FATAL_FAILURE(LoadSegmentedSource());
  auto instance = BorrowInstance();
  runtime::NativeExecution execution(instance);
  const auto setup = instance.FindFunction("setup");
  const auto fail = instance.FindFunction("fail");
  const auto recover = instance.FindFunction("recover");
  ASSERT_TRUE(setup);
  ASSERT_TRUE(fail);
  ASSERT_TRUE(recover);
  ASSERT_TRUE(runtime::InvokeNativeFunction(execution, *setup));
  const auto original_limit = execution.stack_limit();
  SegmentInvocation invocation{
      .execution = &execution,
      .function = *fail,
      .original_limit = original_limit,
  };
  EXPECT_EQ(execution.GrowStack(&InvokeSegmentFunction, &invocation),
            runtime::ToNativeStatus(ExecutionStatus::Thrown));
  ASSERT_FALSE(invocation.result);
  EXPECT_EQ(invocation.result.error(), ExecutionStatus::Thrown);
  EXPECT_GE(execution.ExceptionDiagnostic().stack_trace.size(), 512U);
  (void)execution.TakeException();
  invocation.function = *recover;
  ASSERT_EQ(execution.GrowStack(&InvokeSegmentFunction, &invocation),
            runtime::ToNativeStatus(ExecutionStatus::Returned));
  ASSERT_TRUE(invocation.result);
  EXPECT_EQ(invocation.result->AsInteger(), 42);
  EXPECT_EQ(execution.stack_limit(), original_limit);
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*isolate().heap().native_stack_roots_head(), nullptr);
}

TEST_P(RecursiveCallTest, StoppingAcrossSegmentsReleasesFramesAndHostBorrows) {
  ASSERT_NO_FATAL_FAILURE(LoadSegmentedSource());
  auto instance = BorrowInstance();
  runtime::NativeExecution execution(instance);
  const auto setup = instance.FindFunction("setup");
  const auto stopped = instance.FindFunction("stopped");
  ASSERT_TRUE(setup);
  ASSERT_TRUE(stopped);
  ASSERT_TRUE(runtime::InvokeNativeFunction(execution, *setup));
  const auto original_limit = execution.stack_limit();
  SegmentInvocation invocation{
      .execution = &execution,
      .function = *stopped,
      .original_limit = original_limit,
  };
  EXPECT_EQ(execution.GrowStack(&InvokeSegmentFunction, &invocation),
            runtime::ToNativeStatus(ExecutionStatus::ExecutionStopped));
  ASSERT_FALSE(invocation.result);
  EXPECT_EQ(invocation.result.error(), ExecutionStatus::ExecutionStopped);
  EXPECT_EQ(execution.stack_limit(), original_limit);
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*isolate().heap().native_stack_roots_head(), nullptr);
  EXPECT_FALSE(isolate().native_control().HasHostBorrow());
  EXPECT_TRUE(isolate().native_control().IsStopRequested());
}

INSTANTIATE_TEST_SUITE_P(
    NativeModes,
    RecursiveCallTest,
    testing::Values(std::tuple{NativeProgramMode::Closed, NativeCodeTier::Baseline},
                    std::tuple{NativeProgramMode::Reloadable, NativeCodeTier::Baseline},
                    std::tuple{NativeProgramMode::Reloadable, NativeCodeTier::Optimized}));

}  // namespace
}  // namespace vela::compiler::jit
