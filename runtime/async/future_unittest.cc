#include "runtime/async/future.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "base/async_operation.h"
#include "base/execution_status.h"
#include "gtest/gtest.h"
#include "runtime/async/future_composition.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/strings/string.h"
#include "runtime/testing/thread_destruction_test_support.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr std::int64_t kErrorValue = 13;
constexpr std::int64_t kExpectedValue = 42;
constexpr int kThreadCount = 8;
constexpr int kMessagesPerThread = 128;

void Drain(FutureScheduler& scheduler) {
  while (scheduler.PumpOne() == FuturePumpStep::Executed) {
  }
}

void ExpectAdoptionFailure(FutureScheduler& scheduler,
                           Future& future,
                           Value source,
                           FutureCompletionError immediate_error,
                           ExecutionStatus posted_status) {
  const auto immediate = future.Complete(source);
  ASSERT_FALSE(immediate);
  EXPECT_EQ(immediate.error(), immediate_error);
  std::thread host([&] { EXPECT_TRUE(future.Complete(source)); });
  host.join();
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  const auto& result = future.result();
  ASSERT_EQ(result.state, FutureState::Failed);
  EXPECT_EQ(result.diagnostic.status, posted_status);
}

TEST(FutureTest, WakeupReportsQueuedWorkAndCanBeCleared) {
  int notifications = 0;
  int calls = 0;
  FutureScheduler scheduler;
  scheduler.PostMicrotask([&] { ++calls; });

  scheduler.SetWakeupCallback([&] noexcept { ++notifications; });
  EXPECT_EQ(notifications, 1);
  EXPECT_EQ(calls, 0);
  ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
  EXPECT_EQ(calls, 1);

  scheduler.PostMicrotask([&] { ++calls; });
  EXPECT_EQ(notifications, 2);
  scheduler.SetWakeupCallback({});
  scheduler.PostMicrotask([&] { ++calls; });
  EXPECT_EQ(notifications, 2);
  ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
  EXPECT_EQ(calls, 3);
}

TEST(FutureTest, WakeupCoalescesCascadesButSignalsWorkLeftAtPumpBoundary) {
  int notifications = 0;
  int calls = 0;
  FutureScheduler scheduler;
  scheduler.SetWakeupCallback([&] noexcept { ++notifications; });
  const auto enqueue = [&] {
    scheduler.PostUnscopedMicrotask([&] { ++calls; });
    scheduler.PostUnscopedMicrotask([&] { ++calls; });
    EXPECT_EQ(notifications, 1);
    ++calls;
  };

  scheduler.PostMicrotask(enqueue);
  ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
  EXPECT_EQ(calls, 3);
  EXPECT_EQ(notifications, 1);

  calls = 0;
  notifications = 0;
  scheduler.PostMicrotask(enqueue);
  ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return calls == 0; }),
            FuturePumpStep::Executed);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(notifications, 2);
  ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
  EXPECT_EQ(calls, 3);
}

TEST(FutureTest, WakeupSignalsTimerChangesAfterDrainingMicrotasks) {
  int notifications = 0;
  FutureScheduler scheduler;
  auto timer = scheduler.After(std::chrono::hours(1), [] { ADD_FAILURE(); });
  scheduler.SetWakeupCallback([&] noexcept { ++notifications; });
  EXPECT_EQ(notifications, 1);

  scheduler.PostMicrotask([&] {
    timer.Cancel();
    auto temporary = scheduler.After(std::chrono::hours(1), [] { ADD_FAILURE(); });
    temporary.Cancel();
    EXPECT_EQ(notifications, 2);
  });
  ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Executed);
  EXPECT_EQ(notifications, 3);
  EXPECT_EQ(scheduler.NextTimerDeadline(), std::nullopt);
}

