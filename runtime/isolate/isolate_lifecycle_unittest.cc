#include "runtime/isolate/isolate.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <thread>
#include <utility>

#include <gtest/gtest.h>

#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/host_root.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/native/native_api.h"
#include "runtime/native/native_function.h"
#include "runtime/testing/thread_destruction_test_support.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

std::int64_t HostAnswer() noexcept {
  constexpr std::int64_t kAnswer = 42;
  return kAnswer;
}

TEST(IsolateLifecycleTest, BindingSnapshotIsFixedAndSharesTheSameNativeImplementation) {
  Isolate isolate;
  ASSERT_TRUE(isolate.RegisterNative(NativeFunction::Bind<HostAnswer>("host.answer")));
  const auto snapshot = isolate.FreezeBindings();
  const auto refused = isolate.RegisterNative(NativeFunction::Bind<HostAnswer>("host.other"));
  ASSERT_FALSE(refused);
  EXPECT_EQ(refused.error(), NativeRegistrationError::BindingsFrozen);
  Isolate candidate(snapshot);
  EXPECT_EQ(isolate.FindNative("host.answer"), candidate.FindNative("host.answer"));
  const auto changed = candidate.RegisterNative(NativeFunction::Bind<HostAnswer>("host.other"));
  ASSERT_FALSE(changed);
  EXPECT_EQ(changed.error(), NativeRegistrationError::BindingsFrozen);
}

TEST(IsolateLifecycleTest, SharedRootBlocksStopUntilTheLastHostHandleIsReleased) {
  Isolate isolate;
  auto created = HostRoot::Create(isolate, Value::Null());
  ASSERT_TRUE(created);
  std::optional<HostRoot> first(std::move(*created));
  auto second = first;
  const auto initial = isolate.ReloadBlockers();
  ASSERT_EQ(initial.size(), 1U);
  EXPECT_EQ(initial.front().kind, ExternalResourceKind::Persistent);
  first.reset();
  const auto refused = isolate.TryStop();
  ASSERT_FALSE(refused);
  ASSERT_EQ(refused.error().size(), 1U);
  EXPECT_EQ(refused.error().front().identity, initial.front().identity);
  second.reset();
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, RawHostRootsAlsoRequireReleaseEvenWithoutManagedValues) {
  Isolate isolate;
  {
    const auto value = Value::Integer(42);
    const RootRange root(isolate.heap(), &value, 1);
    const auto refused = isolate.TryStop();
    ASSERT_FALSE(refused);
    ASSERT_EQ(refused.error().size(), 1U);
    EXPECT_EQ(refused.error().front().kind, ExternalResourceKind::RootRange);
  }
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, ExternalFutureCopiesHaveOneIdentityAndAnExactReferenceCount) {
  Isolate isolate;
  {
    Future future(&isolate.scheduler());
    std::optional<Future> copy(future);
    const auto resources = isolate.ReloadBlockers();
    ASSERT_EQ(resources.size(), 1U);
    EXPECT_EQ(resources.front().kind, ExternalResourceKind::Future);
    EXPECT_EQ(resources.front().references, 2U);
    copy.reset();
    const auto remaining = isolate.ReloadBlockers();
    ASSERT_EQ(remaining.size(), 1U);
    EXPECT_EQ(remaining.front().identity, resources.front().identity);
    EXPECT_EQ(remaining.front().references, 1U);
    EXPECT_FALSE(isolate.TryStop());
  }
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, UnboundFutureIsRegisteredWhenItBindsToTheIsolate) {
  Isolate isolate;
  {
    Future future;
    ASSERT_TRUE(future.Bind(isolate.scheduler(), isolate.heap()));
    const auto resources = isolate.ReloadBlockers();
    ASSERT_EQ(resources.size(), 1U);
    EXPECT_EQ(resources.front().kind, ExternalResourceKind::Future);
    EXPECT_FALSE(isolate.TryStop());
  }
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, InternalFutureRegistersOnceWhenPublishedToTheHost) {
  Isolate isolate;
  auto pending = Future::PendingInternal(isolate.scheduler());
  ASSERT_TRUE(isolate.ReloadBlockers().empty());
  std::uint64_t identity = 0;
  {
    const auto host = pending.Rooted();
    std::optional<Future> copy(host);
    const auto resources = isolate.ReloadBlockers();
    ASSERT_EQ(resources.size(), 1U);
    EXPECT_EQ(resources.front().kind, ExternalResourceKind::Future);
    EXPECT_EQ(resources.front().references, 2U);
    identity = resources.front().identity;
    copy.reset();
    const auto remaining = isolate.ReloadBlockers();
    ASSERT_EQ(remaining.size(), 1U);
    EXPECT_EQ(remaining.front().references, 1U);
  }
  ASSERT_TRUE(isolate.ReloadBlockers().empty());
  {
    const auto host = pending.Rooted();
    const auto resources = isolate.ReloadBlockers();
    ASSERT_EQ(resources.size(), 1U);
    EXPECT_EQ(resources.front().identity, identity);
    EXPECT_EQ(resources.front().references, 1U);
  }
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, PendingEndpointClosesAndReleasesReferencesWithoutBlockingStop) {
  Isolate isolate;
  auto marker = std::make_shared<int>(0);
  const std::weak_ptr<int> lifetime = marker;
  auto completer = isolate.scheduler().CreateHostCompleter();
  completer.future().ObserveResult([marker](const FutureResult&) { ++*marker; });
  auto endpoint = std::move(completer).Detach();
  marker.reset();
  ASSERT_TRUE(isolate.ReloadBlockers().empty());
  ASSERT_TRUE(isolate.TryStop());
  EXPECT_TRUE(lifetime.expired());
  const auto completion = endpoint.Complete(Value::Null());
  ASSERT_FALSE(completion);
  EXPECT_EQ(completion.error(), FutureCompletionError::Closed);
}

