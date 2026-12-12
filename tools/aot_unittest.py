"""Link emitted native objects with the standalone runtime and execute GoogleTest."""

from __future__ import annotations

import json
from pathlib import Path
import re
import subprocess
import sys
import unittest

from tools.config import ROOT, executable_name, toolchain_tools
from tools.test_support import (CommandTestCase, NATIVE_TEST_INCLUDES, compile_native_c_object,
                                compile_native_host, native_command, native_test_libraries)
from tools.aot_async_fixture import HOST_TESTS as ASYNC_COMPOSITION_TESTS, SOURCE as ASYNC_COMPOSITION_SOURCE
from tools.aot_async_failure_fixture import (EXPORTS as ASYNC_FAILURE_EXPORTS,
                                            HOST_TESTS as ASYNC_FAILURE_TESTS,
                                            SOURCE as ASYNC_FAILURE_SOURCE)
from tools.aot_api_fixture import HOST_TESTS as PUBLIC_API_TESTS, SOURCE as PUBLIC_API_SOURCE
from tools.aot_memory_fixture import HOST_TESTS as MEMORY_TESTS, SOURCE as MEMORY_SOURCE
from tools.aot_map_literal_fixture import (HOST_TESTS as MAP_LITERAL_TESTS,
                                          SOURCE as MAP_LITERAL_SOURCE,
                                          VALUE_SOURCE as MAP_VALUE_SOURCE)
from tools.aot_numeric_fixture import HOST_TESTS as NUMERIC_TESTS, SOURCE as NUMERIC_SOURCE
from tools.aot_callback_fixture import HOST_TESTS as CALLBACK_TESTS, SOURCE as CALLBACK_SOURCE
from tools.aot_closure_loop_fixture import HOST_TESTS as CLOSURE_LOOP_TESTS, SOURCE as CLOSURE_LOOP_SOURCE
from tools.aot_integer_future_fixture import HOST_TESTS as INTEGER_FUTURE_TESTS, SOURCE as INTEGER_FUTURE_SOURCE
from tools.aot_class_fixture import HOST_TESTS as CLASS_TESTS, SOURCE as CLASS_SOURCE
from tools.aot_integer_loop_fixture import HOST_TESTS as INTEGER_LOOP_TESTS, SOURCE as INTEGER_LOOP_SOURCE
from tools.aot_field_loop_fixture import HOST_TESTS as FIELD_LOOP_TESTS, SOURCE as FIELD_LOOP_SOURCE
from tools.aot_host_entry_fixture import (HOST_TESTS as HOST_ENTRY_TESTS, SOURCE as HOST_ENTRY_SOURCE,
                                         EXTRA_EXPORTS as HOST_ENTRY_EXTRA_EXPORTS)
from tools.aot_repeated_field_fixture import (HOST_TESTS as REPEATED_FIELD_TESTS,
                                            SOURCE as REPEATED_FIELD_SOURCE)
from tools.aot_binding_fixture import HOST_TESTS as BINDING_TESTS, SOURCE as BINDING_SOURCE
from tools.aot_recursive_fixture import HOST_TESTS as RECURSIVE_TESTS, SOURCE as RECURSIVE_SOURCE
from tools.aot_range_fixture import HOST_TESTS as RANGE_TESTS, SOURCE as RANGE_SOURCE
from tools.aot_map_lookup_fixture import HOST_TESTS as MAP_LOOKUP_TESTS, SOURCE as MAP_LOOKUP_SOURCE
from tools.aot_string_append_fixture import (HOST_TESTS as STRING_APPEND_TESTS,
                                            SOURCE as STRING_APPEND_SOURCE)
from tools.aot_global_fixture import (HOST_TESTS as GLOBAL_STORAGE_TESTS,
                                     SOURCE as GLOBAL_STORAGE_SOURCE,
                                     LEAF_SOURCE as GLOBAL_LEAF_SOURCE)
from tools.aot_c_fixture import host_source as c_host_source
from tools.aot_calculation_fixture import HOST_TESTS as COLLECTED_CALCULATION_TESTS
from tools.aot_record_array_fixture import SOURCE as RECORD_ARRAY_SOURCE, HOST_TESTS as RECORD_ARRAY_TESTS
from tools.aot_array_clear_fixture import SOURCE as ARRAY_CLEAR_SOURCE, HOST_TESTS as ARRAY_CLEAR_TESTS
from tools.aot_reactivity_fixture import SOURCE as REACTIVITY_SOURCE, HOST_TESTS as REACTIVITY_TESTS