TEST(FutureTest, WakeupLetsHostRearmForEarlierAndCancelledTimers) {
  int notifications = 0;
  FutureScheduler scheduler;
  scheduler.SetWakeupCallback([&] noexcept { ++notifications; });
  EXPECT_EQ(notifications, 0);
  EXPECT_EQ(scheduler.NextTimerDeadline(), std::nullopt);

  auto later = scheduler.After(std::chrono::hours(2), [] { ADD_FAILURE(); });
  const auto later_deadline = scheduler.NextTimerDeadline();
  ASSERT_TRUE(later_deadline);
  EXPECT_EQ(notifications, 1);
  EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);

  auto earlier = scheduler.After(std::chrono::hours(1), [] { ADD_FAILURE(); });
  const auto earlier_deadline = scheduler.NextTimerDeadline();
  ASSERT_TRUE(earlier_deadline);
  EXPECT_LT(*earlier_deadline, *later_deadline);
  EXPECT_EQ(notifications, 2);
  earlier.Cancel();
  EXPECT_EQ(scheduler.NextTimerDeadline(), later_deadline);
  EXPECT_EQ(notifications, 3);
  later.Cancel();
  EXPECT_EQ(scheduler.NextTimerDeadline(), std::nullopt);
  EXPECT_EQ(notifications, 4);
}

TEST(FutureTest, CompletionNotifiesObserversAsMicrotasksInRegistrationOrder) {
  bool woke_host = false;
  FutureScheduler scheduler;
  scheduler.SetWakeupCallback([&] noexcept { woke_host = true; });
  auto completer = scheduler.CreateHostCompleter();
  std::vector<int> notifications;
  completer.future().ObserveResult([&, first = std::make_unique<int>(1)](const FutureResult&) {
    notifications.push_back(*first);
  });
  completer.future().ObserveResult([&](const FutureResult&) { notifications.push_back(2); });
  constexpr auto kValue = 7;
  const auto completion = completer.Complete(Value::Integer(kValue));
  ASSERT_TRUE(completion.has_value());
  EXPECT_TRUE(woke_host);
  EXPECT_TRUE(notifications.empty());
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(notifications, (std::vector<int>{1, 2}));
}

TEST(FutureTest, ComputationPropagatesCallbackResolutionFailure) {
  Isolate isolate;
  const std::array arguments{Value::Null()};
  const FutureCallbacks callbacks{
      .resolve = [](Value) -> std::expected<FutureCallback, ExecutionStatus> {
        return std::unexpected(ExecutionStatus::InvalidIsolate);
      },
  };
  FutureCall call;
  call.operation = AsyncOperation::Microtask;
  call.values = arguments;
  const auto result = ExecuteFutureOperation(isolate, call, callbacks);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ExecutionStatus::InvalidIsolate);
}

TEST(FutureTest, ValueFactoryReportsForeignAdoptionAsInvalidIsolate) {
  Isolate isolate;
  Isolate other;
  Future source(&other.scheduler());
  const auto value = Value::Object(other.heap().AllocateFuture(source));
  ASSERT_NE(value.AsObject(), nullptr);
  const RootRange root(other.heap(), &value, 1);
  const auto future = Future::Value(value, &isolate.scheduler());
  EXPECT_EQ(future.state(), FutureState::Failed);
  EXPECT_EQ(future.result().diagnostic.status, ExecutionStatus::InvalidIsolate);
  EXPECT_TRUE(future.result().value.IsNull());
}

TEST(FutureTest, ReportsUnhandledErrorOnlyOnceAfterLateObservation) {
  FutureScheduler scheduler;
  int unhandled = 0;
  scheduler.SetUnhandledErrorHandler([&](const Future&, Value) { ++unhandled; });
  auto completer = scheduler.CreateHostCompleter();
  const auto future = completer.future();
  ASSERT_TRUE(completer.CompleteError(Value::Integer(kErrorValue)));
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(unhandled, 1);
  future.ObserveResult([](const FutureResult&) {});
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(unhandled, 1);
}

TEST(FutureTest, ObservedFailureDoesNotReportAsUnhandled) {
  FutureScheduler scheduler;
  int unhandled = 0;
  scheduler.SetUnhandledErrorHandler([&](const Future&, Value) { ++unhandled; });
  auto completer = scheduler.CreateHostCompleter();
  completer.future().ObserveResult([](const FutureResult&) {});
  ASSERT_TRUE(completer.CompleteError(Value::Integer(kErrorValue)));
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(unhandled, 0);
}

TEST(FutureTest, DirectResultObservationDoesNotQueueAnEmptyListener) {
  FutureScheduler scheduler;
  int unhandled = 0;
  scheduler.SetUnhandledErrorHandler([&](const Future&, Value) { ++unhandled; });
  Future future(&scheduler);
  future.MarkObserved();
  ASSERT_TRUE(future.CompleteError(Value::Integer(kErrorValue)));
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
  EXPECT_EQ(unhandled, 0);
  EXPECT_EQ(future.result().value.AsInteger(), kErrorValue);
}