TEST(IsolateLifecycleTest, RefusedStopPreservesPendingEventsAndOpenEndpoints) {
  Isolate isolate;
  auto completer = isolate.scheduler().CreateHostCompleter();
  bool called = false;
  completer.future().ObserveResult([&](const FutureResult&) { called = true; });
  const auto endpoint = std::move(completer).Detach();
  {
    const auto host_root_storage = HostRoot::Create(isolate, Value::Null());
    ASSERT_TRUE(host_root_storage);
    ASSERT_FALSE(isolate.TryStop());
    ASSERT_TRUE(endpoint.Complete(Value::Null()));
    ASSERT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
    EXPECT_TRUE(called);
  }
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, StopDisposesDeferredHostDestructionOnTheOwnerThread) {
  Isolate isolate;
  std::thread::id destroyed_on;
  Future future(&isolate.scheduler());
  future.ObserveResult(
      [resource = std::make_shared<test::DestructionThread>(destroyed_on)](const FutureResult&) {});
  std::thread host([future = std::move(future)] {});
  host.join();
  EXPECT_EQ(destroyed_on, std::thread::id{});
  ASSERT_TRUE(isolate.TryStop());
  EXPECT_EQ(destroyed_on, std::this_thread::get_id());
}

TEST(IsolateLifecycleTest, OpaqueNativeHandlesAppearInStopDiagnostics) {
  Isolate isolate;
  VelaAotPersistent* handle = nullptr;
  VelaAotScope* scope = nullptr;
  ASSERT_EQ(vela_aot_v2_scope_create(&isolate, &scope), VELA_AOT_RETURNED);
  VelaAotLocal text{};
  ASSERT_EQ(vela_aot_v2_string_create(scope, "text", 4, &text), VELA_AOT_RETURNED);
  ASSERT_EQ(vela_aot_v2_persist(text, &handle), VELA_AOT_RETURNED);
  vela_aot_v2_scope_release(scope);
  const auto refused = isolate.TryStop();
  ASSERT_FALSE(refused);
  ASSERT_EQ(refused.error().size(), 1U);
  EXPECT_EQ(refused.error().front().kind, ExternalResourceKind::Persistent);
  vela_aot_v2_persistent_release(handle);
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, EmptyNativeScopeBlocksStopAndReleasesItsAllocation) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto baseline = heap.allocated_bytes();
  VelaAotScope* scope = nullptr;
  ASSERT_EQ(vela_aot_v2_scope_create(&isolate, &scope), VELA_AOT_RETURNED);
  EXPECT_GT(heap.allocated_bytes(), baseline);
  const auto refused = isolate.TryStop();
  ASSERT_FALSE(refused);
  ASSERT_EQ(refused.error().size(), 1U);
  EXPECT_EQ(refused.error().front().kind, ExternalResourceKind::NativeHandle);
  vela_aot_v2_scope_release(scope);
  EXPECT_EQ(heap.allocated_bytes(), baseline);
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, TimerHandleCanBeCancelledAfterItsIsolateHasStoppedAndDied) {
  Timer timer;
  auto marker = std::make_shared<int>(0);
  const std::weak_ptr<int> lifetime = marker;
  {
    Isolate isolate;
    timer = isolate.scheduler().Periodic(std::chrono::hours(1), [marker] { ++*marker; });
    marker.reset();
    ASSERT_TRUE(isolate.TryStop());
    EXPECT_TRUE(lifetime.expired());
  }
  std::thread host{[timer] mutable { timer.Cancel(); }};
  host.join();
}

TEST(IsolateLifecycleTest, StopDuringSchedulerCallbackWaitsForTheOuterPumpToReturn) {
  Isolate isolate;
  bool refused = false;
  isolate.scheduler().PostMicrotask([&] { refused = !isolate.TryStop(); });
  ASSERT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  EXPECT_TRUE(refused);
  EXPECT_TRUE(isolate.TryStop());
}

TEST(IsolateLifecycleTest, ConcurrentFinalHostReleaseNeverOutlivesSuccessfulStop) {
  constexpr std::uint32_t kRuns = 64;
  const auto owner = std::this_thread::get_id();
  for (std::uint32_t run = 0; run < kRuns; ++run) {
    auto isolate = std::make_unique<Isolate>();
    std::thread::id destroyed_on;
    Future future(&isolate->scheduler());
    future.ObserveResult([resource = std::make_shared<test::DestructionThread>(destroyed_on)](
                             const FutureResult&) {});
    std::thread host([future = std::move(future)] {});
    if (isolate->TryStop()) {
      isolate.reset();
    }
    host.join();
    if (isolate != nullptr) {
      ASSERT_TRUE(isolate->TryStop());
      isolate.reset();
    }
    EXPECT_EQ(destroyed_on, owner);
  }
}

TEST(IsolateLifecycleTest, TimerCancellationRacingStopReleasesCallbacksOnTheOwner) {
  constexpr std::uint32_t kRuns = 64;
  const auto owner = std::this_thread::get_id();
  for (std::uint32_t run = 0; run < kRuns; ++run) {
    std::thread::id released_on;
    Isolate isolate;
    auto timer = isolate.scheduler().Periodic(
        std::chrono::hours(1),
        [resource = std::make_shared<test::DestructionThread>(released_on)] {});
    std::thread host{[timer] mutable { timer.Cancel(); }};
    const auto stopped = isolate.TryStop();
    host.join();
    ASSERT_TRUE(stopped);
    EXPECT_EQ(released_on, owner);
  }
}

}  // namespace
}  // namespace vela::runtime
