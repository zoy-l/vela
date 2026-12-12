"""Closed async schedules, Future identity and queue observation boundaries."""

from tools.production_async_cases import DECLARATIONS, async_cases


EXPORTS = {
    'async/no_await': 'noAwait',
    'async/completed_await': 'readyAwait',
    'async/suspend_resume': 'microtaskAwait',
    'async/then_chain/64': 'thenChain',
    'async/concurrent/1': 'concurrentOne',
    'async/concurrent/100': 'concurrentMany',
    'async/timeout/replacement': 'timeoutReplacement',
    'async/cancel/token': 'cancelToken',
    'async/failure/recover': 'recover',
    'async/failure/finally': 'finalize',
    'async/failure/wait_cleanup': 'waitCleanup',
    'async/then_managed': 'managedThen',
    'async/then_managed_failure': 'managedThenFailure',
    'async/then_effects': 'effectfulChain',
    'async/then_interleaved': 'interleavedChain',
    'async/then_aborted': 'abortedChain',
}

def fixture_source() -> str:
    bodies = {case['name']: case['body'] for case in async_cases() if 'body' in case}
    bodies['async/then_effects'] = bodies['async/then_chain/64']
    bodies['async/then_interleaved'] = '''
        productionThenValues.clear();
        let task = Future.value(0);
        for (let i = 0; i < 3; i++) {
          task = task.then(value => {
            productionThenValues.push(value);
            Future.microtask(() => { productionThenValues.push(9); return 0; });
            return value + 1;
          });
        }
        const result = await task;
        return result == 3 && productionThenValues.length == 6 &&
            productionThenValues[0] == 0 && productionThenValues[1] == 9 &&
            productionThenValues[2] == 1 && productionThenValues[3] == 9 &&
            productionThenValues[4] == 2 && productionThenValues[5] == 9 ? 42 : 0;
    '''
    bodies['async/then_aborted'] = '''
        let task = Future.value(0);
        for (let i = 0; i < 4; i++) {
          task = task.then(value => {
            if (value == 1) { throw AsyncFailure(code: 42, message: 'chain stopped'); }
            productionThenValues.push(value);
            return value + 1;
          });
        }
        return await task;
    '''
    # This fixture isolates scheduler transitions; the production benchmark records every callback input.
    bodies['async/then_chain/64'] = (
        'let task = Future.value(0); for (let i = 0; i < 64; i++) { '
        'task = task.then(value => value + 1); } return await task;')
    bodies['async/then_managed'] = '''
        productionThenValues.clear();
        const producer = Completer<int>();
        const first = producer.future.then(value => { productionThenValues.push(value); return value + 1; });
        const second = first.then(value => { productionThenValues.push(value); return value + 1; });
        producer.complete(20);
        const result = await second;
        return result == 22 && productionThenValues.length == 2 &&
            productionThenValues[0] == 20 && productionThenValues[1] == 21 ? 42 : 0;
    '''
    bodies['async/then_managed_failure'] = '''
        productionThenValues.clear();
        const failed = Future.value(42).then((value): int => {
          productionThenValues.push(value);
          throw AsyncFailure(code: value, message: 'managed then');
        });
        try { return await failed; } catch (error: AsyncFailure) {
          return error.code == 42 && error.message == 'managed then' &&
              productionThenValues.length == 1 && productionThenValues[0] == 42 ? 42 : 0;
        }
    '''
    return DECLARATIONS + '\n'.join(
        f'export async func {export}(): Future<int> {{ {bodies[name]} }}'
        for name, export in EXPORTS.items()
    ) + '\n'


SOURCE = fixture_source()