TEST(FutureTest, PeriodicTimerReschedulesUntilItCancelsItself) {
  FutureScheduler scheduler;
  int calls = 0;
  Timer periodic;
  periodic = scheduler.Periodic(std::chrono::milliseconds(1), [&] {
    if (++calls == 2) {
      periodic.Cancel();
    }
  });
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
  EXPECT_EQ(calls, 2);
}

TEST(FutureTest, TimerCancellationPreservesRemainingInsertionOrderAcrossHeapRepairs) {
  constexpr std::size_t kTimers = 128;
  constexpr std::size_t kPermutationStride = 73;
  FutureScheduler scheduler;
  std::array<Timer, kTimers> timers;
  std::array<bool, kTimers> cancelled{};
  std::vector<std::size_t> calls;
  for (std::size_t index = 0; index < kTimers; ++index) {
    timers[index] =
        scheduler.After(std::chrono::milliseconds(1), [&, index] { calls.push_back(index); });
  }
  for (std::size_t index = 0; index < kTimers / 2; ++index) {
    const auto selected = (index * kPermutationStride) % kTimers;
    timers[selected].Cancel();
    cancelled[selected] = true;
  }
  Drain(scheduler);
  std::vector<std::size_t> expected;
  for (std::size_t index = 0; index < kTimers; ++index) {
    if (!cancelled[index]) {
      expected.push_back(index);
    }
  }
  EXPECT_EQ(calls, expected);
}

TEST(FutureTest, ZeroDelayTimersInterleaveWithDueDeadlineTimers) {
  constexpr auto kDelay = std::chrono::milliseconds(1);
  FutureScheduler scheduler;
  std::vector<int> calls;
  std::ignore = scheduler.After({}, [&] { calls.push_back(1); });
  std::ignore = scheduler.After(kDelay, [&] { calls.push_back(2); });
  auto cancelled = scheduler.After({}, [&] { calls.push_back(3); });
  std::this_thread::sleep_for(kDelay);
  std::ignore = scheduler.After({}, [&] { calls.push_back(4); });
  cancelled.Cancel();
  Drain(scheduler);
  EXPECT_EQ(calls, (std::vector<int>{1, 2, 4}));
}

TEST(FutureTest, CancellingInteriorZeroDelayTimersKeepsLiveHandlesAndOrder) {
  constexpr std::size_t kInteriorCount = 64;
  FutureScheduler scheduler;
  std::vector<int> calls;
  std::ignore = scheduler.After({}, [&] { calls.push_back(1); });
  std::array<Timer, kInteriorCount> interior;
  for (auto& timer : interior) {
    timer = scheduler.After({}, [] { ADD_FAILURE(); });
  }
  auto last = scheduler.After({}, [] { ADD_FAILURE(); });
  for (auto& timer : interior) {
    timer.Cancel();
  }
  last.Cancel();
  std::ignore = scheduler.After({}, [&] { calls.push_back(2); });
  Drain(scheduler);
  EXPECT_EQ(calls, (std::vector<int>{1, 2}));
}

TEST(FutureTest, ClosingRunReleasesUnpublishedTimerCallback) {
  FutureScheduler scheduler;
  auto marker = std::make_shared<int>(0);
  const std::weak_ptr<int> lifetime = marker;
  auto callback = [marker = std::move(marker)] { ++*marker; };
  FutureRunScope run(scheduler);
  scheduler.PostOwnedTimer<decltype(callback)>({}, {}, std::move(callback));
  ASSERT_FALSE(lifetime.expired());
  run.Close();
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
}

