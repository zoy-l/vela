#include "runtime/async/future.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <semaphore>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "base/execution_status.h"

#include "runtime/isolate/isolate.h"
#include "runtime/testing/thread_destruction_test_support.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr std::int64_t kCompletionValue = 42;

TEST(FutureCompletionEndpointTest, IdlePumpReturnsAndWaitingPumpPublishesOnOwnerThread) {
  Isolate isolate(1);
  auto& scheduler = isolate.scheduler();
  auto completer = scheduler.CreateHostCompleter();
  auto future = completer.future();
  future.AttachHeap(isolate.heap());
  EXPECT_EQ(scheduler.PumpUntil(future), FuturePumpResult::Idle);
  auto endpoint = std::move(completer).Detach();
  const auto owner = std::this_thread::get_id();
  std::thread::id notified_on;
  future.ObserveResult([&](const FutureResult&) { notified_on = std::this_thread::get_id(); });
  std::atomic_bool accepted = false;
  std::thread host([endpoint, &accepted] {
    accepted = endpoint.Complete(Value::Integer(kCompletionValue)).has_value();
  });
  const auto completed = scheduler.PumpUntil(future, FuturePumpMode::WaitForHost);
  host.join();
  EXPECT_TRUE(accepted);
  EXPECT_EQ(completed, FuturePumpResult::Completed);
  ASSERT_EQ(future.state(), FutureState::Succeeded);
  EXPECT_EQ(future.result().value.AsInteger(), kCompletionValue);
  EXPECT_EQ(notified_on, owner);
}

TEST(FutureCompletionEndpointTest, WakeupReachesAnExternalLoopBeforeOwnerDelivery) {
  std::counting_semaphore<> notified(0);
  FutureScheduler scheduler;
  auto completer = scheduler.CreateHostCompleter();
  auto future = completer.future();
  auto endpoint = std::move(completer).Detach();
  scheduler.SetWakeupCallback([&] noexcept { notified.release(); });

  std::jthread host([&] { EXPECT_TRUE(endpoint.Complete(Value::Integer(kCompletionValue))); });
  ASSERT_TRUE(notified.try_acquire_for(std::chrono::seconds(5)));
  EXPECT_EQ(future.state(), FutureState::Pending);
  ASSERT_EQ(scheduler.PumpUntil(future, FuturePumpMode::ReadyWork), FuturePumpResult::Completed);
  EXPECT_EQ(future.result().value.AsInteger(), kCompletionValue);
}

TEST(FutureCompletionEndpointTest, WakeupsCanOverlapAndClearingWaitsForTheInFlightCallback) {
  constexpr auto kStartTimeout = std::chrono::seconds(5);
  std::binary_semaphore first_started(0);
  std::binary_semaphore second_started(0);
  std::binary_semaphore release_first(0);
  std::binary_semaphore cleared(0);
  std::atomic<int> notifications{0};
  FutureScheduler scheduler;
  scheduler.SetWakeupCallback([&] noexcept {
    if (notifications.fetch_add(1, std::memory_order_relaxed) == 0) {
      first_started.release();
      release_first.acquire();
    } else {
      second_started.release();
    }
  });

  std::jthread first([&] { scheduler.PostMicrotask([] {}); });
  EXPECT_TRUE(first_started.try_acquire_for(kStartTimeout));
  std::jthread second([&] { scheduler.PostMicrotask([] {}); });
  EXPECT_TRUE(second_started.try_acquire_for(kStartTimeout));
  std::jthread unblock([&] {
    EXPECT_FALSE(cleared.try_acquire_for(std::chrono::milliseconds(50)));
    release_first.release();
  });
  scheduler.SetWakeupCallback({});
  cleared.release();
}

TEST(FutureCompletionEndpointTest, CompletesOnlyOnce) {
  FutureScheduler scheduler;
  const auto endpoint = scheduler.CreateHostCompleter().Detach();
  ASSERT_TRUE(endpoint.Complete(Value::Integer(kCompletionValue)));
  const auto duplicate = endpoint.Complete(Value::Null());
  ASSERT_FALSE(duplicate);
  EXPECT_EQ(duplicate.error(), FutureCompletionError::AlreadyCompleted);
}

TEST(FutureCompletionEndpointTest, InvalidTextRetainsItsFailureDiagnostic) {
  Isolate isolate;
  auto& scheduler = isolate.scheduler();
  auto completer = scheduler.CreateHostCompleter();
  auto future = completer.future();
  future.AttachHeap(isolate.heap());
  auto endpoint = std::move(completer).Detach();
  ASSERT_TRUE(endpoint.CompleteText(std::string(1, '\xff')));
  ASSERT_EQ(scheduler.PumpUntil(future), FuturePumpResult::Completed);
  ASSERT_EQ(future.state(), FutureState::Failed);
  EXPECT_EQ(future.result().diagnostic.status, ExecutionStatus::TypeError);
  EXPECT_EQ(future.result().diagnostic.message, ExecutionStatusName(ExecutionStatus::TypeError));
}