HOST_TESTS = r'''
#include "runtime/async/future_operations.h"
#include "runtime/native/native_execution.h"

extern "C" const NativeImage* ASYNC_FAILURE_IMAGE() noexcept;

void ExpectQueueSteps(Isolate& isolate, const Future& future, int steps, FuturePumpMode mode) {
  auto& scheduler = isolate.scheduler();
  auto& heap = isolate.heap();
  for (int step = 0; step < steps; ++step) {
    SCOPED_TRACE(step);
    int checks = 0;
    ASSERT_EQ(scheduler.PumpOne(mode, [&] { return ++checks <= 2; }),
              FuturePumpStep::Executed);
    heap.Collect();
    ASSERT_EQ(future.is_pending(), step + 1 != steps);
  }
}

TEST(NativeHostTest, PrivateThenChainKeepsEachCallbackAndForwardingPosition) {
  const auto& image = *ASYNC_FAILURE_IMAGE();
  for (const auto strategy : {GcStrategy::kIncremental, GcStrategy::kGenerational}) {
    Isolate isolate(1, GcScheduling::kAutomatic, strategy);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    const auto baseline = heap.object_count();
    Value value;
    const RootRange root(heap, &value, 1, std::nullopt);
    const auto entry = ImageEntry(image, "effectfulChain");
    ASSERT_NE(entry, nullptr);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    EXPECT_EQ(scheduler.suspended_frame_count(), 2U);
    constexpr int kSteps = 2 * 64 + 1;
    ASSERT_NO_FATAL_FAILURE(ExpectQueueSteps(isolate, *future, kSteps, FuturePumpMode::ReadyWork));
    const auto result = future->succeeded_value();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->AsInteger(), 64);
    value = Value::Null();
    ExpectAsyncCleanup(isolate, baseline);
  }
}

TEST(NativeHostTest, PrivateThenChainRespectsNestedWorkAndForwardsFailures) {
  const auto& image = *ASYNC_FAILURE_IMAGE();
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  const auto baseline = heap.object_count();
  int unhandled = 0;
  std::ignore = scheduler.SetUnhandledErrorHandler([&](const Future&, Value) { ++unhandled; });
  Value value;
  const RootRange root(heap, &value, 1, std::nullopt);
  const auto interleaved = ImageEntry(image, "interleavedChain");
  ASSERT_NE(interleaved, nullptr);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, interleaved, {}, value));
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  ASSERT_EQ(scheduler.PumpUntil(*future), FuturePumpResult::Completed);
  ExpectFutureAnswer(isolate, *future);
  const auto aborted = ImageEntry(image, "abortedChain");
  ASSERT_NE(aborted, nullptr);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, aborted, {}, value));
  future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  future->MarkObserved();
  // 两次回调和转发、两次跳过回调的错误传播、一次 await。
  constexpr int kSteps = 7;
  ASSERT_NO_FATAL_FAILURE(ExpectQueueSteps(isolate, *future, kSteps, FuturePumpMode::ReadyWork));
  ASSERT_EQ(future->state(), FutureState::Failed);
  const auto& failure = future->result();
  ASSERT_TRUE(failure.value.IsObject());
  const auto& payload = *failure.value.AsObject();
  const auto code = Heap::GetField(payload, 0);
  const auto message = Heap::GetField(payload, 1);
  ASSERT_TRUE(code && code->IsInteger());
  ASSERT_TRUE(message && message->IsString());
  EXPECT_EQ(code->AsInteger(), 42);
  EXPECT_EQ(message->AsString()->value(), "chain stopped");
  (void)scheduler.PumpOne(FuturePumpMode::ReadyWork);
  EXPECT_EQ(unhandled, 0);
  value = Value::Null();
  ExpectAsyncCleanup(isolate, baseline);
}

TEST(NativeHostTest, ManagedIntegerThenKeepsItsCallbacksAndForwardingFifoUnderGc) {
  const auto& image = *ASYNC_FAILURE_IMAGE();
  const auto entry = ImageEntry(image, "managedThen");
  ASSERT_NE(entry, nullptr);
  for (const auto strategy : {GcStrategy::kIncremental, GcStrategy::kGenerational}) {
    SCOPED_TRACE(static_cast<int>(strategy));
    Isolate isolate(1, GcScheduling::kAutomatic, strategy);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    const auto baseline = heap.object_count();
    Value value;
    const RootRange root(heap, &value, 1, std::nullopt);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    EXPECT_EQ(scheduler.suspended_frame_count(), 3U);
    constexpr int kQueueSteps = 5;
    ASSERT_NO_FATAL_FAILURE(ExpectQueueSteps(isolate, *future, kQueueSteps, FuturePumpMode::ReadyWork));
    ExpectFutureAnswer(isolate, *future);
    value = Value::Null();
    ExpectAsyncCleanup(isolate, baseline);
  }
}

TEST(NativeHostTest, ManagedIntegerThenForwardsTheOriginalCallbackErrorOnce) {
  const auto& image = *ASYNC_FAILURE_IMAGE();
  const auto entry = ImageEntry(image, "managedThenFailure");
  ASSERT_NE(entry, nullptr);
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  int unhandled = 0;
  std::ignore = scheduler.SetUnhandledErrorHandler(
      [&unhandled](const Future&, Value) { ++unhandled; });
  Value value;
  const RootRange root(heap, &value, 1, std::nullopt);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  constexpr int kQueueSteps = 3;
  ASSERT_NO_FATAL_FAILURE(ExpectQueueSteps(isolate, *future, kQueueSteps, FuturePumpMode::ReadyWork));
  ExpectFutureAnswer(isolate, *future);
  (void)scheduler.PumpOne(FuturePumpMode::ReadyWork);
  EXPECT_EQ(unhandled, 0);
  EXPECT_EQ(scheduler.suspended_frame_count(), 0U);
}

TEST(NativeHostTest, TypedCancellationKeepsTokenStateAcrossIndependentInvocations) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, *ASYNC_FAILURE_IMAGE());
  ASSERT_TRUE(instance);
  const auto function = (*instance)->FindFunction("cancelToken");
  ASSERT_TRUE(function);
  for (int repeat = 0; repeat < 2; ++repeat) {
    const auto result = ExecuteNativeFunction(**instance, *function);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    auto* future = Heap::GetFuture(*result.value.AsObject());
    ASSERT_NE(future, nullptr);
    ExpectFutureAnswer(isolate, *future);
    isolate.heap().Collect();
  }
}

TEST(NativeHostTest, FoldedAsyncFailurePreservesEveryQueueBoundaryUnderGc) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  Value value;
  RootRange root(heap, &value, 1);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_FAILURE_IMAGE(),
                                           ASYNC_FAILURE_ENTRY, {}, value));
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  EXPECT_TRUE(future->is_pending());
  constexpr int kQueueSteps = 5;
  ASSERT_NO_FATAL_FAILURE(ExpectQueueSteps(isolate, *future, kQueueSteps,
                                           FuturePumpMode::AvailableWork));
  ExpectFutureAnswer(isolate, *future);
}

TEST(NativeHostTest, FoldedAsyncFailureKeepsFifoAndProcessesPendingControl) {
  for (const auto mode : kAsyncControlProbes) {
    SCOPED_TRACE(static_cast<int>(mode));
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    Value value;
    RootRange root(heap, &value, 1);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_FAILURE_IMAGE(),
                                             ASYNC_FAILURE_ENTRY, {}, value));
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    std::int64_t order = 0;
    future->ObserveResult([&order](const FutureResult&) { order = order * 10 + 5; });
    PostAsyncOrder(scheduler, order, 1, 4);
    bool collected = false;
    ASSERT_NO_FATAL_FAILURE(ScheduleAsyncControl(isolate, mode, collected));
    ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
    if (mode == AsyncControlProbe::Stop) {
      EXPECT_TRUE(future->is_pending());
      EXPECT_EQ(order, 1234);
      ExpectNoSuspendedFrames(scheduler);
    } else {
      ExpectFutureAnswer(isolate, *future);
      EXPECT_EQ(order, 12345);
      EXPECT_EQ(collected, mode == AsyncControlProbe::Collect);
    }
  }
}

TEST(NativeHostTest, FoldedAsyncFailureRetainsOrdinaryEntryRequestsAndDepthErrors) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  auto& control = isolate.native_control();
  const auto instance = NativeInstance::Instantiate(isolate, *ASYNC_FAILURE_IMAGE());
  ASSERT_TRUE(instance.has_value());
  NativeExecution execution(**instance);
  bool collected = false;
  ASSERT_TRUE(control.ScheduleSafepoint([&] {
    collected = true;
    heap.Collect();
  }));
  NativeValue output;
  ASSERT_EQ(Execute(ASYNC_FAILURE_ENTRY, execution, {}, output), ExecutionStatus::Returned);
  auto value = DecodeNativeValue(output);
  RootRange root(heap, &value, 1);
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  EXPECT_GT(scheduler.suspended_frame_count(), 1U);
  EXPECT_TRUE(control.HasReadySafepoint());
  ASSERT_EQ(control.ProcessSafepoint(&execution), ExecutionStatus::Returned);
  EXPECT_TRUE(collected);
  ASSERT_EQ(scheduler.PumpUntil(*future), FuturePumpResult::Completed);
  ExpectFutureAnswer(isolate, *future);
  std::array<NativeTraceFrame, vela::kMaxCallFrames - 2> frames;
  for (auto& frame : frames) { execution.MaterializeFrame(frame, 0); }
  const auto status = Execute(ASYNC_FAILURE_ENTRY, execution, {}, output);
  for (std::size_t index = 0; index < frames.size(); ++index) { execution.Exit(); }
  ASSERT_EQ(status, ExecutionStatus::Returned);
  value = DecodeNativeValue(output);
  future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  ASSERT_EQ(scheduler.PumpUntil(*future), FuturePumpResult::Completed);
  EXPECT_EQ(future->state(), FutureState::Failed);
  EXPECT_EQ(future->result().diagnostic.status, ExecutionStatus::StackOverflow);
  EXPECT_EQ(execution.frame_count(), 0U);
}

TEST(NativeHostTest, ClosingFoldedAsyncRunReleasesInlineActivationAndProgramRoots) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  const auto baseline = heap.object_count();
  FutureRunScope run(scheduler);
  Value value;
  RootRange root(heap, &value, 1);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, *ASYNC_FAILURE_IMAGE(),
                                           ASYNC_FAILURE_ENTRY, {}, value));
  EXPECT_EQ(scheduler.suspended_frame_count(), 1U);
  run.Close();
  value = Value::Null();
  ExpectAsyncCleanup(isolate, baseline);

  FutureRunScope interrupted(scheduler);
  const auto& image = *ASYNC_FAILURE_IMAGE();
  const auto wait = ImageEntry(image, "waitCleanup");
  ASSERT_NE(wait, nullptr);
  ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, wait, {}, value));
  ASSERT_TRUE(isolate.native_control().ScheduleSafepoint([&] { interrupted.Close(); }));
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  auto* future = Heap::GetFuture(*value.AsObject());
  ASSERT_NE(future, nullptr);
  EXPECT_TRUE(future->is_pending());
  EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
  value = Value::Null();
  ExpectAsyncCleanup(isolate, baseline);
}

TEST(NativeHostTest, FoldedAsyncCompositionMatchesOrdinaryMicrotaskAndCheckpointOrder) {
  for (std::string_view name : {"readyAwait", "microtaskAwait", "recover", "finalize", "waitCleanup"}) {
    SCOPED_TRACE(name);
    std::vector<std::array<std::int64_t, 3>> ordinary;
    for (const bool force_ordinary : {true, false}) {
      SCOPED_TRACE(force_ordinary);
      Isolate isolate(1);
      auto& heap = isolate.heap();
      auto& scheduler = isolate.scheduler();
      auto& control = isolate.native_control();
      Value value;
      RootRange root(heap, &value, 1);
      if (force_ordinary) {
        ASSERT_TRUE(control.ScheduleSafepoint([] {}));
      }
      const auto& image = *ASYNC_FAILURE_IMAGE();
      const auto entry = ImageEntry(image, name);
      ASSERT_NE(entry, nullptr);
      ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
      if (force_ordinary) {
        control.CancelSafepoint();
      } else {
        EXPECT_EQ(scheduler.suspended_frame_count(), 1U);
      }
      auto* future = Heap::GetFuture(*value.AsObject());
      ASSERT_NE(future, nullptr);
      ASSERT_TRUE(future->is_pending());
      std::int64_t order = 0;
      std::int64_t unhandled = 0;
      std::ignore = scheduler.SetUnhandledErrorHandler(
          [&unhandled](const Future&, Value) { ++unhandled; });
      Future unobserved(&scheduler);
      ASSERT_TRUE(unobserved.CompleteError(Value::Null()));
      future->ObserveResult([&order](const FutureResult&) { order = order * 10 + 4; });
      PostAsyncOrder(scheduler, order, 1, 3);
      std::vector<std::array<std::int64_t, 3>> observed;
      auto step_count = 9;
      if (name == "readyAwait") {
        step_count = 6;
      } else if (name == "microtaskAwait") {
        step_count = 8;
      } else if (name == "waitCleanup") {
        step_count = 11;
      }
      for (int step = 0; step < step_count; ++step) {
        SCOPED_TRACE(step);
        int checks = 0;
        ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks <= 2; }),
                  FuturePumpStep::Executed);
        heap.Collect();
        observed.push_back({order, static_cast<std::int64_t>(future->state()), unhandled});
      }
      EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
      ExpectFutureAnswer(isolate, *future);
      EXPECT_EQ(order, name == "readyAwait" ? 1423 : 1234);
      EXPECT_EQ(unhandled, 1);
      if (force_ordinary) {
        ordinary = std::move(observed);
      } else {
        EXPECT_EQ(observed, ordinary);
      }
    }
  }
}

struct PrivateAsyncSchedule final {
  std::string_view name;
  std::size_t steps;
  std::int64_t result;
};

constexpr std::array kPrivateAsyncSchedules{
    PrivateAsyncSchedule{"noAwait", 0, 42},
    PrivateAsyncSchedule{"readyAwait", 1, 42},
    PrivateAsyncSchedule{"microtaskAwait", 3, 42},
    PrivateAsyncSchedule{"thenChain", 129, 64},
};

TEST(NativeHostTest, DirectAsyncWaitHonorsQueuedWorkAndAvoidsPrivateFutureAllocation) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  const auto instance = NativeInstance::Instantiate(isolate, *ASYNC_FAILURE_IMAGE());
  ASSERT_TRUE(instance);
  const auto& image = (*instance)->image();
  NativeExecution execution(**instance);
  for (const auto& test : kPrivateAsyncSchedules) {
    SCOPED_TRACE(test.name);
    const auto function = (*instance)->FindFunction(test.name);
    ASSERT_TRUE(function);
    const auto& target = image.function(*function);
    ASSERT_NE(target.awaited, nullptr);
    const auto baseline = heap.object_count();
    const auto completed = InvokeNativeFunctionForAwait(execution, *function);
    ASSERT_TRUE(completed);
    ASSERT_TRUE(completed->IsInteger());
    EXPECT_EQ(completed->AsInteger(), test.result);
    EXPECT_EQ(heap.object_count(), baseline);

    int calls = 0;
    scheduler.PostMicrotask([&] { ++calls; });
    auto with_work = InvokeNativeFunctionForAwait(execution, *function);
    ASSERT_TRUE(with_work);
    if (test.steps == 0) {
      ASSERT_TRUE(with_work->IsInteger());
      EXPECT_EQ(with_work->AsInteger(), test.result);
    } else {
      const RootRange root(heap, &*with_work, 1);
      auto* future = AsFuture(*with_work);
      ASSERT_NE(future, nullptr);
      ASSERT_EQ(scheduler.PumpUntil(*future), FuturePumpResult::Completed);
      const auto result = future->succeeded_value();
      ASSERT_TRUE(result);
      EXPECT_EQ(result->AsInteger(), test.result);
    }
    EXPECT_EQ(calls, test.steps == 0 ? 0 : 1);
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork),
              test.steps == 0 ? FuturePumpStep::Executed : FuturePumpStep::Idle);
    EXPECT_EQ(calls, 1);
    ExpectNoSuspendedFrames(scheduler);
    heap.Collect();
  }
}

TEST(NativeHostTest, OrdinaryAsyncEntriesKeepDistinctFuturesAndEachResumptionBoundary) {
  for (const auto& test : kPrivateAsyncSchedules) {
    SCOPED_TRACE(test.name);
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    const auto instance = NativeInstance::Instantiate(isolate, *ASYNC_FAILURE_IMAGE());
    ASSERT_TRUE(instance);
    NativeExecution execution(**instance);
    const auto function = (*instance)->FindFunction(test.name);
    ASSERT_TRUE(function);
    const auto& target = (*instance)->image().function(*function);
    std::array<Value, 2> values;
    const RootRange roots(heap, values.data(), values.size(), std::nullopt);
    for (auto& value : values) {
      const auto invoked = InvokeNativeTarget(execution, target, {});
      ASSERT_TRUE(invoked);
      ASSERT_TRUE(invoked->IsObject());
      value = *invoked;
    }
    ASSERT_NE(values.front().AsObject(), values.back().AsObject());
    auto* first = Heap::GetFuture(*values.front().AsObject());
    auto* second = Heap::GetFuture(*values.back().AsObject());
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    for (std::size_t step = 0; step < test.steps; ++step) {
      SCOPED_TRACE(step);
      EXPECT_TRUE(first->is_pending());
      EXPECT_TRUE(second->is_pending());
      for (int ready = 0; ready < 2; ++ready) {
        int checks = 0;
        ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks <= 2; }),
                  FuturePumpStep::Executed);
      }
      heap.Collect();
    }
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
    ASSERT_EQ(first->state(), FutureState::Succeeded);
    ASSERT_EQ(second->state(), FutureState::Succeeded);
    EXPECT_EQ(first->result().value.AsInteger(), test.result);
    EXPECT_EQ(second->result().value.AsInteger(), test.result);
    ExpectNoSuspendedFrames(scheduler);
  }
}

TEST(NativeHostTest, FoldedTimerWaitKeepsTheEventAndEveryFifoBoundary) {
  constexpr std::array schedules{
      PrivateAsyncSchedule{"concurrentOne", 1, 42},
      PrivateAsyncSchedule{"concurrentMany", 100, 4200},
  };
  for (const auto& test : schedules) {
    SCOPED_TRACE(test.name);
    for (const bool force_ordinary : {true, false}) {
      SCOPED_TRACE(force_ordinary);
      Isolate isolate(1);
      auto& heap = isolate.heap();
      auto& scheduler = isolate.scheduler();
      const auto baseline = heap.object_count();
      const auto& image = *ASYNC_FAILURE_IMAGE();
      const auto entry = ImageEntry(image, test.name);
      ASSERT_NE(entry, nullptr);
      int order = 0;
      std::ignore = scheduler.After(std::chrono::milliseconds::zero(), [&] { order = 1; });
      if (force_ordinary) {
        ASSERT_TRUE(isolate.native_control().ScheduleSafepoint([] {}));
      }
      Value value;
      RootRange root(heap, &value, 1, std::nullopt);
      ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
      ASSERT_TRUE(value.IsObject());
      auto* future = Heap::GetFuture(*value.AsObject());
      ASSERT_NE(future, nullptr);
      ASSERT_TRUE(future->is_pending());
      EXPECT_EQ(scheduler.suspended_frame_count(), force_ordinary ? test.steps + 1 : 1U);

      std::ignore = scheduler.After(std::chrono::milliseconds::zero(), [&] { order = 3; });
      ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
      ASSERT_EQ(order, 1);
      int checks = 0;
      ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks == 1; }),
                FuturePumpStep::Executed);
      EXPECT_TRUE(future->is_pending());
      scheduler.PostMicrotask([&] { order = 2; });

      for (std::size_t step = 0; step < test.steps * 2 + 2; ++step) {
        SCOPED_TRACE(step);
        ASSERT_TRUE(future->is_pending());
        checks = 0;
        ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks <= 2; }),
                  FuturePumpStep::Executed);
        EXPECT_EQ(order, step < test.steps ? 1 : 2);
        heap.Collect();
      }
      ASSERT_EQ(future->state(), FutureState::Succeeded);
      EXPECT_EQ(future->result().value.AsInteger(), test.result);
      ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
      EXPECT_EQ(order, 3);
      EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
      value = Value::Null();
      ExpectAsyncCleanup(isolate, baseline);
    }
  }
}

TEST(NativeHostTest, FoldedTimeoutKeepsTheTimerAndBothContinuationBoundaries) {
  const auto& image = *ASYNC_FAILURE_IMAGE();
  const auto entry = ImageEntry(image, "timeoutReplacement");
  ASSERT_NE(entry, nullptr);
  for (const bool force_ordinary : {true, false}) {
    SCOPED_TRACE(force_ordinary);
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    auto& control = isolate.native_control();
    const auto baseline = heap.object_count();
    int timer_order = 0;
    std::ignore = scheduler.After(std::chrono::milliseconds::zero(), [&] { timer_order = 1; });
    if (force_ordinary) {
      ASSERT_TRUE(control.ScheduleSafepoint([] {}));
    }
    Value value;
    RootRange root(heap, &value, 1);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
    if (force_ordinary) {
      control.CancelSafepoint();
    }
    auto* future = AsFuture(value);
    ASSERT_NE(future, nullptr);
    ASSERT_TRUE(future->is_pending());
    std::ignore = scheduler.After(std::chrono::milliseconds::zero(), [&] { timer_order = 2; });
    ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
    EXPECT_EQ(timer_order, 1);
    int checks = 0;
    ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks == 1; }),
              FuturePumpStep::Executed);
    EXPECT_TRUE(future->is_pending());
    bool pending_at_marker = false;
    scheduler.PostMicrotask([&] { pending_at_marker = future->is_pending(); });
    for (int step = 0; step < 3; ++step) {
      SCOPED_TRACE(step);
      EXPECT_TRUE(future->is_pending());
      checks = 0;
      ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks <= 2; }),
                FuturePumpStep::Executed);
      EXPECT_EQ(timer_order, 1);
      heap.Collect();
    }
    EXPECT_TRUE(pending_at_marker);
    const auto result = future->succeeded_value();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->AsInteger(), 42);
    ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
    EXPECT_EQ(timer_order, 2);
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
    value = Value::Null();
    ExpectAsyncCleanup(isolate, baseline);
  }

  for (const bool fire_timer : {false, true}) {
    SCOPED_TRACE(fire_timer);
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    const auto baseline = heap.object_count();
    FutureRunScope run(scheduler);
    Value value;
    RootRange root(heap, &value, 1);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
    auto* future = AsFuture(value);
    ASSERT_NE(future, nullptr);
    if (fire_timer) {
      int checks = 0;
      ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks == 1; }),
                FuturePumpStep::Executed);
    }
    run.Close();
    EXPECT_TRUE(future->is_pending());
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
    value = Value::Null();
    ExpectAsyncCleanup(isolate, baseline);
  }
}

TEST(NativeHostTest, FoldedTimerWaitReleasesQueuedWorkWhenRunCloses) {
  for (const bool start_workers : {false, true}) {
    SCOPED_TRACE(start_workers);
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    const auto baseline = heap.object_count();
    const auto& image = *ASYNC_FAILURE_IMAGE();
    const auto entry = ImageEntry(image, "concurrentMany");
    ASSERT_NE(entry, nullptr);
    FutureRunScope run(scheduler);
    Value value;
    RootRange root(heap, &value, 1, std::nullopt);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
    ASSERT_TRUE(value.IsObject());
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    if (start_workers) {
      int checks = 0;
      ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks == 1; }),
                FuturePumpStep::Executed);
    }
    run.Close();
    EXPECT_TRUE(future->is_pending());
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
    value = Value::Null();
    ExpectAsyncCleanup(isolate, baseline);
  }
}

TEST(NativeHostTest, FoldedTimerWaitConsumesQueuedSlotsAfterStopWithoutPublishingResult) {
  constexpr std::size_t worker_count = 100;
  for (const bool force_ordinary : {true, false}) {
    SCOPED_TRACE(force_ordinary);
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& scheduler = isolate.scheduler();
    auto& control = isolate.native_control();
    const auto baseline = heap.object_count();
    const auto& image = *ASYNC_FAILURE_IMAGE();
    const auto entry = ImageEntry(image, "concurrentMany");
    ASSERT_NE(entry, nullptr);
    if (force_ordinary) {
      ASSERT_TRUE(control.ScheduleSafepoint([] {}));
    }
    Value value;
    RootRange root(heap, &value, 1, std::nullopt);
    ASSERT_NO_FATAL_FAILURE(StartReleasedTask(isolate, image, entry, {}, value));
    ASSERT_TRUE(value.IsObject());
    auto* future = Heap::GetFuture(*value.AsObject());
    ASSERT_NE(future, nullptr);
    int checks = 0;
    ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks == 1; }),
              FuturePumpStep::Executed);
    checks = 0;
    ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks <= 2; }),
              FuturePumpStep::Executed);

    control.RequestStop();
    // 短 worker 与汇总继续执行，最终 await 的循环在原安全点停止。
    for (std::size_t step = 0; step < worker_count * 2; ++step) {
      SCOPED_TRACE(step);
      checks = 0;
      ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks <= 2; }),
                FuturePumpStep::Executed);
      EXPECT_TRUE(future->is_pending());
    }
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
    value = Value::Null();
    heap.FinishCollection();
    ExpectAsyncCleanup(isolate, baseline);
  }
}
'''