TEST(FutureTest, UnscopedTimerRetainsItsAnchorAndInterleavesWithPublishedTimers) {
  constexpr auto kFirst = 1;
  constexpr auto kMiddle = 2;
  constexpr auto kLast = 3;
  constexpr auto kRadix = 10;
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  auto* witness = heap.AllocateValueSlots(1);
  ASSERT_NE(witness, nullptr);
  const auto rooted = Value::Object(witness);
  const RootRange root(heap, &rooted, 1, std::nullopt);
  auto* anchor = heap.AllocateValueSlots(1);
  ASSERT_NE(anchor, nullptr);
  heap.SetValueSlot(*anchor, 0, rooted);
  auto& result = Heap::ValueSlots(*witness).front();
  std::ignore = scheduler.After({}, [&] {
    heap.Collect();
    result = Value::Integer(kFirst);
  });
  scheduler.PostManagedImmediateTimer(*anchor, [](HeapObject& queued) {
    auto& value = Heap::ValueSlots(*Heap::ValueSlots(queued).front().AsObject()).front();
    value = Value::Integer((value.AsInteger() * kRadix) + kMiddle);
  });
  std::ignore =
      scheduler.After({}, [&] { result = Value::Integer((result.AsInteger() * kRadix) + kLast); });
  heap.Collect();
  Drain(scheduler);
  const auto first_two = (kFirst * kRadix) + kMiddle;
  EXPECT_EQ(result.AsInteger(), (first_two * kRadix) + kLast);
}

TEST(FutureTest, ClosingRunInsideTimerPreservesOuterRunAndStopsPeriodicRescheduling) {
  FutureScheduler scheduler;
  FutureRunScope outer(scheduler);
  FutureRunScope inner(scheduler);
  int timer_calls = 0;
  static_cast<void>(scheduler.Periodic(std::chrono::milliseconds(1), [&] {
    ++timer_calls;
    inner.Close();
  }));
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(timer_calls, 1);
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
  Future next(&scheduler);
  EXPECT_TRUE(outer.IsOwnerOf(next));
  int task_calls = 0;
  scheduler.PostMicrotask([&] { ++task_calls; });
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(task_calls, 1);
}

TEST(FutureTest, ClosingRunCanRetireAnOutsideEndpointCapturedByAQueuedTask) {
  FutureScheduler scheduler;
  auto capture = std::make_shared<int>();
  const std::weak_ptr<int> released = capture;
  auto completer = scheduler.CreateHostCompleter();
  completer.future().ObserveResult([capture = std::move(capture)](const FutureResult&) {});
  auto endpoint = std::move(completer).Detach();
  FutureRunScope run(scheduler);
  scheduler.PostMicrotask([endpoint = std::move(endpoint)] {});
  run.Close();
  EXPECT_FALSE(released.expired());
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_TRUE(released.expired());
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
}

TEST(FutureTest, CrossThreadCompletionOnlyPublishesOnOwnerThread) {
  FutureScheduler scheduler;
  auto completer = scheduler.CreateHostCompleter();
  auto future = completer.future();
  const auto owner = std::this_thread::get_id();
  std::thread::id notified_thread;
  Value observed = Value::Null();
  future.ObserveResult([&](const FutureResult& result) {
    notified_thread = std::this_thread::get_id();
    observed = result.value;
  });
  std::thread producer([&] { EXPECT_TRUE(completer.Complete(Value::Integer(kExpectedValue))); });
  producer.join();
  EXPECT_EQ(future.state(), FutureState::Pending);
  EXPECT_EQ(notified_thread, std::thread::id{});
  ASSERT_EQ(scheduler.PumpUntil(future), FuturePumpResult::Completed);
  ASSERT_EQ(future.state(), FutureState::Succeeded);
  ASSERT_TRUE(observed.IsInteger());
  EXPECT_EQ(observed.AsInteger(), kExpectedValue);
  EXPECT_EQ(notified_thread, owner);
}

TEST(FutureTest, ConcurrentProducersKeepPerProducerFifo) {
  FutureScheduler scheduler;
  std::array<int, kThreadCount> next{};
  std::vector<std::thread> workers;
  workers.reserve(next.size());
  for (std::size_t producer = 0; producer < next.size(); ++producer) {
    workers.emplace_back([&, producer] {
      for (int index = 0; index < kMessagesPerThread; ++index) {
        scheduler.PostMicrotask([&, producer, index] {
          EXPECT_EQ(next[producer]++, index) << "producer " << producer;
        });
      }
    });
  }
  for (auto& worker : workers) {
    worker.join();
  }
  Drain(scheduler);
  for (const auto delivered : next) {
    EXPECT_EQ(delivered, kMessagesPerThread);
  }
}