HOST_TESTS = r'''
#include <array>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <expected>
#include <limits>
#include <initializer_list>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <gtest/gtest.h>
#include <vela/host.h>
#include "base/execution_status.h"
#include "base/execution_limits.h"
#include "runtime/async/future.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_image_test_support.h"
#include "runtime/native/native_function.h"

using vela::ExecutionStatus;
using namespace vela::runtime;
using Entry = std::uint8_t (*)(NativeExecution*, const NativeValue*, std::uint64_t, NativeValue*);
extern "C" const NativeImage* INTEGER_IMAGE() noexcept;
extern "C" const NativeImage* FLOAT_IMAGE() noexcept;
extern "C" const NativeImage* BOOL_IMAGE() noexcept;
extern "C" const NativeImage* NULLABLE_IMAGE() noexcept;
extern "C" const NativeImage* NULL_TEST_IMAGE() noexcept;
extern "C" const NativeImage* REFERENCE_IMAGE() noexcept;
extern "C" const NativeImage* EXCEPTION_IMAGE() noexcept;
extern "C" const NativeImage* GLOBAL_IMAGE() noexcept;
extern "C" const NativeImage* NATIVE_IMAGE() noexcept;
extern "C" const NativeImage* FUTURE_IMAGE() noexcept;
extern "C" const NativeImage* LARGE_IMAGE() noexcept;
extern "C" const NativeImage* CALENDAR_IMAGE() noexcept;
extern "C" const NativeImage* JSON_IMAGE() noexcept;
extern "C" const NativeImage* CALLABLE_IMAGE() noexcept;
extern "C" const NativeImage* ASYNC_IMAGE() noexcept;
extern "C" const NativeImage* ASYNC_HOST_IMAGE() noexcept;

Entry ImageEntry(const NativeImage& image, std::string_view name = "calculate") {
  for (const auto& function : image.functions.values()) {
    if (function.name.text() == name) { return function.entry; }
  }
  return nullptr;
}

NativeValue Integer(std::int64_t value) {
  return {.payload = std::bit_cast<std::uint64_t>(value), .kind = NativeValueKind::Integer};
}
NativeValue Double(double value) {
  return {.payload = std::bit_cast<std::uint64_t>(value), .kind = NativeValueKind::Double};
}
ExecutionStatus Execute(Entry entry, NativeExecution& execution,
                        std::span<const NativeValue> arguments, NativeValue& result) {
  return static_cast<ExecutionStatus>(entry(&execution, arguments.data(), arguments.size(), &result));
}

std::string CopyWithGc(NativeContext& context, std::string_view text) noexcept {
  context.isolate().heap().Collect();
  return std::string(text);
}
double Scale(NativeContext&, double value, bool enabled) noexcept { return enabled ? value * 2 : value; }
void Collect(NativeContext& context) noexcept { context.isolate().heap().Collect(); }

void FreezeAllocations(NativeContext& context) noexcept {
  auto& heap = context.isolate().heap();
  heap.SetAllocationLimit(heap.allocated_bytes());
}

void UnfreezeAllocations(Isolate& isolate) noexcept {
  isolate.heap().SetAllocationLimit(std::numeric_limits<std::size_t>::max());
}

void ExitAllFrames(NativeExecution& execution) {
  while (execution.current_frame() != nullptr) {
    execution.Exit();
  }
}

template <const NativeImage* (*Image)() noexcept, std::size_t GcThreshold = kDefaultGcThreshold>
class NativeImageTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(RegisterNatives());
    auto created = NativeInstance::Instantiate(isolate, *image);
    ASSERT_TRUE(created.has_value()) << created.error().message;
    instance = std::move(*created);
  }

  virtual void RegisterNatives() {}

  Isolate isolate{GcThreshold};
  const NativeImage* image = Image();
  std::unique_ptr<NativeInstance> instance;
};

template <const NativeImage* (*Image)() noexcept>
class CollectingImageTest : public NativeImageTest<Image, 1> {
 protected:
  void RegisterNatives() override {
    ASSERT_TRUE(this->isolate.RegisterNative(NativeFunction::Bind<Collect>("collect")));
  }
};

using NativeAsyncTest = NativeImageTest<ASYNC_IMAGE, 1>;

void StartReleasedTask(Isolate& isolate, const NativeImage& image, Entry entry,
                        std::span<const NativeValue> arguments, Value& value) {
  const auto instance = NativeInstance::Instantiate(isolate, image);
  ASSERT_TRUE(instance.has_value()) << instance.error().message;
  NativeExecution execution(**instance);
  NativeValue result;
  ASSERT_EQ(Execute(entry, execution, arguments, result), ExecutionStatus::Returned);
  value = DecodeNativeValue(result);
}

void ExpectPendingException(Isolate& isolate, NativeExecution& execution,
                            ExecutionStatus status, std::string_view message) {
  EXPECT_EQ(execution.current_frame(), nullptr);
  ASSERT_TRUE(execution.HasException());
  isolate.heap().Collect();
  const auto& diagnostic = execution.ExceptionDiagnostic();
  EXPECT_EQ(diagnostic.status, status);
  EXPECT_EQ(diagnostic.message, message);
}

std::expected<Value, ExecutionStatus> InvokeInternal(NativeExecution& execution,
                                                     std::string_view name,
                                                     std::span<const Value> arguments = {}) {
  const auto target = execution.instance().FindFunction(name);
  if (!target) {
    ADD_FAILURE() << "missing internal function: " << name;
    return std::unexpected(ExecutionStatus::InvalidEntry);
  }
  return InvokeNativeFunction(execution, *target, arguments);
}

void ExpectInternalFailure(NativeExecution& execution, std::string_view name,
                            std::span<const Value> arguments, ExecutionStatus expected) {
  const auto result = InvokeInternal(execution, name, arguments);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), expected);
  ASSERT_TRUE(execution.HasException());
  execution.isolate().heap().Collect();
  const auto& trace = execution.ExceptionDiagnostic().stack_trace;
  ASSERT_EQ(trace.size(), 1U);
  EXPECT_EQ(trace.front().function, name);
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*execution.isolate().heap().native_stack_roots_head(), nullptr);
}

void ExpectOverflowTrace(Entry entry, NativeExecution& execution, std::int64_t operation,
                           std::size_t depth, std::string_view innermost) {
  NativeValue output;
  const std::array arguments{Integer(operation)};
  ASSERT_EQ(Execute(entry, execution, arguments, output), ExecutionStatus::IntegerOverflow);
  ASSERT_TRUE(execution.HasException());
  auto& heap = execution.isolate().heap();
  heap.Collect();
  const auto& trace = execution.ExceptionDiagnostic().stack_trace;
  ASSERT_EQ(trace.size(), depth);
  EXPECT_EQ(trace.front().function, innermost);
  EXPECT_EQ(trace.back().function, "calculate");
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*heap.native_stack_roots_head(), nullptr);
}

void ExpectOutOfMemoryAndRetry(Entry entry, NativeExecution& execution,
                                 std::int64_t failing_operation,
                                 std::int64_t expected) {
  NativeValue output;
  const std::array fail{Integer(failing_operation)};
  EXPECT_EQ(Execute(entry, execution, fail, output), ExecutionStatus::OutOfMemory);
  auto& isolate = execution.isolate();
  UnfreezeAllocations(isolate);
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
  const std::array retry{Integer(0)};
  ASSERT_EQ(Execute(entry, execution, retry, output), ExecutionStatus::Returned);
  EXPECT_EQ(output.kind, NativeValueKind::Integer);
  EXPECT_EQ(std::bit_cast<std::int64_t>(output.payload), expected);
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
}

void ExpectStackLimitAndRetry(Entry entry, NativeExecution& execution,
                               std::span<const NativeValue> arguments,
                               std::span<NativeTraceFrame> frames, NativeValue expected,
                               std::uint32_t function = 0) {
  for (auto& frame : frames) { execution.MaterializeFrame(frame, function); }
  NativeValue result;
  EXPECT_EQ(Execute(entry, execution, arguments, result), ExecutionStatus::StackOverflow);
  EXPECT_EQ(execution.current_frame(), &frames.back());
  ExitAllFrames(execution);
  ASSERT_EQ(Execute(entry, execution, arguments, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.kind, expected.kind);
  EXPECT_EQ(result.payload, expected.payload);
  EXPECT_FALSE(execution.HasException());
  EXPECT_EQ(execution.current_frame(), nullptr);
  EXPECT_EQ(*execution.isolate().heap().native_stack_roots_head(), nullptr);
}

void ExpectIntegerOperations(Entry entry, NativeExecution& execution,
                             std::initializer_list<std::int64_t> operations) {
  for (const auto operation : operations) {
    SCOPED_TRACE(operation);
    const std::array arguments{Integer(operation)};
    NativeValue result;
    ASSERT_EQ(Execute(entry, execution, arguments, result), ExecutionStatus::Returned);
    EXPECT_EQ(result.kind, NativeValueKind::Integer);
    EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 42);
    EXPECT_EQ(execution.current_frame(), nullptr);
    EXPECT_FALSE(execution.HasException());
  }
}

void ExpectNoSuspendedFrames(const FutureScheduler& scheduler) {
  EXPECT_EQ(scheduler.suspended_frame_count(), 0U);
  EXPECT_EQ(scheduler.saved_state_bytes(), 0U);
}

void ExpectAsyncCleanup(Isolate& isolate, std::size_t baseline) {
  auto& heap = isolate.heap();
  heap.Collect();
  ExpectNoSuspendedFrames(isolate.scheduler());
  EXPECT_EQ(heap.object_count(), baseline);
}

enum class AsyncControlProbe { QueueOnly, Collect, Stop };
constexpr std::array kAsyncControlProbes{
    AsyncControlProbe::QueueOnly, AsyncControlProbe::Collect, AsyncControlProbe::Stop};

void ScheduleAsyncControl(Isolate& isolate, AsyncControlProbe mode, bool& collected) {
  auto& control = isolate.native_control();
  if (mode == AsyncControlProbe::Collect) {
    ASSERT_TRUE(control.ScheduleSafepoint([&] {
      collected = true;
      isolate.heap().Collect();
    }));
  } else if (mode == AsyncControlProbe::Stop) {
    control.RequestStop();
  }
}

void PostAsyncOrder(FutureScheduler& scheduler, std::int64_t& order, int next, int last) {
  scheduler.PostMicrotask([&scheduler, &order, next, last] {
    order = order * 10 + next;
    if (next < last) {
      PostAsyncOrder(scheduler, order, next + 1, last);
    }
  });
}

void ExpectFutureAnswer(Isolate& isolate, const Future& future) {
  ASSERT_EQ(future.state(), FutureState::Succeeded);
  EXPECT_EQ(future.result().value.AsInteger(), 42);
  ExpectNoSuspendedFrames(isolate.scheduler());
}

void CompleteOnHostThread(Isolate& isolate, Future& future,
                          FutureCompletionEndpoint& producer, std::int64_t value) {
  EXPECT_FALSE(future.IsCompleted());
  std::atomic<bool> completed = false;
  std::thread worker([&] { completed.store(producer.Complete(Value::Integer(value)).has_value()); });
  const auto pumped = isolate.scheduler().PumpUntil(future, FuturePumpMode::WaitForHost);
  worker.join();
  ASSERT_EQ(pumped, FuturePumpResult::Completed);
  EXPECT_TRUE(completed.load());
}

std::expected<void, vela::Error> Fail(NativeContext&) noexcept {
  return std::unexpected(vela::Error{.message = "host rejected request", .stack_trace = {}});
}
std::string InvalidString(NativeContext&) noexcept { return std::string(1, static_cast<char>(0xff)); }
vela::Result<vela::Local<vela::Future<std::int64_t>>> Ready(NativeContext& context) noexcept {
  auto result = vela::CreateCompletion<std::int64_t>(context.handles());
  if (!result) { return std::unexpected(std::move(result.error())); }
  auto completed = result->completion.Complete(42);
  if (!completed) { return std::unexpected(std::move(completed.error())); }
  return result->future;
}
// 用故意构造的错误载荷验证宿主结果边界的完整 Future 类型检查。
vela::Result<vela::Local<vela::Future<std::int64_t>>> MalformedFuture(
    NativeContext& context, Future future) noexcept {
  return context.FutureValue<std::int64_t>(future);
}
vela::Result<vela::Local<vela::Future<std::int64_t>>> Wrong(NativeContext& context) noexcept {
  return MalformedFuture(context, Future::Value(Value::Boolean(true)));
}
vela::Result<vela::Local<vela::Future<std::int64_t>>> WrongError(NativeContext& context) noexcept {
  return MalformedFuture(context, Future::Error(Value::Integer(42)));
}
FutureCompletionEndpoint*& ActiveProducer() {
  static FutureCompletionEndpoint* producer = nullptr;
  return producer;
}
vela::Result<vela::Local<vela::Future<std::int64_t>>> Fetch(NativeContext& context) noexcept {
  auto producer = context.CreateCompleter();
  auto future = producer.future();
  *ActiveProducer() = std::move(producer).Detach();
  return context.FutureValue<std::int64_t>(future);
}

TEST(NativeHostTest, OptimizedIntegerCallsLoopsAndShiftSemantics) {
  Isolate isolate;
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  const std::array<std::array<std::int64_t, 4>, 14> cases{{
      {0, -3, -4, 12}, {0, 3, -4, -12}, {3, -1, 1, -2},
      {2, 43, 5, 3}, {2, -43, 5, -3}, {2, 43, -5, 3}, {2, -43, -5, -3},
      {2, std::numeric_limits<std::int64_t>::min(), 1, 0},
      {8, -43, 5, -3},
      {3, 1, -1, std::numeric_limits<std::int64_t>::min()},
      {4, -8, 65, -4}, {5, -1, 64, -1}, {6, 0, 0, 90},
      {7, 512, 0, 512},
  }};
  for (const auto& values : cases) {
    const std::array arguments{Integer(values[0]), Integer(values[1]), Integer(values[2])};
    NativeValue result;
    ASSERT_EQ(Execute(INTEGER_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
    EXPECT_EQ(result.kind, NativeValueKind::Integer);
    EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), values[3]);
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
}

TEST(NativeHostTest, ErrorsAndDepthLimitsCleanUpAllNativeFrames) {
  Isolate isolate;
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  const auto minimum = std::numeric_limits<std::int64_t>::min();
  const auto maximum = std::numeric_limits<std::int64_t>::max();
  struct Case { std::int64_t operation; std::int64_t left; std::int64_t right; ExecutionStatus status; };
  const std::array cases{
      Case{0, maximum, 2, ExecutionStatus::IntegerOverflow},
      Case{1, minimum, -1, ExecutionStatus::IntegerOverflow},
      Case{2, minimum, -1, ExecutionStatus::IntegerOverflow},
      Case{8, minimum, -1, ExecutionStatus::IntegerOverflow},
      Case{2, 43, 0, ExecutionStatus::DivisionByZero},
      Case{1, 1, 0, ExecutionStatus::DivisionByZero},
      Case{7, static_cast<std::int64_t>(vela::kMaxCallFrames + 1), 0, ExecutionStatus::StackOverflow},
  };
  for (const auto& item : cases) {
    const std::array arguments{Integer(item.operation), Integer(item.left), Integer(item.right)};
    NativeValue result;
    EXPECT_EQ(Execute(INTEGER_ENTRY, execution, arguments, result), item.status);
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
}

TEST(NativeHostTest, ScalarEntryPreservesNestedExceptionsAndChecksDepthBeforeExecution) {
  Isolate isolate;
  const auto instance = NativeInstance::Instantiate(isolate, *BOOL_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  const std::array arguments{NativeValue{.payload = 1, .kind = NativeValueKind::Boolean}};
  NativeValue result;
  EXPECT_EQ(static_cast<ExecutionStatus>(BOOL_ENTRY(nullptr, arguments.data(), 1, &result)),
            ExecutionStatus::InvalidIsolate);
  std::array<NativeTraceFrame, vela::kMaxCallFrames> frames;
  execution.MaterializeFrame(frames.front(), 0);
  ASSERT_EQ(execution.HandleFailure(ExecutionStatus::DivisionByZero),
            ExecutionStatus::DivisionByZero);
  const auto pending = execution.TakeException();
  ASSERT_EQ(execution.Rethrow(pending), ExecutionStatus::DivisionByZero);
  ASSERT_EQ(Execute(BOOL_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
  ASSERT_TRUE(execution.HasException());
  const auto retained = execution.TakeException();
  EXPECT_EQ(retained.AsObject(), pending.AsObject());
  ASSERT_EQ(execution.Rethrow(retained), ExecutionStatus::DivisionByZero);
  ExpectStackLimitAndRetry(BOOL_ENTRY, execution, arguments, std::span(frames).subspan(1),
                          {.payload = 0, .kind = NativeValueKind::Boolean});
}

TEST(NativeHostTest, FloatingValuesPreserveNanInfinityAndSignedZero) {
  Isolate isolate;
  const auto instance = NativeInstance::Instantiate(isolate, *FLOAT_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  const std::array arguments{Double(-0.0), Double(1.0)};
  NativeValue result;
  ASSERT_EQ(Execute(FLOAT_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.kind, NativeValueKind::Double);
  EXPECT_EQ(result.payload, std::bit_cast<std::uint64_t>(-0.0));
  const std::array infinity{Double(std::numeric_limits<double>::infinity()), Double(1.0)};
  ASSERT_EQ(Execute(FLOAT_ENTRY, execution, infinity, result), ExecutionStatus::Returned);
  EXPECT_EQ(std::bit_cast<double>(result.payload), std::numeric_limits<double>::infinity());
  const std::array zero{Double(1.0), Double(-0.0)};
  EXPECT_EQ(Execute(FLOAT_ENTRY, execution, zero, result), ExecutionStatus::DivisionByZero);
  const std::array nan{Double(std::numeric_limits<double>::quiet_NaN()), Double(1.0)};
  ASSERT_EQ(Execute(FLOAT_ENTRY, execution, nan, result), ExecutionStatus::Returned);
  const auto value = std::bit_cast<double>(result.payload);
  EXPECT_NE(value, value);
}

TEST(NativeHostTest, BoundedLeafCallsKeepTheCalleeDepthLimitAndRestoreTheCaller) {
  Isolate isolate;
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  std::array<NativeTraceFrame, vela::kMaxCallFrames - 1> frames;
  const std::array arguments{Integer(0), Integer(6), Integer(7)};
  ExpectStackLimitAndRetry(INTEGER_ENTRY, execution, arguments, frames, Integer(42));
}

TEST(NativeHostTest, BooleanAndNullableResultsUseExplicitShapes) {
  Isolate isolate;
  const auto instance = NativeInstance::Instantiate(isolate, *BOOL_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  const auto nullable = NativeInstance::Instantiate(isolate, *NULLABLE_IMAGE());
  ASSERT_TRUE(nullable.has_value());
  NativeExecution nullable_execution(**nullable);
  const auto null_test = NativeInstance::Instantiate(isolate, *NULL_TEST_IMAGE());
  ASSERT_TRUE(null_test.has_value());
  NativeExecution null_execution(**null_test);
  const std::array boolean{NativeValue{.payload = 0, .kind = NativeValueKind::Boolean}};
  NativeValue result;
  ASSERT_EQ(Execute(BOOL_ENTRY, execution, boolean, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.kind, NativeValueKind::Boolean);
  EXPECT_EQ(result.payload, 1U);
  // 可空参数有隐式默认值；直接调用原生入口必须提供实参存在位。
  const NativeValue present{.payload = 1, .kind = NativeValueKind::Boolean};
  const std::array null{NativeValue{}, present};
  ASSERT_EQ(Execute(NULLABLE_ENTRY, nullable_execution, null, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.kind, NativeValueKind::Null);
  const std::array omitted{Integer(42), NativeValue{.kind = NativeValueKind::Boolean}};
  ASSERT_EQ(Execute(NULLABLE_ENTRY, nullable_execution, omitted, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.kind, NativeValueKind::Null);
  const std::array missing_presence{NativeValue{}};
  EXPECT_EQ(Execute(NULLABLE_ENTRY, nullable_execution, missing_presence, result),
            ExecutionStatus::InvalidEntry);
  const std::array integer{Integer(std::numeric_limits<std::int64_t>::min()), present};
  ASSERT_EQ(Execute(NULLABLE_ENTRY, nullable_execution, integer, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.payload, integer.front().payload);
  ASSERT_EQ(Execute(NULL_TEST_ENTRY, null_execution, null, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.payload, 1U);
  ASSERT_EQ(Execute(NULL_TEST_ENTRY, null_execution, integer, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.payload, 0U);
}

TEST(NativeHostTest, ExportBoundariesRejectWrongCountsAndKinds) {
  Isolate isolate;
  const auto instance = NativeInstance::Instantiate(isolate, *INTEGER_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  NativeValue result;
  EXPECT_EQ(Execute(INTEGER_ENTRY, execution, {}, result), ExecutionStatus::InvalidEntry);
  const std::array wrong{Double(1.0)};
  EXPECT_EQ(Execute(BOOL_ENTRY, execution, wrong, result), ExecutionStatus::TypeError);
  const std::array malformed{NativeValue{.payload = 2, .kind = NativeValueKind::Boolean}};
  EXPECT_EQ(Execute(BOOL_ENTRY, execution, malformed, result), ExecutionStatus::TypeError);
  EXPECT_EQ(execution.current_frame(), nullptr);
}

TEST(NativeHostTest, ReferencesSurviveEveryAllocationAcrossCallsFieldsAndArrayGrowth) {
  Isolate isolate(1);
  const auto* image = REFERENCE_IMAGE();
  const auto instance = NativeInstance::Instantiate(isolate, *image);
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  NativeValue result;
  ASSERT_EQ(Execute(REFERENCE_ENTRY, execution, {}, result), ExecutionStatus::Returned);
  EXPECT_EQ(result.kind, NativeValueKind::Integer);
  EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 18);
  EXPECT_EQ(execution.current_frame(), nullptr);
  const auto layouts = isolate.layout_counts();
  EXPECT_LT(isolate.heap().object_count(), 100U);
  const auto second = NativeInstance::Instantiate(isolate, *image);
  ASSERT_TRUE(second.has_value());
  EXPECT_EQ(isolate.layout_counts(), layouts);
  ASSERT_NE(image->strings.size, 0U);
  const auto first_constants = test::InstanceConstants(**instance);
  const auto second_constants = test::InstanceConstants(**second);
  EXPECT_NE(first_constants.front().AsString(), second_constants.front().AsString());
  auto mismatch = *image;
  mismatch.abi_version++;
  const auto rejected = NativeInstance::Instantiate(isolate, mismatch);
  ASSERT_FALSE(rejected.has_value());
  EXPECT_EQ(rejected.error().status, NativeInstantiationStatus::AbiMismatch);
  EXPECT_EQ(isolate.layout_counts(), layouts);
}

TEST(NativeHostTest, TypedCatchesFinallyAndExceptionPayloadSurviveCollection) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *EXCEPTION_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  ExpectIntegerOperations(EXCEPTION_ENTRY, execution, {0, 1, 2, 4, 5, 6, 7, 8, 9});
}

TEST(NativeHostTest, RethrowKeepsOriginalLogicalSourceStackAfterAllFramesExit) {
  Isolate isolate(1);
  const auto* image = EXCEPTION_IMAGE();
  const auto instance = NativeInstance::Instantiate(isolate, *image);
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  const std::array arguments{Integer(3)};
  NativeValue result;
  ASSERT_EQ(Execute(EXCEPTION_ENTRY, execution, arguments, result), ExecutionStatus::DivisionByZero);
  ASSERT_NO_FATAL_FAILURE(ExpectPendingException(isolate, execution, ExecutionStatus::DivisionByZero,
                                                "division by zero"));
  const auto diagnostic = execution.ExceptionDiagnostic();
  const auto& trace = diagnostic.stack_trace;
  ASSERT_EQ(trace.size(), 3U);
  const std::array names{"fail", "original", "calculate"};
  const std::array<std::uint32_t, 3> lines{EXPECTED_TRACE_LINES};
  for (std::size_t index = 0; index < trace.size(); ++index) {
    const auto& frame = trace[index];
    EXPECT_EQ(frame.function, names[index]);
    EXPECT_EQ(frame.line, lines[index]);
  }
  const std::array success{Integer(0)};
  ASSERT_EQ(Execute(EXCEPTION_ENTRY, execution, success, result), ExecutionStatus::Returned);
  EXPECT_FALSE(execution.HasException());
}

TEST(NativeHostTest, LazyGlobalsRetryFailuresAndKeepEachInstancesStateIndependent) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *GLOBAL_IMAGE());
  const auto second = NativeInstance::Instantiate(isolate, *GLOBAL_IMAGE());
  ASSERT_TRUE(instance.has_value());
  ASSERT_TRUE(second.has_value());
  NativeExecution execution(**instance);
  NativeExecution other(**second);
  const std::array count{Integer(1)};
  NativeValue result;
  ASSERT_EQ(Execute(GLOBAL_ENTRY, execution, count, result), ExecutionStatus::Returned);
  EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 0);
  for (const auto operation : {0, 2, 2}) {
    const std::array arguments{Integer(operation)};
    ASSERT_EQ(Execute(GLOBAL_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
    EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 42) << operation;
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
  ASSERT_EQ(Execute(GLOBAL_ENTRY, execution, count, result), ExecutionStatus::Returned);
  EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 2);
  ASSERT_EQ(Execute(GLOBAL_ENTRY, other, count, result), ExecutionStatus::Returned);
  EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 0);
  const std::array assignment{Integer(3)};
  ASSERT_EQ(Execute(GLOBAL_ENTRY, other, assignment, result), ExecutionStatus::Returned);
  EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 42);
  ASSERT_EQ(Execute(GLOBAL_ENTRY, other, count, result), ExecutionStatus::Returned);
  EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 0);
}

TEST(NativeHostTest, TypedImportsShareCodecsGcAndHostFailureMessages) {
  Isolate isolate(1);
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<CopyWithGc>("copy")));
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<Scale>("scale")));
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<Collect>("collect")));
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<Fail>("fail")));
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<InvalidString>("invalid")));
  const auto instance = NativeInstance::Instantiate(isolate, *NATIVE_IMAGE());
  ASSERT_TRUE(instance.has_value()) << instance.error().message;
  NativeExecution execution(**instance);
  ExpectIntegerOperations(NATIVE_ENTRY, execution, {0, 1, 2, 3, 4});
}

TEST(NativeHostTest, ImportedFuturePayloadAndErrorAreCheckedWithoutVmExecution) {
  Isolate isolate(1);
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<Ready>("ready")));
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<Wrong>("wrong")));
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<WrongError>("wrongError")));
  const auto instance = NativeInstance::Instantiate(isolate, *FUTURE_IMAGE());
  ASSERT_TRUE(instance.has_value()) << instance.error().message;
  NativeExecution execution(**instance);
  for (const auto operation : {0, 1, 2}) {
    const std::array arguments{Integer(operation)};
    NativeValue result;
    ASSERT_EQ(Execute(FUTURE_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
    auto value = DecodeNativeValue(result);
    RootRange root(isolate.heap(), &value, 1);
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    ASSERT_EQ(isolate.scheduler().PumpUntil(*future), FuturePumpResult::Completed);
    if (operation == 0) {
      ASSERT_EQ(future->state(), FutureState::Succeeded);
      EXPECT_EQ(future->result().value.AsInteger(), 42);
    } else {
      ASSERT_EQ(future->state(), FutureState::Failed);
      const auto diagnostic = future->error_diagnostic();
      ASSERT_TRUE(diagnostic.has_value());
      EXPECT_EQ(diagnostic->status, ExecutionStatus::TypeError);
      ASSERT_FALSE(diagnostic->stack_trace.empty());
    }
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
}

TEST(NativeHostTest, LargeTypedFramesUseRecoverableStorageAndReleaseItOnEveryExit) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *LARGE_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  const std::array arguments{Integer(1)};
  NativeValue result;
  ASSERT_EQ(Execute(LARGE_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
  EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 205120);
  EXPECT_EQ(execution.current_frame(), nullptr);
  const std::array overflow{Integer(std::numeric_limits<std::int64_t>::max())};
  EXPECT_EQ(Execute(LARGE_ENTRY, execution, overflow, result), ExecutionStatus::IntegerOverflow);
  EXPECT_EQ(execution.current_frame(), nullptr);
}

TEST(NativeHostTest, DatesAndRegularExpressionsUseSharedRuntimeSemanticsUnderGcPressure) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *CALENDAR_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  ExpectIntegerOperations(CALENDAR_ENTRY, execution, {0, 1, 2, 3});
}

TEST(NativeHostTest, JsonTraversesNativeToJsonMethodsAndPreservesFailuresAndCycles) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *JSON_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  ExpectIntegerOperations(JSON_ENTRY, execution, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12});
}

TEST(NativeHostTest, ClosuresSharedMutationAndBoundInterfaceMethodsCallNativeTargets) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *CALLABLE_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  for (const auto operation : {0, 1, 2, 3, 4}) {
    const std::array arguments{Integer(operation)};
    NativeValue result;
    ASSERT_EQ(Execute(CALLABLE_ENTRY, execution, arguments, result), ExecutionStatus::Returned)
        << operation;
    EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 42) << operation;
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
}

TEST(NativeHostTest, ClosuresRetainTheirOriginInstancesAndReleaseUnreachableProgramState) {
  Isolate isolate(1);
  const auto baseline = isolate.heap().object_count();
  {
    const auto* image = CALLABLE_IMAGE();
    const auto functions = image->functions.values();
    const auto factory = std::ranges::find(functions, "globalCounter", [](const auto& function) {
      return function.name.text();
    });
    const auto read = std::ranges::find(functions, "readGlobal", [](const auto& function) {
      return function.name.text();
    });
    const auto retain = std::ranges::find(functions, "retainCycle", [](const auto& function) {
      return function.name.text();
    });
    ASSERT_NE(factory, functions.end());
    ASSERT_NE(read, functions.end());
    ASSERT_NE(retain, functions.end());
    const auto other = NativeInstance::Instantiate(isolate, *image);
    ASSERT_TRUE(other.has_value());
    Value callable;
    RootRange root(isolate.heap(), &callable, 1);
    {
      const auto origin = NativeInstance::Instantiate(isolate, *image);
      ASSERT_TRUE(origin.has_value());
      NativeExecution execution(**origin);
      NativeValue result;
      ASSERT_EQ(retain->entry(&execution, nullptr, 0, &result),
                static_cast<std::uint8_t>(ExecutionStatus::Returned));
      ASSERT_EQ(factory->entry(&execution, nullptr, 0, &result),
                static_cast<std::uint8_t>(ExecutionStatus::Returned));
      callable = DecodeNativeValue(result);
    }
    isolate.heap().Collect();
    NativeExecution execution(**other);
    NativeValue function = EncodeNativeValue(callable);
    std::array<NativeValue, 1> arguments;
    NativeValue result;
    for (const auto expected : {41, 42}) {
      ASSERT_EQ(vela_native_v1_call_indirect(&execution, &function, arguments.data(), 0, &result),
                static_cast<std::uint8_t>(ExecutionStatus::Returned));
      EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), expected);
    }
    ASSERT_EQ(read->entry(&execution, nullptr, 0, &result),
              static_cast<std::uint8_t>(ExecutionStatus::Returned));
    EXPECT_EQ(std::bit_cast<std::int64_t>(result.payload), 0);
    const auto foreign = NativeInstance::Instantiate(isolate, *INTEGER_IMAGE());
    ASSERT_TRUE(foreign.has_value());
    NativeExecution wrong(**foreign);
    EXPECT_EQ(vela_native_v1_call_indirect(&wrong, &function, arguments.data(), 0, &result),
              static_cast<std::uint8_t>(ExecutionStatus::TypeError));
  }
  isolate.heap().Collect();
  EXPECT_EQ(isolate.heap().object_count(), baseline);
}

TEST_F(NativeAsyncTest, NativeAwaitResumesTypedLocalsExceptionsFinallyAndEnumPayloads) {
  NativeExecution execution(*instance);
  for (const auto operation : {0, 1, 2, 3, 4, 5, 6}) {
    const std::array arguments{Integer(operation)};
    NativeValue result;
    ASSERT_EQ(Execute(ASYNC_ENTRY, execution, arguments, result), ExecutionStatus::Returned)
        << operation;
    auto value = DecodeNativeValue(result);
    RootRange root(isolate.heap(), &value, 1);
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    if (operation == 0) {
      EXPECT_FALSE(future->IsCompleted());
      const auto functions = ASYNC_IMAGE()->functions.values();
      const auto read = std::ranges::find(functions, "readTrace", [](const auto& function) {
        return function.name.text();
      });
      ASSERT_NE(read, functions.end());
      NativeValue trace;
      ASSERT_EQ(Execute(read->entry, execution, {}, trace), ExecutionStatus::Returned);
      EXPECT_EQ(std::bit_cast<std::int64_t>(trace.payload), 1);
    }
    if (operation == 2 || operation == 3) { EXPECT_TRUE(future->IsCompleted()); }
    ASSERT_EQ(isolate.scheduler().PumpUntil(*future), FuturePumpResult::Completed);
    SCOPED_TRACE(operation);
    ExpectFutureAnswer(isolate, *future);
    EXPECT_EQ(execution.current_frame(), nullptr);
  }
}

TEST(NativeHostTest, SuspendedNativeTasksRetainStateAfterExternalInstanceRelease) {
  Isolate isolate(1);
  const auto baseline = isolate.heap().object_count();
  {
    Value value;
    RootRange root(isolate.heap(), &value, 1);
    const std::array arguments{Integer(4)};
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_IMAGE(), ASYNC_ENTRY, arguments, value));
    EXPECT_GT(isolate.scheduler().suspended_frame_count(), 0U);
    isolate.heap().Collect();
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_EQ(isolate.scheduler().PumpUntil(*future), FuturePumpResult::Completed);
    ExpectFutureAnswer(isolate, *future);
  }
  isolate.heap().Collect();
  EXPECT_EQ(isolate.heap().object_count(), baseline);
}

TEST_F(NativeAsyncTest, NativeAsyncErrorsKeepOriginalSourceAndAwaitBoundaries) {
  NativeExecution execution(*instance);
  const std::array arguments{Integer(7)};
  NativeValue result;
  ASSERT_EQ(Execute(ASYNC_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
  auto value = DecodeNativeValue(result);
  RootRange root(isolate.heap(), &value, 1);
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_EQ(isolate.scheduler().PumpUntil(*future), FuturePumpResult::Completed);
  ASSERT_EQ(future->state(), FutureState::Failed);
  const auto diagnostic = future->error_diagnostic();
  ASSERT_TRUE(diagnostic.has_value());
  EXPECT_EQ(diagnostic->status, ExecutionStatus::DivisionByZero);
  EXPECT_EQ(diagnostic->message, "division by zero");
  ASSERT_FALSE(diagnostic->stack_trace.empty());
  EXPECT_EQ(diagnostic->stack_trace.front().function, "fail");
  EXPECT_GT(diagnostic->stack_trace.front().line, 0U);
  EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 0U);
}

TEST(NativeHostTest, UnreachableNativeAwaitCyclesReleaseSnapshotsAndProgramState) {
  Isolate isolate(1);
  const auto baseline = isolate.heap().object_count();
  {
    const auto instance = NativeInstance::Instantiate(isolate, *ASYNC_IMAGE());
    ASSERT_TRUE(instance.has_value());
    NativeExecution execution(**instance);
    const std::array arguments{Integer(8)};
    NativeValue result;
    ASSERT_EQ(Execute(ASYNC_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
    EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 1U);
  }
  ExpectAsyncCleanup(isolate, baseline);
}

TEST_F(NativeAsyncTest, NativeAwaitSnapshotsRetainOnlyLiveDefinitions) {
  NativeExecution execution(*instance);
  const std::array arguments{Integer(9)};
  NativeValue result;
  ASSERT_EQ(Execute(ASYNC_ENTRY, execution, arguments, result), ExecutionStatus::Returned);
  auto value = DecodeNativeValue(result);
  RootRange root(isolate.heap(), &value, 1);
  EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 1U);
  EXPECT_LT(isolate.scheduler().saved_state_bytes(), 1024U);
  isolate.heap().Collect();
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_EQ(isolate.scheduler().PumpUntil(*future), FuturePumpResult::Completed);
  ExpectFutureAnswer(isolate, *future);
}

TEST(NativeHostTest, NativeAwaitReceivesHostThreadCompletionAfterInstanceRelease) {
  Isolate isolate(1);
  FutureCompletionEndpoint producer;
  ActiveProducer() = &producer;
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<Fetch>("fetch")));
  Value value;
  RootRange root(isolate.heap(), &value, 1);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_HOST_IMAGE(), ASYNC_HOST_ENTRY, {}, value));
  ActiveProducer() = nullptr;
  isolate.heap().Collect();
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  ASSERT_NO_FATAL_FAILURE(CompleteOnHostThread(isolate, *future, producer, 37));
  ExpectFutureAnswer(isolate, *future);
}
'''