TEST(FutureCompletionEndpointTest, LastHostHandleReleasesProducerAndPendingReferencesOnOwner) {
  FutureScheduler scheduler;
  std::thread::id released_on;
  auto completer = scheduler.CreateHostCompleter();
  completer.future().ObserveResult(
      [resource = std::make_shared<test::DestructionThread>(released_on)](const FutureResult&) {});
  auto endpoint = std::move(completer).Detach();
  std::thread host([endpoint = std::move(endpoint)] {});
  host.join();
  EXPECT_EQ(released_on, std::thread::id{});
  ASSERT_EQ(scheduler.PumpOne(FuturePumpMode::WaitForHost), FuturePumpStep::Executed);
  EXPECT_EQ(released_on, std::this_thread::get_id());
  EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::WaitForHost), FuturePumpStep::Idle);
}

TEST(FutureCompletionEndpointTest, StaleEndpointReleasesCallbacksAndCannotCompleteNewRun) {
  FutureCompletionEndpoint stale;
  std::weak_ptr<int> retained;
  {
    Isolate isolate(1);
    auto completer = isolate.scheduler().CreateHostCompleter();
    auto marker = std::make_shared<int>(0);
    retained = marker;
    completer.future().ObserveResult([marker](const FutureResult&) { ++*marker; });
    stale = std::move(completer).Detach();
  }
  EXPECT_TRUE(retained.expired());
  Isolate isolate;
  auto completer = isolate.scheduler().CreateHostCompleter();
  auto future = completer.future();
  const auto endpoint = std::move(completer).Detach();
  std::thread host([stale] {
    const auto completion = stale.Complete(Value::Integer(kCompletionValue));
    ASSERT_FALSE(completion);
    EXPECT_EQ(completion.error(), FutureCompletionError::Closed);
  });
  host.join();
  const auto failure = stale.CompleteError(Value::Null());
  ASSERT_FALSE(failure);
  EXPECT_EQ(failure.error(), FutureCompletionError::Closed);
  EXPECT_EQ(future.state(), FutureState::Pending);
  ASSERT_TRUE(endpoint.Complete(Value::Integer(kCompletionValue)));
  ASSERT_EQ(isolate.scheduler().PumpUntil(future), FuturePumpResult::Completed);
  ASSERT_EQ(future.state(), FutureState::Succeeded);
  EXPECT_EQ(future.result().value.AsInteger(), kCompletionValue);
}

TEST(FutureCompletionEndpointTest, ShutdownDiscardsQueuedCompletionAndTimers) {
  Isolate isolate;
  auto& scheduler = isolate.scheduler();
  auto wakeup_marker = std::make_shared<int>(0);
  std::weak_ptr<int> retained_wakeup = wakeup_marker;
  scheduler.SetWakeupCallback([marker = std::move(wakeup_marker)] noexcept { ++*marker; });
  bool called = false;
  auto completer = scheduler.CreateHostCompleter();
  completer.future().ObserveResult([&](const FutureResult&) { called = true; });
  auto endpoint = std::move(completer).Detach();
  static_cast<void>(scheduler.After(std::chrono::milliseconds(0), [&] { called = true; }));
  std::atomic_bool accepted = false;
  std::thread host([endpoint, &accepted] {
    accepted = endpoint.Complete(Value::Integer(kCompletionValue)).has_value();
  });
  host.join();
  ASSERT_TRUE(accepted);
  scheduler.Shutdown();
  EXPECT_TRUE(retained_wakeup.expired());
  EXPECT_EQ(scheduler.PumpOne(FuturePumpMode::WaitForHost), FuturePumpStep::Idle);
  EXPECT_FALSE(called);
}

TEST(FutureCompletionEndpointTest, ConcurrentShutdownAndCompletionHaveNoLateCallbacks) {
  constexpr std::uint32_t kRuns = 64;
  for (std::uint32_t run = 0; run < kRuns; ++run) {
    FutureCompletionEndpoint endpoint;
    auto isolate = std::make_unique<Isolate>(1);
    auto completer = isolate->scheduler().CreateHostCompleter();
    bool called = false;
    completer.future().ObserveResult([&](const FutureResult&) { called = true; });
    endpoint = std::move(completer).Detach();
    std::atomic_bool start = false;
    std::atomic_bool valid = false;
    std::thread host([endpoint, &start, &valid] {
      start.wait(false);
      const auto completion = endpoint.Complete(Value::Integer(kCompletionValue));
      valid = completion.has_value() || completion.error() == FutureCompletionError::Closed;
    });
    start = true;
    start.notify_one();
    isolate.reset();
    host.join();
    EXPECT_TRUE(valid);
    EXPECT_FALSE(called);
  }
}

}  // namespace
}  // namespace vela::runtime