TEST(FutureTest, ConcurrentCompletionHasOneWinner) {
  FutureScheduler scheduler;
  auto completer = scheduler.CreateHostCompleter();
  std::atomic_int winners{0};
  std::vector<std::thread> producers;
  producers.reserve(kThreadCount);
  for (int index = 0; index < kThreadCount; ++index) {
    producers.emplace_back([&, index] {
      if (completer.Complete(Value::Integer(index))) {
        ++winners;
      }
    });
  }
  for (auto& producer : producers) {
    producer.join();
  }
  Drain(scheduler);
  EXPECT_EQ(winners.load(), 1);
  EXPECT_EQ(completer.future().state(), FutureState::Succeeded);
}

TEST(FutureTest, HostMessageInterruptsTimerWait) {
  FutureScheduler scheduler;
  bool timer_fired = false;
  bool host_fired = false;
  auto timer = scheduler.After(std::chrono::seconds(1), [&] { timer_fired = true; });
  std::thread producer([&] { scheduler.PostMicrotask([&] { host_fired = true; }); });
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  producer.join();
  EXPECT_TRUE(host_fired);
  EXPECT_FALSE(timer_fired);
  timer.Cancel();
}

TEST(FutureTest, CancelledTimerReleasesCallbackImmediately) {
  FutureScheduler scheduler;
  auto retained = std::make_shared<int>(kExpectedValue);
  const std::weak_ptr<int> lifetime = retained;
  auto timer = scheduler.After(std::chrono::hours(1), [retained] {});
  retained.reset();
  EXPECT_FALSE(lifetime.expired());
  timer.Cancel();
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
}

TEST(FutureTest, ShutdownDrainsCancellationPostedWhileClosingTimers) {
  FutureScheduler scheduler;
  Timer later;
  auto cancel_on_release = std::shared_ptr<void>(nullptr, [&later](void*) {
    std::thread host([&later] { later.Cancel(); });
    host.join();
  });
  std::ignore = scheduler.After({}, [release = std::move(cancel_on_release)] {});
  later = scheduler.After({}, [] { ADD_FAILURE(); });
  scheduler.Shutdown();
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
}

TEST(FutureTest, ConcurrentCancellationObserversRunExactlyOnce) {
  CancellationToken token;
  int registered_calls = 0;
  token.Observe([&] { ++registered_calls; });
  std::atomic_int called{0};
  std::vector<std::thread> observers;
  observers.reserve(kThreadCount);
  for (int index = 0; index < kThreadCount; ++index) {
    observers.emplace_back([&] {
      for (int count = 0; count < kMessagesPerThread; ++count) {
        token.Observe([&] { ++called; });
      }
    });
  }
  token.Cancel();
  for (auto& observer : observers) {
    observer.join();
  }
  token.Cancel();
  EXPECT_TRUE(token.IsCancelled());
  EXPECT_EQ(registered_calls, 1);
  EXPECT_EQ(called.load(), kThreadCount * kMessagesPerThread);
}

TEST(FutureTest, ManagedCancellationSharesStateWhenPublishedBeforeOrAfterCancellation) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  for (const bool cancelled_before_publication : {false, true}) {
    SCOPED_TRACE(cancelled_before_publication);
    auto* object = heap.AllocateCancellationToken();
    ASSERT_NE(object, nullptr);
    const auto owner = Value::Object(object);
    const RootRange root(heap, &owner, 1);
    auto& token = *Heap::GetCancellationToken(*object);
    EXPECT_FALSE(token.IsCancelled());
    if (cancelled_before_publication) {
      token.Cancel();
    }
    auto shared = token;
    EXPECT_EQ(shared.IsCancelled(), cancelled_before_publication);
    std::atomic_int callbacks{0};
    shared.Observe([&] { ++callbacks; });
    std::thread worker{[shared] mutable { shared.Cancel(); }};
    worker.join();
    token.Cancel();
    EXPECT_TRUE(token.IsCancelled());
    EXPECT_TRUE(shared.IsCancelled());
    EXPECT_EQ(callbacks.load(), 1);
  }
}