class NativeObjectTest(CommandTestCase):
    directory_prefix = "vela-aot-原生 "

    def setUp(self) -> None:
        super().setUp()
        self.libraries = native_test_libraries(self.executable.parent)
        self.nm = toolchain_tools()["cxx"].parent / executable_name("llvm-nm")

    def command(self, arguments: list[str | Path], expected: int = 0) -> subprocess.CompletedProcess:
        return native_command(self, arguments, expected, cwd=self.directory)

    def test_production_runtime_excludes_development_testing_symbols(self) -> None:
        runtime = self.libraries[0]
        for selection in ("--defined-only", "--undefined-only"):
            symbols = self.command([self.nm, selection, "--extern-only", "--demangle", runtime]).stdout
            for name in ("vela::testing::", "TestBridge", "ExecuteNativeMock", "ExecuteNativeTest",
                         "InspectTestValue", "CaptureTestTrace", "ReadTestTrace",
                         "vela_development_v1_builtin"):
                with self.subTest(selection=selection, symbol=name):
                    self.assertNotIn(name, symbols)

    def emit(self, name: str, source: str) -> tuple[Path, dict]:
        entry = self.write(name + ".vela", source)
        object_file = self.directory / (name + (".obj" if sys.platform == "win32" else ".o"))
        exports = ["calculate", *{
            "callable_entry": ["globalCounter", "readGlobal", "retainCycle"],
            "async_entry": ["readTrace"],
            "async_failure_entry": list(ASYNC_FAILURE_EXPORTS.values()),
            "class_entry": ["createGraph", "createLink", "borrowedRecursion"],
            "callback_entry": ["savedCallbacks"],
            "closure_loop": ["readCalls", "privateCapture", "privateReferenceCapture",
                             "replacedBorrowedReference", "makeNullaryReader",
                             "invokeNullaryReader", "readNullaryTotal"],
            "integer_future": ["zero", "divide"],
            "global_leaf_entry": ["repair"],
            "integer_loop_entry": ["assignArray", "callArray", "weightedArray", "writeArray",
                                   "appendArray", "rootedArray"],
            "field_loop_entry": ["floatPrepare", "floatUpdate", "floatRootUpdate",
                                 "guardedPrefix", "guardedStatus"],
            "host_entry": HOST_ENTRY_EXTRA_EXPORTS,
            "reactivity": ["verify", "scopeLifecycle", "makeRead", "change", "replace", "list",
                           "startBatchWatch", "batchValue",
                           "argument", "constantReader", "useConstantReader",
                           "coreSetup", "coreChange", "coreFail", "coreRetry", "coreRecover", "coreDispose",
                           "borrowedUpdateGc", "borrowedUpdateFailure", "borrowedUpdateNested",
                           "borrowedUpdateReadonly",
                           "transientCapture", "transientBounds", "transientCollecting",
                           "transientRejectedWrite",
                           "makeClosureRootReader",
                           "deepSetup", "deepWork", "deepObsolete", "deepFail", "deepRecover",
                           "streamedReduction", "forwardedReduction", "forwardedReductionFailure", "boundReaderSum",
                           "fixedReadSetup", "fixedReadWrite", "computedArrayProjection",
                           "repeatedSignalSum",
                           "repeatedConditionalSum", "globalSignalSum",
                           "fixedReadVerify", "failingReadSetup", "failingReadWrite",
                           "countedWatchSetup", "countedWatchWrite", "countedWatchReplace", "countedWatchCount",
                           "readyWaveSetup", "readyWaveWrite", "readyWaveRead",
                           "additionSetup", "additionReadPrefix", "additionVerify",
                           "validationSetup", "validationWrite", "validationAddBranch",
                           "validationVerify", "validationDispose"],
        }.get(name, [])]
        self.command([self.executable, "build", entry, "--emit=obj",
                      *["--export=" + value for value in exports], "-o", object_file])
        symbols = self.command([self.nm, "--defined-only", "--extern-only", "-j", object_file]).stdout
        if sys.platform == "darwin":
            symbols = "\n".join(name.removeprefix("_") for name in symbols.splitlines())
        images = re.findall(r"\b(vela_aot_[a-f0-9]+_image)\b", symbols)
        self.assertEqual(len(images), 1, symbols)
        self.assertNotRegex(symbols, r"\bvela_aot_[a-f0-9]+_entry_[0-9]+\b")
        manifest = json.loads(Path(str(object_file) + ".aot.json").read_text(encoding="utf-8"))
        self.assertEqual(manifest["format_version"], 1)
        self.assertEqual(manifest["function_metrics_scope"], {
            "shadow_slots": "generic_entry",
            "root_stores": "generic_entry",
            "frame_bytes": "maximum_generated_body",
        })
        for function in manifest["functions"]:
            for metric in manifest["function_metrics_scope"]:
                self.assertIsInstance(function[metric], int)
        self.assertEqual(manifest["image"], images[0])
        self.assertEqual({entry["name"] for entry in manifest["exports"]}, set(exports))
        self.assertIn(manifest["exports"][0]["symbol"], symbols)
        self.assertTrue(Path(str(object_file) + ".h").is_file())
        entry.unlink()
        return object_file, manifest

    def test_bounded_host_entries_preserve_complete_invocation_contracts(self) -> None:
        object_file, manifest = self.emit("host_entry", HOST_ENTRY_SOURCE)
        host = HOST_ENTRY_TESTS.replace("HOST_IMAGE", manifest["image"])
        self.check_object_host(object_file, host, "[==========] 15 tests from 1 test suite ran.")

    def test_forwarded_closures_preserve_remainders_and_failure_prefixes(self) -> None:
        object_file, manifest = self.emit("closure_loop", CLOSURE_LOOP_SOURCE)
        host = CLOSURE_LOOP_TESTS.replace("CLOSURE_LOOP_IMAGE", manifest["image"])
        self.check_object_host(object_file, host, "[  PASSED  ] 4 tests.")

    def test_integer_async_returns_preserve_future_contracts(self) -> None:
        object_file, manifest = self.emit("integer_future", INTEGER_FUTURE_SOURCE)
        host = INTEGER_FUTURE_TESTS.replace("INTEGER_FUTURE_IMAGE", manifest["image"])
        self.check_object_host(object_file, host, "[  PASSED  ] 4 tests.")

    def test_empty_aggregate_evaluation_keeps_escapes_mutation_and_failures(self) -> None:
        self.check_collected_calculation("empty_aggregates", r"""
external func collect(): void;
let calls = 0;
func emptyMap(): int {
  const map: Map<int, int> = [:];
  const alias = map;
  let total = alias.size;
  for (const value in map.values()) { total += value; }
  for (const key in alias.keys()) { total += key; }
  return total;
}
func emptySet(): int {
  const set = Set<int>();
  let total = set.size;
  for (const value in set) { total += value; }
  return total;
}
func emptyArray(): int {
  const values: int[] = [];
  let total = values.length;
  for (const value in values) { total += value; }
  return total;
}
func escaped(): Map<int, int> { return [:]; }
func changed(): int {
  const map: Map<int, int> = [:];
  const alias = map;
  alias.set(7, 42);
  return map.get(7) ?? 0;
}
func effect(): int { calls++; return emptyMap(); }
func failure(): int {
  const map: Map<int, int> = [:];
  return 42 / map.size;
}
export func calculate(): int {
  if (emptyMap() != 0 || emptySet() != 0 || emptyArray() != 0 || changed() != 42 ||
      effect() != 0 || calls != 1) { return 0; }
  const first = escaped();
  const second = escaped();
  first.set(1, 42);
  collect();
  if (first.get(1) != 42 || second.size != 0) { return 0; }
  try { failure(); }
  catch (error: Error) { if (error.code == 'DivisionByZero') { return 42; } }
  return 0;
}
""")

    def check_object_host(self, object_file: Path, host: str,
                          expected_summary: str = "[  PASSED  ] 1 test.") -> None:
        name = object_file.stem + "_host"
        source = self.write(name + ".cc", f'#include "{object_file.name}.h"\n' + host)
        executable = self.directory / executable_name(name)
        compile_native_host(self, [source], executable, [object_file, *self.libraries],
                            NATIVE_TEST_INCLUDES, cwd=self.directory)
        self.assertIn(expected_summary, self.command([executable]).stdout)

    def check_collected_calculation(self, name: str, source: str) -> None:
        object_file, manifest = self.emit(name, source)
        host = COLLECTED_CALCULATION_TESTS.replace("CALCULATION_IMAGE", manifest["image"])
        self.check_object_host(object_file, host)

    def test_scalar_json_roots_preserve_type_errors_ranges_and_owned_strings(self) -> None:
        self.check_collected_calculation("scalar_json_roots", r"""
external func collect(): void;
func retained(source: string): JSONParseResult<int> { return JSON.safeParse<int>(source); }
export func calculate(): int {
  const escaped = retained('42');
  if (!escaped.success || escaped.value != 42) { return 0; }
  const minimum = JSON.safeParse<int>('-9223372036854775808');
  const maximum = JSON.safeParse<int>('9223372036854775807');
  if (!minimum.success || minimum.value != -9223372036854775808 ||
      !maximum.success || maximum.value != 9223372036854775807) { return 0; }
  if (JSON.parse<bool>('true') != true || JSON.parse<double>('1.5') != 1.5 ||
      JSON.parse<int?>('null') != null) { return 0; }
  const text = JSON.parse<string>('"retained🎮"');
  collect();
  if (text != 'retained🎮') { return 0; }
  const wrong = JSON.safeParse<int?>('false');
  if (wrong.success || wrong.error.code != 'type_mismatch' ||
      wrong.error.expected != 'int?' || wrong.error.actual != 'bool' ||
      wrong.error.path != '$' || wrong.error.offset != 0) { return 0; }
  const overflow = JSON.safeParse<int>('9223372036854775808');
  const hidden = JSON.safeParse<dynamic>('{"x":9223372036854775808,"x":1}');
  if (overflow.success || overflow.error.code != 'number_out_of_range' ||
      hidden.success || hidden.error.code != 'number_out_of_range') { return 0; }
  return 42;
}
""")

    def test_nested_json_constructors_validate_before_effects_and_keep_children_rooted(self) -> None:
        self.check_collected_calculation("nested_json_constructors", r"""
external func collect(): void;
let calls = 0;
class Row {
  value: int; text: string;
  constructor { calls++; collect(); }
}
class Box<T> { value: T; constructor { calls += 100; collect(); } }
class Flag { value: bool; constructor { calls += 10; collect(); } }
class Root { left: Box<Row[]>; right: Flag; constructor { calls += 1000; collect(); } }
func inspect(source: string): int {
  calls = 0;
  const result = JSON.safeParse<Root>(source);
  if (!result.success) {
    return calls == 0 && result.error.code == 'type_mismatch' &&
        result.error.path == '$.right.value' ? 42 : 0;
  }
  collect();
  const row = result.value.left.value[0];
  return calls == 1111 && result.value.right.value &&
      row.value == 42 && row.text == 'retained🎮' ? 42 : 0;
}
export func calculate(): int {
  if (inspect('{"left":{"value":[{"value":42,"text":"retained🎮"}]},"right":{"value":true}}') != 42) {
    return 0;
  }
  if (inspect('{"left":{"value":[{"value":42,"text":"retained🎮"}]},"right":{"value":0}}') != 42) {
    return 0;
  }
  return 42;
}
""")

    def test_nested_json_arrays_keep_distinct_bindings_and_order(self) -> None:
        self.check_collected_calculation("nested_json_arrays", r"""
external func collect(): void;
let order = 0;
class Row {
  id: int; text: string? = 'default';
  constructor { order = order * 10 + this.id; collect(); }
}
class Batch {
  rows: Row?[][]; last: Row; more: Row[];
  constructor { order = order * 10 + 5; collect(); }
}
export func calculate(): int {
  const invalid = JSON.safeParse<Batch>(
      '{"rows":[[{"id":1}],[],[null,{"id":2}]],"last":{"id":3},"more":[{"id":false}]}');
  if (invalid.success || order != 0 || invalid.error.path != '$.more[0].id') { return 0; }
  const result = JSON.safeParse<Batch>(
      '{"rows":[[{"id":1}],[],[null,{"text":"two","id":2}]],"last":{"id":3},"more":[{"id":false,"id":4}]}');
  if (!result.success || order != 12345) { return 0; }
  collect();
  const batch = result.value;
  const first = batch.rows[0][0];
  const second = batch.rows[2][1];
  return first != null && first.text == 'default' && batch.rows[1].length == 0 &&
      batch.rows[2][0] == null && second != null && second.text == 'two' &&
      batch.last.id == 3 && batch.more[0].id == 4 ? 42 : 0;
}
""")

    def test_scalar_json_array_binds_ordered_and_reordered_fields_before_construction(self) -> None:
        self.check_collected_calculation("json_scalar_array_fields", r"""
external func collect(): void;
let order = 0;
class Row {
  value: int;
  text: string? = 'default';
  constructor { order = order * 10 + this.value; collect(); }
}
func errorAt(source: string, code: string, path: string, offset: int?): bool {
  const result = JSON.safeParse<Row?[]>(source);
  return !result.success && order == 0 && result.error.code == code &&
      result.error.path == path && result.error.offset == offset;
}
export func calculate(): int {
  if (!errorAt('[{"value":1,"text":"a"},{"text":true,"value":false}]',
               'type_mismatch', '$[1].value', 45)) { return 0; }
  if (!errorAt('[{"extra":true,"text":false}]', 'missing_field', '$[0].value', null)) {
    return 0;
  }
  if (!errorAt('[{"value":false,"extra":true,"text":null}]',
               'unknown_field', '$[0].extra', 16)) { return 0; }
  const empty = JSON.safeParse<Row?[]>('[]');
  const nulls = JSON.safeParse<Row?[]>('[null,null]');
  if (!empty.success || empty.value.length != 0 || !nulls.success ||
      nulls.value.length != 2 || nulls.value[0] != null || nulls.value[1] != null ||
      order != 0) { return 0; }
  const result = JSON.safeParse<Row?[]>(
      '[{"value":1,"text":"a"},null,{"text":null,"value":2},{"value":false,"value":3}]');
  if (!result.success || order != 123) { return 0; }
  collect();
  const rows = result.value;
  const first = rows[0];
  const second = rows[2];
  const third = rows[3];
  return rows.length == 4 && rows[1] == null && first != null && first.text == 'a' &&
      second != null && second.text == null && third != null && third.text == 'default' ? 42 : 0;
}
""")

    def test_weighted_projections_preserve_ordered_failures_and_tail(self) -> None:
        self.check_collected_calculation("weighted_projections", """
struct Pair { x: int; y: int; }
func pairs(values: Pair[], initial: int): int {
  let total = initial;
  for (let i = 0; i < values.length; i++) {
    const value = values[i];
    total += (i + 1) * (value.x + value.y);
  }
  return total;
}
func scaled(values: double[], initial: int): int {
  let total = initial;
  for (let i = 0; i < values.length; i++) { total += (i + 1) * (values[i] * 1.5).toInt(); }
  return total;
}
export func calculate(): int {
  const values: Pair[] = [];
  const numbers: double[] = [];
  if (pairs(values, -7) != -7 || scaled(numbers, -7) != -7) { return 0; }
  for (let i = 0; i < 1031; i++) {
    values.push(Pair(x: i, y: 3 - i));
    numbers.push(-2.5);
  }
  const expected = 3 * 1031 * 1032 / 2;
  if (pairs(values, 7) != expected + 7 || scaled(numbers, -7) != -expected - 7) { return 0; }
  values[523] = Pair(x: 2147483648, y: -2147483645);
  numbers[523] = 2147483648.0;
  if (pairs(values, 7) != expected + 7 ||
      scaled(numbers, 0) != -expected + 524 * 3221225475) { return 0; }
  values[523] = Pair(x: 9223372036854775807, y: 1);
  try { pairs(values, 0); return 0; }
  catch (error: Error) { if (error.code != 'IntegerOverflow') { return 0; } }
  numbers[524] = Math.pow(-1.0, 0.5);
  try { scaled(numbers, 0); return 0; }
  catch (error: Error) { if (error.code != 'InvalidNumericConversion') { return 0; } }
  numbers[523] = 1000000000000000000.0;
  try { scaled(numbers, 0); return 0; }
  catch (error: Error) { if (error.code != 'IntegerOverflow') { return 0; } }
  const cancel: Pair[] = [];
  for (let i = 0; i < 512; i++) { cancel.push(Pair(x: 0, y: 0)); }
  cancel[0] = Pair(x: 3, y: 0);
  cancel[1] = Pair(x: 3, y: 0);
  cancel[2] = Pair(x: -3, y: 0);
  try { pairs(cancel, 9223372036854775800); return 0; }
  catch (error: Error) { return error.code == 'IntegerOverflow' ? 42 : 0; }
}
""")

    def test_bounded_foreach_sum_preserves_chunk_limits_and_overflow_prefix(self) -> None:
        self.check_collected_calculation("bounded_foreach_sum", """
func sum(values: int[], initial: int): int {
  let total = initial;
  try { values.forEach(value => { total += value; }); }
  catch (error: Error) { return total; }
  return total;
}
export func calculate(): int {
  const values: int[] = [];
  if (sum(values, -3) != -3) { return 0; }
  for (let index = 0; index < 1025; index++) {
    values.push(1);
    if (index == 63 || index == 1023 || index == 1024) {
      if (sum(values, 7) != index + 8) { return 0; }
    }
  }
  const wide: int[] = [];
  for (let index = 0; index < 2051; index++) { wide.push(2147483647); }
  if (sum(wide, 0) != 2147483647 * 2051) { return 0; }
  if (sum([1, 2, -2], 9223372036854775805) != 9223372036854775806) { return 0; }
  if (sum([-1, 2], -3) != -2) { return 0; }
  return 42;
}
""")

    def test_bounded_reduce_resumes_with_the_completed_sum(self) -> None:
        self.check_collected_calculation("bounded_reduce_sum", """
func sum(values: int[], initial: int): int {
  return values.reduce((total, value) => total + value, initial);
}
export func calculate(): int {
  if (sum([], -3) != -3 || sum([-1, 2], -3) != -2) { return 0; }
  const values: int[] = [];
  const wide: int[] = [];
  for (let i = 0; i < 2051; i++) {
    values.push(1);
    wide.push(2147483647);
    if ((i == 63 || i == 1023 || i == 1024) && sum(values, 7) != i + 8) { return 0; }
  }
  if (sum(values, 9) != 2060 || sum(wide, 9) != 2147483647 * 2051 + 9) { return 0; }
  try { sum([9223372036854775807, 1, -1], 0); return 0; }
  catch (error: Error) { if (error.code != 'IntegerOverflow') { return 0; } }
  return 42;
}
""")

    def test_integer_search_and_subtraction_sort_preserve_checked_array_semantics(self) -> None:
        self.check_collected_calculation("integer_array_search_sort", """
func find(values: int[], input: int): int {
  const key = input;
  return values.findIndex(value => key == value);
}
export func calculate(): int {
  const values: int[] = [];
  for (let i = 0; i < 1031; i++) { values.push(i); }
  if (find(values, -3) != -1 || values.includes(4294967296)) { return 0; }
  values.push(1025); values.push(-3);
  if (find(values, 1025) != 1025 || find(values, 3000) != -1 ||
      values.find(v => v == -3) != -3 || values.every(v => v != -3)) { return 0; }
  const mixed = [6, -7, 12, 6, -7];
  const alias = mixed;
  mixed.sort((a, b) => a - b);
  if (alias.join() != '-7,-7,6,6,12') { return 0; }
  alias.sort((a, b) => b - a);
  if (mixed.join() != '12,6,6,-7,-7') { return 0; }
  const empty: int[] = [];
  empty.sort((a, b) => a - b);
  if (find(empty, 0) != -1) { return 0; }
  const wide = [0, 9223372036854775807, -9223372036854775808];
  try { wide.sort((a, b) => b - a); return 0; }
  catch (error: Error) { if (error.code != 'IntegerOverflow') { return 0; } }
  return wide[0] == 0 && wide[1] == 9223372036854775807 && wide[2] == -9223372036854775808 ? 42 : 0;
}
""")

    def test_element_rewrites_keep_array_ranges_and_bounds(self) -> None:
        self.check_collected_calculation("element_rewrites", """
func move(values: int[], from: int, to: int): void {
  const alias = values;
  const element = values[from];
  alias[to] = element;
}
func copy(source: int[], target: int[]): void { target[0] = source[0]; }
func sum(values: int[]): int {
  let total = 0;
  for (const element in values) { total = total + element; }
  return total;
}
export func calculate(): int {
  const wide = [-4294967296, 4294967296];
  move(wide, 0, 1);
  if (wide[1] != -4294967296) { return 0; }
  const narrow: int[] = [];
  for (let index = 0; index < 2051; index++) { narrow.push(1); }
  move(narrow, 0, 2050);
  if (sum(narrow) != 2051) { return 0; }
  copy(wide, narrow);
  if (sum(narrow) != -4294967296 + 2050) { return 0; }
  try { move(narrow, 0, 2051); return 0; }
  catch (error: Error) { if (error.code != 'IndexOutOfBounds') { return 0; } }
  return narrow[2050] == 1 ? 42 : 0;
}
""")

    def test_collection_queries_share_boxed_borrowed_and_identity_key_semantics(self) -> None:
        self.check_collected_calculation("collection_key_queries", """
external func collect(): void;
struct Key { first: int; second: int; }
struct Other { first: int; second: int; }
class Item { id: int; }
export func calculate(): int {
  const set = Set<Key>(); const map = Map<Key, int>(); const mixed = Set<dynamic>();
  const objects = Set<Item>(); const first = Item(id: 1); const second = Item(id: 1);
  objects.add(first);
  for (let i = 0; i < 128; i++) {
    const key = Key(first: i, second: -i);
    set.add(key); map.set(key, i); mixed.add(key);
  }
  mixed.add(42); mixed.add(42.0); mixed.add(first);
  collect();
  for (let i = 0; i < 128; i++) {
    const copy = Key(first: i, second: -i);
    const miss = Key(first: i, second: -i - 1);
    if (!set.has(copy) || !mixed.has(copy) || map.get(copy) != i ||
        set.has(miss) || map.has(miss) || mixed.has(Other(first: i, second: -i))) { return 0; }
  }
  const key = Key(first: 0, second: 0);
  if (!set.delete(key) || set.delete(key) || set.has(key) || !set.add(key) ||
      !set.has(key) || !map.delete(key) || map.delete(key)) { return 0; }
  return mixed.delete(42.0) && mixed.has(42) && !mixed.has(42.0) &&
         objects.has(first) && !objects.has(second) && mixed.has(first) && !mixed.has(second) ? 42 : 0;
}
""")

    def test_double_map_keys_preserve_numeric_tags_nan_and_zero(self) -> None:
        self.check_collected_calculation("double_map_keys", r"""
external func collect(): void;
func typed(map: Map<double, int>, key: double, value: int): void { map.set(key, value); }
export func calculate(): int {
  const map = Map<double, int>();
  const nan = Math.pow(-1.0, 0.5);
  typed(map, nan, 1); typed(map, -nan, 4);
  typed(map, -0.0, 2); typed(map, 0.0, 3);
  for (let i = 1; i < 128; i++) { typed(map, i.toDouble(), i); }
  collect();
  if (map.get(nan) != 4 || map.get(0.0) != 3 || map.get(63.0) != 63) { return 0; }
  const mixed = Map<dynamic, int>();
  mixed.set(1, 1); mixed.set(1.0, 2); mixed.set(nan, 3); mixed.set(-nan, 4);
  collect();
  if (mixed.size != 3 || mixed.get(1) != 1 || mixed.get(1.0) != 2 || mixed.get(nan) != 4) {
    return 0;
  }
  return 42;
}
""")
    def test_collection_snapshots_copy_word_fields_in_insertion_order(self) -> None:
        self.check_collected_calculation("word_field_snapshots", """
external func collect(): void;
struct Sample { id: int; weight: double; }
export func calculate(): int {
  const first = Sample(id: -17, weight: -0.5);
  const second = Sample(id: 9223372036854775807, weight: 3.25);
  const set = Set<Sample>();
  set.add(first); set.add(second); set.delete(first); set.add(first);
  const snapshot = set.values();
  if (snapshot.length != 2 || snapshot[0] != second || snapshot[1] != first) { return 0; }
  snapshot[1].id = 42;
  if (!set.has(first) || set.has(snapshot[1])) { return 0; }
  const map = Map<int, Sample>(); map.set(0, second); map.set(1, first);
  const projected = map.values(); map.clear(); set.clear(); collect();
  return projected[0].id == 9223372036854775807 && projected[0].weight == 3.25 &&
         projected[1] == first && snapshot[1].weight == -0.5 && snapshot[1].id == 42 ? 42 : 0;
}
""")

    def test_integer_filter_keeps_order_capacity_and_callback_effects_across_chunks(self) -> None:
        self.check_collected_calculation("integer_filter_chunks", """
external func collect(): void;
func below(values: int[], threshold: int): int[] {
  const limit = threshold; return values.filter(value => value < limit);
}
export func calculate(): int {
  const values: int[] = [];
  for (let i = 0; i < 2051; i++) { values.push((i % 5) - 2); }
  const matches = below(values, 0);
  if (matches.capacity < values.length || matches.length != 821) { return 0; }
  for (let i = 0; i < matches.length; i++) {
    if (matches[i] != (i % 2) - 2) { return 0; }
  }
  const none = below(values, -2); const all = below(values, 3);
  if (none.length != 0 || all.length != values.length || all[2050] != -2) { return 0; }
  values[0] = 42; collect();
  if (matches[0] != -2 || all[0] != -2) { return 0; }
  let visits = 0;
  const mutated = [1, 2];
  try { mutated.filter(x => { visits++; mutated.push(x); return true; }); return 0; }
  catch (error: Error) { if (error.code != 'ConcurrentModification') { return 0; } }
  return visits == 1 && mutated.length == 3 && below([], 1).length == 0 ? 42 : 0;
}
""")

    def test_filter_keeps_private_reference_output_alive_during_callback_collection(self) -> None:
        self.check_collected_calculation("filter_reference_output", """
external func collect(): void;
class Row { value: int; }
func filter(values: Row[]): Row[] {
  return values.filter(row => { collect(); return row.value % 2 != 0; });
}
func mutate(values: Row[]): Row[] {
  return values.filter(row => { values.push(row); return true; });
}
export func calculate(): int {
  const values = [Row(value: 1), Row(value: 2), Row(value: 41)];
  const selected = filter(values);
  if (selected.length != 2 || selected.capacity < values.length || filter([]).length != 0) {
    return 0;
  }
  try { mutate(values); return 0; }
  catch (error: Error) { if (error.code != 'ConcurrentModification') { return 0; } }
  values.clear(); collect();
  return selected[0].value + selected[1].value;
}
""")

    def test_bounded_array_scans_preserve_hits_and_bounds_failures(self) -> None:
        self.check_collected_calculation("array_scan_boundaries", """
external func collect(): void;
func left(values: int[], index: int, pivot: int): int {
  while (values[index] < pivot) { index++; }
  return index;
}
func right(values: int[], index: int, pivot: int): int {
  while (values[index] > pivot) { index--; }
  return index;
}
export func calculate(): int {
  const values: int[] = [];
  for (let index = 0; index < 2051; index++) { values.push(0); }
  values[0] = -1; values[2050] = 1;
  collect();
  if (left(values, 0, 1) != 2050 || right(values, 2050, -1) != 0) { return 0; }
  if (left(values, 2050, 1) != 2050 || right(values, 0, -1) != 0) { return 0; }
  if (left(values, 2049, 1) != 2050 || right(values, 1, -1) != 0) { return 0; }
  let errors = 0;
  try { left([], 0, 1); } catch (error: Error) {
    if (error.code == 'IndexOutOfBounds') { errors++; }
  }
  try { left(values, 0, 2); } catch (error: Error) {
    if (error.code == 'IndexOutOfBounds') { errors++; }
  }
  try { right(values, 2050, -2); } catch (error: Error) {
    if (error.code == 'IndexOutOfBounds') { errors++; }
  }
  try { right(values, -1, -1); } catch (error: Error) {
    if (error.code == 'IndexOutOfBounds') { errors++; }
  }
  return errors == 4 ? 42 : 0;
}
""")

    def test_bounded_array_validation_preserves_mismatch_and_overflow_order(self) -> None:
        self.check_collected_calculation("bounded_array_validation", """
external func collect(): void;
class Row { base: int; values: int[]; }
func firstMismatch(row: Row, count: int): int {
  const values = row.values;
  for (let index = 0; index < count; index++) {
    if (values[index] != row.base + index) { return index; }
  }
  return -1;
}
export func calculate(): int {
  const values: int[] = [];
  for (let index = 0; index < 2051; index++) { values.push(-20 + index); }
  const row = Row(base: -20, values: values);
  collect();
  if (firstMismatch(row, 0) != -1 || firstMismatch(row, values.length) != -1) { return 0; }
  values[1024] = 1; values[1025] = 2;
  if (firstMismatch(row, values.length) != 1024) { return 0; }
  const high = Row(base: 9223372036854775807, values: [1, 2, 3]);
  if (firstMismatch(high, 3) != 0) { return 0; }
  high.values[0] = high.base;
  try { firstMismatch(high, 3); return 0; }
  catch (error: Error) { if (error.code != 'IntegerOverflow') { return 0; } }
  high.values.pop(); high.values.pop();
  try { firstMismatch(high, 3); return 0; }
  catch (error: Error) { if (error.code != 'IndexOutOfBounds') { return 0; } }
  return 42;
}
""")

    def test_array_to_byte_data_copy_preserves_the_completed_prefix(self) -> None:
        self.check_collected_calculation("byte_copy_prefix", """
external func collect(): void;
func copy(source: int[], view: ByteData, count: int): void {
  for (let index = 0; index < count; index++) {
    view.setInt64(index * 8, source[index], endian: Endian.host);
  }
}
export func calculate(): int {
  const source: int[] = [];
  for (let index = 0; index < 1025; index++) { source.push(index + 1); }
  const view = ByteData.view(ByteArray(1026 * 8 + 1), offset: 1);
  copy([], view, 0);
  try { copy(source, view, 1026); return 0; }
  catch (error: Error) { if (error.code != 'IndexOutOfBounds') { return 0; } }
  collect();
  for (let index = 0; index < 1025; index++) {
    if (view.getInt64(index * 8, endian: Endian.host) != index + 1) { return 0; }
  }
  return view.getInt64(1025 * 8, endian: Endian.host) == 0 ? 42 : 0;
}
""")

    def test_map_initialization_preserves_values_and_failure_publication(self) -> None:
        self.check_collected_calculation("private_map_result", """
external func collect(): void;
struct Pair { first: int; second: double; }
class Item { value: int; }
struct Record { item: Item; }
class Failure {}
let visits = 0;
export func calculate(): int {
  const input = [1, 2, 3, 4, 5];
  const values = input.map(x => Pair(first: x, second: x.toDouble() + 0.5));
  const references = input.map(x => { collect(); return Record(item: Item(value: x)); });
  let saved = [42.0];
  try {
    saved = input.map(x => {
      visits++;
      if (x == 3) { collect(); throw Failure(); }
      return x.toDouble();
    });
    return 0;
  } catch (error: Failure) {}
  collect();
  return visits == 3 && saved.length == 1 && saved[0] == 42.0 &&
         values[0].first == 1 && values[4].second == 5.5 &&
         references[0].item.value == 1 && references[4].item.value == 5 ? 42 : 0;
}
""")

    def test_materialized_arguments_share_mutable_captures(self) -> None:
        self.check_collected_calculation("shared_captures", """
func retain(first: () => int, second: () => int): (() => int)[] {
  return [first, second];
}

func callbacks(initial: int): (() => int)[] {
  let counter = initial;
  return retain(
    () => { counter += 1; return counter; },
    () => { counter += 2; return counter; },
  );
}

export func calculate(): int {
  const result = callbacks(39);
  return result[0]() == 40 ? result[1]() : 0;
}
""")

    def test_mutable_string_literal_append_preserves_utf8_across_growth(self) -> None:
        self.check_collected_calculation("literal_append", r"""
external func collect(): void;
export func calculate(): int {
  const output = String();
  const block = '中\0😀';
  let expected = '';
  for (let index = 0; index < 257; index++) {
    output.append(block);
    expected += block;
  }
  const first = output.toString();
  collect();
  output.append('界');
  if (first != expected || first.byteLength != 2056 || first.length != 771 ||
      output.toString() != expected + '界') { return 0; }
  return 42;
}
""")

    def test_typed_string_queries_preserve_unicode_bounds_and_gc(self) -> None:
        self.check_collected_calculation("typed_string_queries", r"""
external func collect(): void;
export func calculate(): int {
  const source = 'A中😀\0B';
  if (source.indexOf('😀') != 2 || source.indexOf('中😀') != 1 ||
      source.indexOf('') != 0 || source.indexOf('missing') != -1 ||
      source.slice(1, 4) != '中😀\0' || source.slice(5, 5) != '') { return 0; }
  for (const bounds in [[-1, 0], [2, 1], [0, 6], [4294967296, 4294967296]]) {
    try { source.slice(bounds[0], bounds[1]); return 0; }
    catch (error: Error) { if (error.code != 'IndexOutOfBounds') { return 0; } }
  }
  const needle = 'xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx${42}中';
  const text = 'before:${needle}:after';
  collect();
  const found = text.indexOf(needle);
  const sliced = text.slice(7, 7 + needle.length);
  collect();
  return found == 7 && sliced == needle ? 42 : 0;
}
""")

    def test_flat_structs_copy_inline_values_and_mutate_locations_under_gc(self) -> None:
        self.check_collected_calculation("flat_structs", """
external func collect(): void;
class Stop {}
interface CounterApi { add(): int; read(): int; }
struct Counter implements CounterApi {
  value: int;
  text: string;
  add(): int { this.value++; collect(); return this.value; }
  read(): int { return this.value; }
  advance(observe: () => void): void {
    this.text = 'kept'.toUpperCase();
    this.value++;
    observe();
    this.value++;
  }
  fail(): void { this.value++; collect(); throw Stop(); }
}
struct Pair<T> { counter: T; other: int; }
class Holder { pair: Pair<Counter>; }
func copy(value: Pair<Counter>): Pair<Counter> { collect(); return value; }
export func calculate(): int {
  let local = Counter(value: 1, text: '');
  local.advance(() => { collect(); });
  if (local.value != 3 || local.text != 'KEPT') { return -1; }
  const saved = local;
  if (saved.add() != 4 || saved.value != 3) { return -2; }
  const bound = local.add;
  const boxed: CounterApi = local;
  if (bound() != 4 || bound() != 5 || boxed.add() != 4 || boxed.read() != 4) { return -3; }
  const holder = Holder(pair: Pair(counter: local, other: 0));
  const items = [copy(holder.pair)];
  items[0].counter.advance(() => {
    items[0].other = items[0].counter.value;
    for (let i = 0; i < 40; i++) { items.push(holder.pair); }
    collect();
  });
  holder.pair.counter.add();
  try { items[0].counter.fail(); } catch (error: dynamic) {}
  const snapshot = copy(items[0]);
  collect();
  if (snapshot.counter.value != 6 || snapshot.other != 4 || holder.pair.counter.value != 4) { return -4; }
  const erased: dynamic = snapshot;
  erased.counter = Counter(value: 40, text: 'boxed');
  collect();
  const restored = erased as Pair<Counter>;
  return restored.counter.value + local.value - 1;
}
""")

    def test_struct_leaf_methods_preserve_writes_before_arithmetic_failure(self) -> None:
        self.check_collected_calculation("struct_leaf_failure", """
external func collect(): void;
struct Body {
  x: int;
  y: int;
  update(x: int, y: int): void {
    this.x += x;
    this.y += y;
  }
}
func run(values: Body[]): void {
  const size = values.length;
  for (let i = 0; i < size; i++) { values[i].update(1, 1); }
}
export func calculate(): int {
  const values = [Body(x: 18, y: 0), Body(x: 20, y: 9223372036854775807),
                  Body(x: 57, y: 2)];
  try { run(values); return -1; }
  catch (error: Error) {
    if (error.code != 'IntegerOverflow') { return -2; }
  }
  collect();
  if (values[0].y != 1 || values[1].y != 9223372036854775807 ||
      values[2].x != 57 || values[2].y != 2) { return -3; }
  return values[0].x + values[0].y + values[1].x + 1;
}
""")

    def test_inherited_constructors_preserve_defaults_generics_and_factories(self) -> None:
        self.check_collected_calculation("inherited_constructors", """
external func collect(): void;
let calls = 0;
func initial(): int { calls++; collect(); return 40; }
class Base<T> {
  value: T;
  values: int[] = [];
  constructor { collect(); }
}
class Leaf<U> extends Base<U> {  #state: int = 1;   bonus: int = 2; constructor {} }
class Forwarded extends Base<int> {
  bonus: int = 2;
  constructor(super.value, this.bonus) { collect(); }
}
class Explicit {
  value: int;
  constructor(value: int = initial(), answer: int = value + 2) { this.value = answer; collect(); }
}
class Middle extends Explicit { bonus: int = 2; constructor {} }
class Child extends Middle { extra: int = 0; }
class Panel { const title: string; constructor(this.title) { collect(); } }
[Reflect]
class TitledPanel extends Panel {
  const prefix: string;

  const #header: string;

  constructor(this.prefix, raw: string) { super(title: '${this.prefix}: ${raw}'); this.#header = '[${this.title}]'; }
  read(): string { return this.#header; }
}
func build<P, C extends Base<P>>(value: P, factory: (P) => C): C { return factory(value); }
export func calculate(): int {
  const generated = build(value: 40, factory: Leaf);
  generated.values.push(2);
  const omitted = Child();
  const supplied = Child(answer: 42, value: 0);
  const decoded = JSON.parse<Leaf<int>>('{"value":42}');
  const forwarded = Forwarded(40);
  const decodedForward = JSON.parse<Forwarded>('{"value":40}');
  const panel = TitledPanel('Vela', 'panel');
  const dynamicPanel: dynamic = panel;
  try { dynamicPanel.prefix = 'changed'; return 0; }
  catch (error: Error) { if (error.code != 'TypeError') { return 0; } }
  const field = Reflect.typeInfo<TitledPanel>().findField('prefix');
  if (field == null) { return 0; }
  if (field.getValue(panel) != 'Vela') { return 0; }
  try { field.setValue(panel, 'changed'); return 0; }
  catch (error: Error) { if (error.code != 'ReflectionAccessDenied') { return 0; } }
  collect();
  return calls == 1 && omitted.value == 42 && supplied.value == 42 && decoded.value == 42 &&
         forwarded.value + forwarded.bonus == 42 && decodedForward.value + decodedForward.bonus == 42 &&
         panel.read() == '[Vela: panel]'
      ? generated.value + generated.values[0] : 0;
}
""")

    def test_nullable_defaults_link_and_execute_without_compiler_state(self) -> None:
        self.check_collected_calculation("nullable_defaults", r"""
external func collect(): void;
class Base { label: string?; }
class View extends Base { surface: int?; }
class Bound { const value: int?; constructor(this.value) {} }
func optional(value: int?): int { return value ?? 21; }
export func calculate(): int {
  const view = View();
  const bound = Bound();
  collect();
  return view.label == null && view.surface == null && bound.value == null
      ? optional() + optional(21) : 0;
}
""")

    def test_math_and_utf8_byte_apis_link_and_execute_without_compiler_state(self) -> None:
        self.check_collected_calculation("math_string_bytes", r"""
external func collect(): void;
export func calculate(): int {
  const value = 'A中😀e\u0301\0';
  const slice: (int, int) => string = value.sliceBytes;
  const replace: (int, int, string) => string = value.replaceBytes;
  const offset: (int) => int? = value.byteOffsetAt;
  const trim: () => string = ' \u3000中\u0085'.trim;
  const angle: (double, double) => double = Math.atan2;
  const integerMin: (int, int) => int = Math.min;
  const doubleMin: (double, double) => double = Math.min;
  collect();
  if (slice(1, 8) != '中😀' || replace(1, 4, value) != 'AA中😀e\u0301\0😀e\u0301\0' ||
      value.isCodePointBoundary(2) || !value.isCodePointBoundary(value.byteLength) ||
      offset(2) != 4 || offset(6) != 12 || offset(-1) != null || trim() != '中' ||
      Math.abs(angle(1.0, -1.0) - Math.PI * 0.75) > 0.000000000001 ||
      Math.abs(Math.cbrt(-8.0) + 2.0) > 0.000000000001 || Math.hypot(3.0, 4.0) != 5.0 ||
      Math.remainder(7.0, 2.0) != -1.0 || Math.remainder(-4.0, 2.0).toString() != '-0' ||
      integerMin(42, 43) != 42 || doubleMin(42.0, 43.0) != 42.0 ||
      Math.max(41, 42) != 42 || Math.clamp(43, 0, 42) != 42 || Math.abs(-42) != 42) {
    return 0;
  }
  try { value.replaceBytes(2, 4, 'invalid'); }
  catch (error: Error) { return error.code == 'IndexOutOfBounds' ? 42 : 0; }
  return 0;
}
""")

    def test_private_record_arrays_execute_without_compiler_state(self) -> None:
        object_file, manifest = self.emit("record_arrays", RECORD_ARRAY_SOURCE)
        self.check_object_host(object_file, RECORD_ARRAY_TESTS.replace("RECORD_IMAGE", manifest["image"]))

    def test_reactivity_and_host_list_bindings_execute_without_compiler_state(self) -> None:
        object_file, manifest = self.emit("reactivity", REACTIVITY_SOURCE)
        host = REACTIVITY_TESTS.replace("REACTIVITY_IMAGE", manifest["image"])
        self.check_object_host(object_file, host, "[  PASSED  ] 20 tests.")

    def test_integer_batch_arguments_preserve_ranges_and_owned_removals(self) -> None:
        self.check_collected_calculation("integer_batch", r"""
external func collect(): void;
struct BoxedItem { value: int; }
func same(a: dynamic, b: dynamic): bool { return a == b; }
export func calculate(): int {
  if (!same(BoxedItem(value: 42), BoxedItem(value: 42))) { return 0; }
  const values = [1, 2, 3, 4];
  const maximum = 9223372036854775807;
  if (values.push(5, maximum) != 6 || values.unshift(-2, -1) != 8) { return 0; }
  const removed = values.splice(-3, 2, values[1], values[0], 42);
  collect();
  if (removed.length != 2 || removed[0] != 4 || removed[1] != 5 ||
      values.length != 9 || values[5] != -1 || values[6] != -2 || values[8] != maximum) { return 0; }
  const copy = values.splice(7);
  values.clear();
  if (values.push(5, 4, 7, 4) != 4 || values.splice(deleteCount: 2)[1] != 4) { return 0; }
  collect();
  try { copy.push(1, 2); return copy[1] + copy[2]; }
  catch (error: Error) { return error.code == 'IntegerOverflow' ? copy[0] : 0; }
}
""")

    def test_array_predicates_preserve_refined_layouts_without_compiler_state(self) -> None:
        object_file, manifest = self.emit("array_search", """
class Item { value: int; }
struct SearchRecord { first: int; second: double?; }
func checkOptional(values: int[]?): int {
  const filtered = values?.filter(value => value > 0);
  const found = values?.find(value => value > 0);
  const included = values?.includes(42);
  if (values == null) {
    return filtered == null && found == null && included == null ? 21 : 0;
  }
  return filtered != null && filtered[0] == 42 && found == 42 && included == true ? 21 : 0;
}
export func calculate(): int {
  const mixed: dynamic[] = [Item(value: 42), 1, null];
  const items: Item[] = mixed.filter(value => {
    if (value is Item) { return true; } return false;
  });
  const erased: dynamic = mixed;
  const integers: int[] = erased.filter((value: dynamic) => {
    if (value is int) { return true; } return false;
  }) as int[];
  const found: Item? = mixed.find(value => value is Item);
  const nullable: int?[] = [null, 42];
  const present: int[] = nullable.filter(value => value != null);
  if (items.length != 1 || integers[0] != 1 || found == null ||
      !items.includes(found) || !mixed.includes(null) || present[0] != 42) { return 0; }
  const nan = Math.pow(-1.0, 0.5);
  const needle: double? = nan;
  const zero: double? = 0.0;
  const absent: double? = null;
  const numbers: double?[] = [nan, -0.0, null];
  if (!numbers.includes(needle) || !numbers.includes(zero) || !numbers.includes(absent)) {
    return 0;
  }
  const record = SearchRecord(first: 1, second: nan);
  const same = SearchRecord(first: 1, second: nan);
  const records = [record, SearchRecord(first: 2, second: null)];
  if (record == same || !records.includes(same) ||
      !records.includes(SearchRecord(first: 2, second: null))) { return 0; }
  const values = [10, 20, 30];
  const empty: int[] = [];
  const flags = [true, false];
  if (!values.includes(20, -2) || values.includes(10, -2) ||
      !values.includes(10, -9223372036854775807 - 1) ||
      values.includes(30, 9223372036854775807) || empty.includes(0) ||
      flags.includes(true, 1) || !flags.includes(false, 1)) { return 0; }
  return checkOptional(null) + checkOptional([found.value]);
}
""")
        host = r'''
#include <gtest/gtest.h>
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
extern "C" const vela::runtime::NativeImage* SEARCH_IMAGE() noexcept;
TEST(ArraySearchAotTest, RetainsPredicateTypesAcrossCollection) {
  vela::runtime::Isolate isolate(1);
  const auto instance = vela::runtime::NativeInstance::Instantiate(isolate, *SEARCH_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  const auto entry = (*instance)->FindFunction("calculate");
  ASSERT_TRUE(entry);
  for (int iteration = 0; iteration < 2; ++iteration) {
    isolate.heap().Collect();
    const auto result = vela::runtime::ExecuteNativeFunction(**instance, *entry);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
  }
}
'''.replace("SEARCH_IMAGE", manifest["image"])
        self.check_object_host(object_file, host)

    def test_frame_local_array_copies_preserve_nullable_storage_and_observed_gc(self) -> None:
        object_file, manifest = self.emit("array_clear", ARRAY_CLEAR_SOURCE)
        host = ARRAY_CLEAR_TESTS.replace("ARRAY_CLEAR_IMAGE", manifest["image"])
        self.check_object_host(object_file, host, "[  PASSED  ] 8 tests.")

    def test_statically_linked_optimized_native_contracts_without_vm(self) -> None:
        fixtures = {
            "INTEGER_ENTRY": """
func twice(value: int): int { return value * 2; }
func touch(): void {}
func depth(value: int): int { if (value == 0) { return 0; } return depth(value - 1) + 1; }
export func calculate(operation: int, left: int, right: int): int {
  touch();
  if (operation == 0) { return left * right; }
  if (operation == 1) { return left / right; }
  if (operation == 2) { return left % right; }
  if (operation == 3) { return left << right; }
  if (operation == 4) { return left >> right; }
  if (operation == 5) { return left >>> right; }
  if (operation == 7) { return depth(left); }
  if (operation == 8) { let remainder = left; remainder %= right; return remainder; }
  let sum = 0;
  for (let index = 0; index < 10; index++) { sum += twice(index); }
  return sum;
}
""",
            "FLOAT_ENTRY": "export func calculate(left: double, right: double): double { return left / right; }",
            "BOOL_ENTRY": "export func calculate(value: bool): bool { return !value; }",
            "NULLABLE_ENTRY": "export func calculate(value: int?): int? { return value; }",
            "NULL_TEST_ENTRY": "export func calculate(value: int?): bool { return value == null; }",
            "REFERENCE_ENTRY": r"""
class Box { text: string; }
func make(value: int): string { return 'item:${value}'; }
func churn(): void {
  for (let index = 0; index < 1000; index++) { const garbage = Box(text: 'temporary'); }
}
export func calculate(): int {
  const text = make(42);
  const box = Box(text: text);
  const values = [text, box.text];
  churn();
  values.push('tail');
  box.text = 'changed';
  const unicode = 'A中😀e\u0301\0';
  const forward = String(); const backward = String();
  const dynamicText: dynamic = unicode;
  for (let index = 0; index < dynamicText.length; index++) { forward.append(dynamicText[index]); }
  for (let index = unicode.length - 1; index >= 0; index--) { backward.append(unicode[index]); }
  const ascii = 'A\0z'; const asciiCopy = String();
  for (let index = 0; index < ascii.length; index++) { asciiCopy.append(ascii[index]); }
  if (asciiCopy.toString() != ascii) { return 0; }
  for (const input in [ascii, unicode]) {
    for (const index in [-1, input.length, 4294967296]) {
      try { const invalid = String(); invalid.append(input[index]); return 0; }
      catch (error: Error) { if (error.code != 'IndexOutOfBounds') { return 0; } }
    }
  }
  if (forward.toString() != unicode || backward.toString() != '\0\u0301e😀中A' ||
      [unicode, unicode].join('界').length != 13 || 'ßﬃ'.toUpperCase().length != 5) { return 0; }
  return values[0].length + values[1].length + values[2].length;
}
""",
            "EXCEPTION_ENTRY": """
class First {}
class Failure { message: string; }
enum Choice { first, second }
func fail(): int { let zero = 0; return 1 / zero; }
func original(): int {
  try { return fail(); } finally { try { throw First(); } catch {} }
}
export func calculate(operation: int): int {
  if (operation == 0) {
    try { return fail(); }
    catch (error: First) { return 1; }
    catch (error: Error) {
      if (error.code == 'DivisionByZero' && error.message == 'division by zero') { return 42; }
      return 0;
    }
  }
  if (operation == 1) {
    let result = 42;
    try { return result; } finally { result = 1; }
  }
  if (operation == 2) {
    try {
      try { throw Failure(message: 'retained' + ' payload'); }
      finally {
        for (let index = 0; index < 200; index++) { const garbage = 'item:${index}'; }
      }
    } catch (error: Failure) {
      if (error.message == 'retained payload') { return 42; }
      return 0;
    }
  }
  if (operation == 3) { return original(); }
  if (operation == 4) {
    try { try { return 1; } finally { throw Failure(message: 'replacement'); } }
    catch (error: Failure) { return 42; }
  }
  if (operation == 5) {
    try { const value: int? = null; return value as int; }
    catch (error: Error) { if (error.code == 'InvalidCast') { return 42; } return 0; }
  }
  if (operation == 7) {
    const text = 'rooted:${operation}';
    try { let zero = 0; return 1 / zero; }
    catch (error: Error) {
      if (error.code == 'DivisionByZero') { return text.length + 34; }
      return 0;
    }
  }
  if (operation == 8) {
    const values = ['rooted:${operation}'];
    try { return values[2].length; }
    catch (error: Error) {
      if (error.code == 'IndexOutOfBounds') { return values[0].length + 34; }
      return 0;
    }
  }
  if (operation == 9) {
    const text = 'rooted:${operation}';
    try { let maximum = 9223372036854775807; return maximum + 1; }
    catch (error: Error) {
      if (error.code == 'IntegerOverflow') { return text.length + 34; }
      return 0;
    }
  }
  const boxed: dynamic = Choice.second;
  const value = boxed as Choice;
  if (value == Choice.second) { return 42; }
  return 0;
}
""",
            "GLOBAL_ENTRY": """
class Failure {}
let attempts = 0;
func initialize(): int {
  attempts += 1;
  if (attempts == 1) { throw Failure(); }
  return 42;
}
let answer = initialize();
let cycle = readCycle();
func readCycle(): int { return cycle; }
export func calculate(operation: int): int {
  if (operation == 0) {
    try { return answer; } catch (error: Failure) { return answer; }
  }
  if (operation == 1) { return attempts; }
  if (operation == 2) {
    try { return cycle; }
    catch (error: Error) { if (error.code == 'CyclicInitialization') { return 42; } return 0; }
  }
  answer = 42;
  return answer;
}
""",
            "NATIVE_ENTRY": """
external func copy(text: string): string;
external func scale(value: double, enabled: bool): double;
external func collect(): void;
external func fail(): void;
external func invalid(): string;
export func calculate(operation: int): int {
  if (operation == 0) {
    const text = copy('rooted' + ' argument');
    collect();
    if (text == 'rooted argument') { return 42; }
    return 0;
  }
  if (operation == 1) {
    if (scale(21.0, true) == 42.0 && scale(21.0, false) == 21.0) { return 42; }
    return 0;
  }
  if (operation == 2) {
    try { fail(); return 0; }
    catch (error: Error) {
      if (error.code == 'NativeFailure' && error.message == 'host rejected request') { return 42; }
      return 0;
    }
  }
  if (operation == 3) {
    try { invalid(); return 0; }
    catch (error: Error) {
      if (error.code == 'NativeFailure' && error.message == 'native function returned invalid UTF-8') { return 42; }
      return 0;
    }
  }
  let first = '';
  try { Math.sqrt(-1.0); }
  catch (error: Error) { first = error.message; }
  try { Random.nextInt(0); }
  catch (error: Error) {
    if (error.code == 'NativeFailure' && error.message != first) { return 42; }
  }
  return 0;
}
""",
            "FUTURE_ENTRY": """
external func ready(): Future<int>;
external func wrong(): Future<int>;
external func wrongError(): Future<int>;
export func calculate(operation: int): Future<int> {
  if (operation == 0) { return ready(); }
  if (operation == 1) { return wrong(); }
  return wrongError();
}
""",
            "CALENDAR_ENTRY": r"""
export func calculate(operation: int): int {
  if (operation == 0) {
    const date = Date.parse('1969-12-31T23:59:59.999Z');
    const parts = Date.toUTC(date);
    const restored = Date.fromUTC(parts.year, parts.month, parts.day, hour: parts.hour,
      minute: parts.minute, second: parts.second, millisecond: parts.millisecond);
    return date == -1 && restored == date && Date.toISOString(date) == '1969-12-31T23:59:59.999Z' ? 42 : 0;
  }
  if (operation == 1) {
    try { Date.parse('1900-02-29T00:00:00Z'); }
    catch (error: Error) { if (error.code == 'DateParseError') { return 42; } }
    return 0;
  }
  if (operation == 2) {
    const re = RegExp('(?<word>\\w+)-(\\d+)(x)?()');
    const found = re.firstMatch('😀语言-٤٢');
    if (found == null) { return 0; }
    const groups: string?[] = found.groups([0, 1, 2, 3, 4]);
    return found.start == 1 && found.end == 6 && found.groupCount == 4 &&
      found[1] == '语言' && found.namedGroup('word') == '语言' && groups[3] == null &&
      groups[4] == '' && found.groupNames[0] == 'word' ? 42 : 0;
  }
  try { RegExp('('); }
  catch (error: Error) { if (error.code == 'RegExpSyntaxError') { return 42; } }
  return 0;
}
""",
            "JSON_ENTRY": """
class Record { id: int; name: string = 'default'; }
class Tree<T> { value: T; children: Tree<T>[] = []; }
func decode<T>(source: string): T { return JSON.parse<T>(source); }
class Box { toJson(): int { return 42; } }
class Failure {}
class Throwing { toJson(): int { throw Failure(); } }
class Missing {}
enum Choice { first }
class EnumBox { toJson(): Choice { return Choice.first; } }
class Text {
  text: string;
  toJson(): string {
    const saved = this.text;
    for (let index = 0; index < 200; index++) { const garbage = 'item:${index}'; }
    return saved;
  }
}
export func calculate(operation: int): int {
  if (operation == 8) {
    const record = JSON.parse<Record>('{"id":42}');
    return record.name == 'default' ? record.id : 0;
  }
  if (operation == 9) {
    const result = JSON.safeParse<Record>('{"id":false}');
    return !result.success && result.error.path == '$.id' &&
        result.error.code == 'type_mismatch' ? 42 : 0;
  }
  if (operation == 10) {
    const parse: (string) => JSONParseResult<int?> = JSON.safeParse<int?>;
    const result = parse('null');
    return result.success && result.value == null && decode<int>('42') == 42 ? 42 : 0;
  }
  if (operation == 11) {
    const root = JSON.parse<Tree<int>>('{"value":20,"children":[{"value":22}]}');
    return root.value + root.children[0].value;
  }
  if (operation == 12) {
    try { JSON.parse<int>('false'); }
    catch (error: JSONParseError) {
      return error.actual == 'bool' && error.expected == 'int' && error.offset == 0 ? 42 : 0;
    }
    return 0;
  }
  if (operation == 0) { return JSON.parse('42') as int; }
  if (operation == 1) { return JSON.stringify(Box()) == '42' ? 42 : 0; }
  if (operation == 2) {
    const source = '{"items":[1,true,null,"字"]}';
    return JSON.stringify(JSON.parse(source)) == source ? 42 : 0;
  }
  if (operation == 3) {
    try { JSON.parse('{'); }
    catch (error: Error) {
      return error.code == 'JsonDecodeError' && error.message.includes(' at byte ') ? 42 : 0;
    }
    return 0;
  }
  if (operation == 4) {
    try { JSON.stringify(Throwing()); }
    catch (error: Failure) { return 42; }
    return 0;
  }
  if (operation == 5) {
    const values: dynamic[] = [];
    values.push(values);
    try { JSON.stringify(values); }
    catch (error: Error) { return error.code == 'JsonEncodeError' ? 42 : 0; }
    return 0;
  }
  if (operation == 6) {
    try { JSON.stringify(EnumBox()); }
    catch (error: Error) { return error.code == 'JsonEncodeError' ? 42 : 0; }
    return 0;
  }
  return JSON.stringify(Text(text: 'retained')) == '\"retained\"' ? 42 : 0;
}
""",
            "CALLABLE_ENTRY": """
let instanceValue = 0;
let saved: (() => int)? = null;
export func retainCycle(): void { saved = (): int => 42; }
export func globalCounter(): () => int {
  instanceValue = 40;
  return (): int => { instanceValue += 1; return instanceValue; };
}
export func readGlobal(): int { return instanceValue; }
func add(left: int, right: int): int { return left + right; }
func counter(start: int): () => int {
  let current = start;
  return (): int => { current += 1; return current; };
}
func reference(): () => int {
  const text = 'a' + 'b';
  return (): int => {
    for (let index = 0; index < 200; index++) { const garbage = 'item:${index}'; }
    return text.length + 40;
  };
}
interface Measurable { measure(): int; }
class Rectangle implements Measurable {
  width: int;
  height: int;
  measure(): int { return this.width * this.height; }
}
class Constant implements Measurable { measure(): int { return 2; } }
func area(value: Measurable): int { return value.measure(); }
export func calculate(operation: int): int {
  if (operation == 0) { const f = add; return f(20, 22); }
  if (operation == 1) { const f = counter(40); f(); return f(); }
  if (operation == 2) { const f = reference(); return f(); }
  if (operation == 3) {
    const values: Measurable[] = [Rectangle(width: 5, height: 8), Constant()];
    const bound = values[1].measure;
    return area(values[0]) + bound();
  }
  let value = 0;
  const one = (): int => { value += 1; return value; };
  const two = (): int => { value += 2; return value; };
  one(); two(); value += 38;
  return one();
}
""",
            "ASYNC_ENTRY": """
class Failure { message: string; }
enum Choice { first, second }
let trace = 0;
export func readTrace(): int { return trace; }
func fail(): int { let zero = 0; return 1 / zero; }
async func failed(): Future<int> { return fail(); }
async func boundary(): Future<int> {
  trace = 1;
  const value = await 40;
  trace = trace * 10 + 2;
  return value + 2;
}
async func recover(): Future<int> {
  const retained = 'retained';
  let value = 0;
  try { await failed(); }
  catch (error: Error) {
    const code = error.code;
    await 0;
    if (code == 'DivisionByZero' && retained == 'retained') { value = 40; }
  } finally { await sleep(0); value += 2; }
  return value;
}
async func immediate(): Future<int> { return 42; }
async func churn(): Future<int> {
  const retained = 'retained';
  let count = 0;
  for (let index = 0; index < 100; index++) {
    const garbage = 'item:${index}';
    count += await 1;
  }
  return retained.length + count - 66;
}
async func choice(): Future<Choice> { return Choice.second; }
async func enumPayload(): Future<int> {
  const selected = await choice();
  return selected == Choice.second ? 42 : 0;
}
async func explicitError(): Future<int> {
  try { await Future.error<int>(Failure(message: 'retained')); }
  catch (error: Failure) {
    await 0;
    return error.message == 'retained' ? 42 : 0;
  }
  return 0;
}
async func unhandled(): Future<int> { await 0; return await failed(); }
async func orphan(): Future<int> { await Completer<int>().future; return 42; }
export func calculate(operation: int): Future<int> {
  if (operation == 0) { return boundary(); }
  if (operation == 1) { return recover(); }
  if (operation == 2) { return immediate(); }
  if (operation == 3) { return Future.sync((): int => 42); }
  if (operation == 4) { return churn(); }
  if (operation == 5) { return enumPayload(); }
  if (operation == 6) { return explicitError(); }
  if (operation == 8) { return orphan(); }
  if (operation == 9) { return sparse(); }
  return unhandled();
}
""",
            "ASYNC_HOST_ENTRY": """
external func fetch(): Future<int>;
export async func calculate(): Future<int> {
  const retained = 'alive';
  const value = await fetch();
  return retained.length + value;
}
""",
        }
        large_locals = "\n".join(f"const item_{index} = value + {index};" for index in range(640))
        large_sum = "\n".join(f"total += item_{index};" for index in range(640))
        fixtures["LARGE_ENTRY"] = (
            "export func calculate(value: int): int {\n" + large_locals
            + "\nlet total = 0;\n" + large_sum + "\nreturn total;\n}")
        dead_locals = "\n".join(f"const dead_{index} = 'dead:' + {index}.toString();"
                                for index in range(150))
        fixtures["ASYNC_ENTRY"] += (
            "\nasync func sparse(): Future<int> { const retained = 'alive';\n"
            + dead_locals + "\nawait 0; return retained.length + 37;\n}")
        fixtures["COMPOSITION_ENTRY"] = ASYNC_COMPOSITION_SOURCE
        fixtures["ASYNC_FAILURE_ENTRY"] = ASYNC_FAILURE_SOURCE
        fixtures["PUBLIC_ENTRY"] = PUBLIC_API_SOURCE
        fixtures["MEMORY_ENTRY"] = MEMORY_SOURCE
        fixtures["MAP_LITERAL_ENTRY"] = MAP_LITERAL_SOURCE
        fixtures["MAP_VALUE_ENTRY"] = MAP_VALUE_SOURCE
        fixtures["NUMERIC_ENTRY"] = NUMERIC_SOURCE
        fixtures["CALLBACK_ENTRY"] = CALLBACK_SOURCE
        fixtures["CLASS_ENTRY"] = CLASS_SOURCE
        fixtures["INTEGER_LOOP_ENTRY"] = INTEGER_LOOP_SOURCE
        fixtures["FIELD_LOOP_ENTRY"] = FIELD_LOOP_SOURCE
        fixtures["REPEATED_FIELD_ENTRY"] = REPEATED_FIELD_SOURCE
        fixtures["MAP_LOOKUP_ENTRY"] = MAP_LOOKUP_SOURCE
        fixtures["STRING_APPEND_ENTRY"] = STRING_APPEND_SOURCE
        fixtures["BINDING_ENTRY"] = BINDING_SOURCE
        fixtures["RECURSIVE_ENTRY"] = RECURSIVE_SOURCE
        fixtures["RANGE_ENTRY"] = RANGE_SOURCE
        fixtures["GLOBAL_STORAGE_ENTRY"] = GLOBAL_STORAGE_SOURCE
        fixtures["GLOBAL_LEAF_ENTRY"] = GLOBAL_LEAF_SOURCE
        fixtures["VOID_ENTRY"] = "export func calculate(): void {}"
        fixtures["TEXT_ENTRY"] = "export func calculate(value: string): string { return value + '!'; }"
        host = (HOST_TESTS + ASYNC_COMPOSITION_TESTS + PUBLIC_API_TESTS + MEMORY_TESTS + MAP_LITERAL_TESTS
                + NUMERIC_TESTS + CALLBACK_TESTS + CLASS_TESTS
                + INTEGER_LOOP_TESTS + FIELD_LOOP_TESTS + GLOBAL_STORAGE_TESTS + BINDING_TESTS
                + RECURSIVE_TESTS + RANGE_TESTS + REPEATED_FIELD_TESTS + MAP_LOOKUP_TESTS
                + STRING_APPEND_TESTS + ASYNC_FAILURE_TESTS)
        loop_lines = [index for index, line in enumerate(INTEGER_LOOP_SOURCE.splitlines(), 1)
                      if "for (let index" in line][:5]
        host = host.replace("INTEGER_LOOP_TRACE_LINES", ", ".join(map(str, loop_lines)))
        trace_source = fixtures["EXCEPTION_ENTRY"].splitlines()
        trace_sites = ("return 1 / zero", "try { return fail(); } finally", "return original();")
        trace_lines = [next(index for index, line in enumerate(trace_source, 1) if site in line)
                       for site in trace_sites]
        host = host.replace("EXPECTED_TRACE_LINES", ", ".join(map(str, trace_lines)))
        objects = []
        c_host = ""
        for name, source in fixtures.items():
            object_file, manifest = self.emit(name.lower(), source)
            image_symbol = manifest["image"]
            objects.append(object_file)
            host = host.replace(name, "ImageEntry(*" + image_symbol + "())")
            host = host.replace(name.replace("_ENTRY", "_IMAGE"), image_symbol)
            host = host.replace(name.replace("_ENTRY", "_NAMESPACE"), image_symbol.removesuffix("_image"))
            wrapper = next(entry["symbol"] for entry in manifest["exports"] if entry["name"] == "calculate")
            host = host.replace(name.replace("_ENTRY", "_WRAPPER"), wrapper)
            host = '#include "' + object_file.name + '.h"\n' + host
            if name == "TEXT_ENTRY":
                c_host = c_host_source(object_file.name + ".h", manifest)
        source_file = self.directory / "host.cc"
        source_file.write_text(host, encoding="utf-8", newline="\n")
        c_source = self.directory / "headers.c"
        c_source.write_text("\n".join('#include "' + path.name + '.h"' for path in objects)
                            + "\n" + c_host,
                            encoding="utf-8", newline="\n")
        executable = self.directory / executable_name("host")
        runtime = self.libraries[0]
        c_object = compile_native_c_object(self, c_source, ROOT)
        compile_native_host(self, [source_file], executable, [*objects, *self.libraries],
                            NATIVE_TEST_INCLUDES, cwd=self.directory)
        c_executable = self.directory / executable_name("c_host")
        compile_native_host(self, [], c_executable, [c_object, *objects, runtime], [],
                            cwd=self.directory)
        executed = self.command([executable])
        self.assertIn("[  PASSED  ] 109 tests.", executed.stdout)
        self.assertEqual(self.command([c_executable]).stdout, "C host passed\n")
        symbols = self.command([self.nm, "--defined-only", "--demangle", runtime]).stdout
        self.assertNotIn("vela::vm::", symbols)
        self.assertNotIn("vela::compiler::", symbols)
        self.assertNotIn("llvm::", symbols)

    def test_failed_compilation_preserves_existing_output(self) -> None:
        entry = self.directory / "invalid.vela"
        entry.write_text("export func calculate(): int { return true; }", encoding="utf-8")
        output = self.directory / "existing.obj"
        output.write_bytes(b"existing valid artifact")
        self.command([self.executable, "build", entry, "--emit=obj", "--export=calculate", "-o", output], 65)
        self.assertEqual(output.read_bytes(), b"existing valid artifact")


if __name__ == "__main__":
    unittest.main()