TEST(FutureTest, HandlerAttachedDuringCheckpointSuppressesUnhandledReport) {
  FutureScheduler scheduler;
  int unhandled = 0;
  scheduler.SetUnhandledErrorHandler([&](const Future&, Value) { ++unhandled; });
  const auto future = Future::Error(Value::Integer(1), &scheduler);
  scheduler.PostMicrotask([future] { future.ObserveResult([](const FutureResult&) {}); });
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(unhandled, 0);
}

TEST(FutureTest, HeapOwnedResultCyclesDoNotBecomeExternalRoots) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  {
    Future future(&isolate.scheduler());
    const auto object = Value::Object(heap.AllocateFuture(future));
    RootRange root(heap, &object, 1);
    auto* holder = heap.AllocateInstance(*layout);
    ASSERT_TRUE(heap.SetField(*holder, 0, object));
    ASSERT_TRUE(future.Complete(Value::Object(holder)));
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0);
}

TEST(FutureTest, BindingRejectsDifferentIsolate) {
  Isolate first;
  Isolate second;
  auto future = Future::Value(Value::Integer(kExpectedValue));
  ASSERT_TRUE(future.Bind(first.scheduler(), first.heap()));
  const auto rebound = future.Bind(second.scheduler(), second.heap());
  ASSERT_FALSE(rebound);
  EXPECT_EQ(rebound.error(), ExecutionStatus::InvalidIsolate);
}

TEST(FutureTest, BindingSchedulesUnboundNativeCompletion) {
  Isolate first;
  auto future = Future::Value(Value::Integer(kExpectedValue));
  ASSERT_EQ(future.state(), FutureState::Succeeded);
  EXPECT_EQ(future.result().value.AsInteger(), kExpectedValue);
  ASSERT_TRUE(future.Bind(first.scheduler(), first.heap()));
  Value observed = Value::Null();
  future.ObserveResult([&](const FutureResult& result) { observed = result.value; });
  EXPECT_TRUE(observed.IsNull());
  ASSERT_EQ(first.scheduler().PumpOne(), FuturePumpStep::Executed);
  ASSERT_TRUE(observed.IsInteger());
  EXPECT_EQ(observed.AsInteger(), kExpectedValue);
}

TEST(FutureTest, ManagedIntegerFutureSharesCompletionAfterWrapperCollection) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& scheduler = isolate.scheduler();
  auto* object = heap.AllocateIntegerFuture(std::nullopt);
  ASSERT_NE(object, nullptr);
  auto& future = *Heap::GetFuture(*object);
  auto host = future.Rooted();
  Value observed;
  host.ObserveResult([&](const FutureResult& result) { observed = result.value; });
  ASSERT_TRUE(future.Complete(Value::Integer(kExpectedValue)));
  EXPECT_TRUE(observed.IsNull());

  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0);
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  ASSERT_TRUE(observed.IsInteger());
  EXPECT_EQ(observed.AsInteger(), kExpectedValue);
  const auto result = host.succeeded_value();
  ASSERT_TRUE(result);
  EXPECT_EQ(result->AsInteger(), kExpectedValue);
}

TEST(FutureTest, ManagedIntegerFutureKeepsObservationWhenFailureNeedsSharedState) {
  Isolate isolate;
  auto& scheduler = isolate.scheduler();
  int unhandled = 0;
  scheduler.SetUnhandledErrorHandler([&](const Future&, Value) { ++unhandled; });
  auto* object = isolate.heap().AllocateIntegerFuture(std::nullopt);
  ASSERT_NE(object, nullptr);
  auto& future = *Heap::GetFuture(*object);
  future.MarkObserved();
  ASSERT_TRUE(future.CompleteError(Value::Integer(kErrorValue)));
  EXPECT_EQ(future.state(), FutureState::Failed);
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
  EXPECT_EQ(unhandled, 0);
}

TEST(FutureTest, ObservedErrorCheckpointsCountOnlyLiveQueueEntries) {
  Isolate isolate;
  auto& scheduler = isolate.scheduler();
  scheduler.PostObservedErrorCheckpoints(0);
  scheduler.PostObservedErrorCheckpoints(1);
  scheduler.PostObservedErrorCheckpoints(1);
  {
    FutureRunScope run(scheduler);
    scheduler.PostObservedErrorCheckpoints(0);
    scheduler.PostObservedErrorCheckpoints(3);
  }
  for (int index = 0; index < 2; ++index) {
    int checks = 0;
    EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork, [&] { return ++checks <= 2; }),
              FuturePumpStep::Executed);
  }
  EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::ReadyWork), FuturePumpStep::Idle);
}

TEST(FutureTest, ObserversBorrowOneCompletion) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  Future future(&isolate.scheduler());
  future.AttachHeap(heap);
  const FutureResult* first = nullptr;
  const FutureResult* second = nullptr;
  const FutureResult* late = nullptr;
  future.ObserveResult([&](const FutureResult& result) { first = &result; });
  future.ObserveResult([&](const FutureResult& result) { second = &result; });
  ASSERT_TRUE(future.CompleteError(
      Value::Integer(kErrorValue),
      {.message = "failure",
       .stack_trace = {{.function = "host", .source_path = "input.vela", .identity = {}}},
       .origin = {}}));
  ASSERT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  future.ObserveResult([&](const FutureResult& result) { late = &result; });
  ASSERT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  ASSERT_NE(first, nullptr);
  EXPECT_EQ(first, second);
  EXPECT_EQ(first, late);
}

TEST(FutureTest, MixedObserversPreserveOrderAfterPendingCompactionAndQueuedCancellation) {
  Isolate isolate(1);
  Future future(&isolate.scheduler());
  future.AttachHeap(isolate.heap());
  std::vector<int> calls;
  future.ObserveResult([&](const FutureResult&) { calls.push_back(1); });
  constexpr std::size_t kObservers = 8;
  constexpr int kLastObserver = 10;
  constexpr int kSurvivingObserver = 5;
  constexpr std::size_t kQueuedCancellation = 5;
  std::array<FutureObservation, kObservers> observations;
  for (std::size_t index = 0; index < observations.size(); ++index) {
    auto observation = future.SubscribeResult(
        [&, index](const FutureResult&) { calls.push_back(static_cast<int>(index) + 2); });
    ASSERT_TRUE(observation.has_value());
    observations[index] = std::move(*observation);
  }
  for (const auto index : {0U, 2U, 4U, 6U, 7U, 1U}) {
    observations[index].Cancel();
  }
  future.ObserveResult([&](const FutureResult&) { calls.push_back(kLastObserver); });
  ASSERT_TRUE(future.Complete(Value::Integer(kExpectedValue)));
  observations[kQueuedCancellation].Cancel();
  isolate.heap().Collect();
  Drain(isolate.scheduler());
  EXPECT_EQ(calls, (std::vector<int>{1, kSurvivingObserver, kLastObserver}));
}

TEST(FutureTest, PostedCompletionAndMultipleAdoptionsPreserveErrorDiagnostic) {
  constexpr std::size_t kMessageSize = 128;
  FutureScheduler scheduler;
  Future source(&scheduler);
  Future first(&scheduler);
  Future second(&scheduler);
  first.MarkObserved();
  second.MarkObserved();
  const FutureDiagnostic diagnostic{
      .message = std::string(kMessageSize, 'e'),
      .stack_trace = {{.function = "source", .source_path = "input.vela", .identity = {}}},
      .origin = {},
  };
  std::optional<FutureCompletionError> completion_error;
  std::thread host{[copy = source, diagnostic, &completion_error] mutable {
    if (const auto completion = copy.CompleteError(Value::Integer(kErrorValue), diagnostic);
        !completion) {
      completion_error = completion.error();
    }
  }};
  host.join();
  ASSERT_FALSE(completion_error.has_value());
  ASSERT_TRUE(first.Adopt(source));
  ASSERT_TRUE(second.Adopt(source));
  ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
  const auto error_identity = source.result().diagnostic.origin.identity;
  const std::array observed{&source, &first, &second};
  for (const auto* future : observed) {
    const auto& result = future->result();
    EXPECT_EQ(result.state, FutureState::Failed);
    EXPECT_EQ(result.value.AsInteger(), kErrorValue);
    EXPECT_EQ(result.diagnostic.message, diagnostic.message);
    ASSERT_EQ(result.diagnostic.stack_trace.size(), 1U);
    EXPECT_EQ(result.diagnostic.stack_trace.front().function, "source");
    EXPECT_EQ(result.diagnostic.origin.identity, error_identity);
  }
}

TEST(FutureTest, ObserverReferencesSurviveQueuedAndActiveCollection) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  Future future(&isolate.scheduler());
  future.AttachHeap(heap);
  auto references = std::make_shared<std::vector<Value>>();
  references->push_back(Value::String(heap.AllocateString("listener")));
  std::string observed;
  future.ObserveResult(
      [&](const FutureResult&) {
        heap.Collect();
        observed = references->front().AsString()->value();
      },
      references);
  ASSERT_TRUE(future.Complete(Value::Null()));
  heap.Collect();
  ASSERT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(observed, "listener");
  references.reset();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0);
}

TEST(FutureTest, DiscardingQueuedObserversReleasesRootsAndSelfCaptures) {
  Isolate isolate;
  auto& heap = isolate.heap();
  Future future(&isolate.scheduler());
  future.AttachHeap(heap);
  auto references = std::make_shared<std::vector<Value>>();
  references->push_back(Value::String(heap.AllocateString("queued")));
  auto marker = std::make_shared<int>(kExpectedValue);
  const std::weak_ptr<int> lifetime = marker;
  future.ObserveResult([self = future.Internal(), marker](const FutureResult&) {}, references);
  references.reset();
  marker.reset();
  ASSERT_TRUE(future.Complete(Value::Null()));
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1);
  isolate.scheduler().Shutdown();
  heap.Collect();
  EXPECT_TRUE(lifetime.expired());
  EXPECT_EQ(heap.object_count(), 0);
}

TEST(FutureTest, DroppingNonfinalHostHandleDoesNotPostAnEmptyEvent) {
  FutureScheduler scheduler;
  Future future(&scheduler);
  std::thread host([copy = future] {});
  host.join();
  EXPECT_EQ(scheduler.PumpOne(), FuturePumpStep::Idle);
}

TEST(FutureTest, FinalHostHandleDestroysPendingCallbacksOnOwnerThread) {
  for (const bool tracked : {false, true}) {
    SCOPED_TRACE(tracked);
    FutureScheduler scheduler;
    std::optional<FutureRunScope> run;
    if (tracked) {
      run.emplace(scheduler);
    }
    std::thread::id destroyed_on;
    auto resource = std::make_shared<test::DestructionThread>(destroyed_on);
    Future future(&scheduler);
    future.ObserveResult([resource](const FutureResult&) {});
    resource.reset();
    std::thread host([owned = std::move(future)] {});
    host.join();
    EXPECT_EQ(destroyed_on, std::thread::id{});
    ASSERT_EQ(scheduler.PumpOne(), FuturePumpStep::Executed);
    EXPECT_EQ(destroyed_on, std::this_thread::get_id());
  }
}

TEST(FutureTest, PostedSelfAdoptionFailsOnOwnerThreadWithTheSameReason) {
  Isolate isolate;
  auto& heap = isolate.heap();
  Future future(&isolate.scheduler());
  const auto value = Value::Object(heap.AllocateFuture(future));
  RootRange root(heap, &value, 1);
  ExpectAdoptionFailure(isolate.scheduler(), future, value, FutureCompletionError::SelfAdoption,
                        ExecutionStatus::FutureSelfAdoption);
}

TEST(FutureTest, PostedForeignAdoptionReportsInvalidIsolate) {
  Isolate isolate;
  Isolate other;
  Future future(&isolate.scheduler());
  future.AttachHeap(isolate.heap());
  const auto source = Value::Object(other.heap().AllocateFuture(Future(&other.scheduler())));
  RootRange root(other.heap(), &source, 1);
  ExpectAdoptionFailure(isolate.scheduler(), future, source,
                        FutureCompletionError::DifferentIsolate, ExecutionStatus::InvalidIsolate);
}

TEST(FutureTest, UnboundReentrantObserversKeepSynchronousNotificationOrder) {
  Future future;
  std::vector<int> notifications;
  future.ObserveResult([&](const FutureResult&) {
    notifications.push_back(1);
    future.ObserveResult([&](const FutureResult&) { notifications.push_back(3); });
  });
  future.ObserveResult([&](const FutureResult&) { notifications.push_back(2); });
  ASSERT_TRUE(future.Complete(Value::Null()));
  EXPECT_EQ(notifications, (std::vector<int>{1, 3, 2}));
}

}  // namespace
}  // namespace vela::runtime
