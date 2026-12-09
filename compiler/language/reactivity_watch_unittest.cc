#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/value/value.h"

namespace vela::compiler {
namespace {

constexpr std::int64_t kAnswer = 42;
constexpr std::uint64_t kWatchFaultCases = 96;
constexpr std::uint64_t kPreparationFaultCases = 32;

TEST(ReactiveWatchTest, OmittedCallbackInputsSelectTheScalarOverloadAndCaptureTheReader) {
  runtime::Isolate isolate(1);
  const auto compiled = test::CompileSource(R"(
class Model { signal value: int = 0; }
let calls = 0;
let retained: WatchSubscription? = null;
func main(): int {
  const model = Model();
  retained = Reactive.watch(model.value) { calls += 42; };
  Reactive.update { model.value = 1; };
  return 42;
}
func verify(): int { return calls; }
)",
                                            isolate);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  test::ExpectAnswer(*compiled.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*compiled.instance, kAnswer, "verify");
}

TEST(ReactiveWatchTest, RegistrationEstablishesBaselineAndDeliveryWaitsForTheCheckpoint) {
  bool woke_host = false;
  bool woke_on_registration = false;
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; }
let subscription: WatchSubscription? = null;
let delivered = 0;
let previous = -1;
func main(): int {
  const model = Model();
  subscription = Reactive.watch(model.value, (current, before) => {
    delivered = current;
    previous = before;
  });
  Reactive.update(() => { model.value = 40; model.value = 42; });
  return delivered == 0 && previous == -1 ? 42 : -1;
}
func verify(): int { return delivered == 42 && previous == 0 ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  auto& scheduler = isolate.scheduler();
  scheduler.SetWakeupCallback([&] noexcept { woke_host = true; });
  EXPECT_FALSE(woke_host);
  test::ExpectAnswer(*instance.instance);
  EXPECT_TRUE(woke_host);
  auto& context = isolate.reactivity();
  const auto* graph = context.graph();
  ASSERT_NE(graph, nullptr);
  EXPECT_EQ(graph->observer_count(), 1U);
  {
    const auto update = runtime::ReactiveUpdateScope::Enter(context);
    ASSERT_TRUE(update);
    ASSERT_FALSE(graph->HasPending());
    EXPECT_EQ(scheduler.PumpOne(runtime::FuturePumpMode::ReadyWork), runtime::FuturePumpStep::Idle);
    scheduler.SetWakeupCallback([&] noexcept { woke_on_registration = true; });
    EXPECT_TRUE(woke_on_registration);
  }
  EXPECT_EQ(scheduler.PumpOne(runtime::FuturePumpMode::ReadyWork),
            runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
  EXPECT_EQ(scheduler.PumpOne(runtime::FuturePumpMode::ReadyWork), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveWatchTest, DeliversPreviousAndCurrentComputedEnumMembers) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
enum Action { close, confirm }
signal source = Action.confirm;
computed action: Action = source;
let subscription: WatchSubscription? = null;
let notified = false;
func main(): int {
  subscription = Reactive.watch(action, (current, previous) => {
    notified = current == Action.close && previous == Action.confirm;
  });
  Reactive.update(() => { source = Action.close; });
  return action == Action.close ? 42 : -1;
}
func verify(): int { return notified ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
}

TEST(ReactiveWatchTest, PreparesEveryCandidateBeforeCallbacksAndKeepsNextWaveInvalidations) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; signal extra: int = 0; }
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
let reads = 0;
let calls = 0;
let valid = true;
func main(): int {
  const model = Model();
  first = Reactive.watch((() => { reads++; return model.value; })(), (current, previous) => {
    calls++;
    if (current == 1) {
      valid = valid && reads == 4 && previous == 0;
      Reactive.update(() => { model.value = 2; });
    }
    print(model.extra);
  });
  second = Reactive.watch((() => { reads++; return model.value; })(), (current, previous) => {
    calls++;
    if (current == 1) { valid = valid && previous == 0 && model.value == 2; }
    if (current == 2) { valid = valid && reads == 6 && previous == 1; }
  });
  Reactive.update(() => { model.value = 1; });
  return reads == 2 && calls == 0 ? 42 : -1;
}
func verify(): int { return valid && reads == 6 && calls == 4 ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
}

TEST(ReactiveWatchTest, DisposalImmediatelyCascadesDormancyAndCancelsPendingDelivery) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; computed doubled: int = this.value * 2; }
let subscription: WatchSubscription? = null;
let retained: Model? = null;
let calls = 0;
func main(): int {
  const model = Model();
  retained = model;
  subscription = Reactive.watch(model.doubled, (current, previous) => { calls++; });
  Reactive.update(() => { model.value = 21; });
  return 42;
}
func dispose(): int {
  const current = subscription;
  if (current != null) { current.dispose(); current.dispose(); }
  return calls == 0 ? 42 : -1;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 2U);
  EXPECT_EQ(graph.edge_count(), 2U);
  test::ExpectInteger(*instance.instance, kAnswer, "dispose");
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  isolate.heap().Collect();
  EXPECT_EQ(graph.observer_count(), 0U);
}

TEST(ReactiveWatchTest, UnreachableSubscriptionsDoNotStayAliveThroughLongLivedSources) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; computed doubled: int = this.value * 2; }
let retained: Model? = null;
func main(): int {
  const model = Model();
  retained = model;
  const discarded = Reactive.watch(model.doubled, (current, previous) => {});
  return 42;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 2U);
  isolate.heap().Collect();
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

TEST(ReactiveWatchTest, InitialFailuresAndRegistrationDuringCollectionDoNotCreateActiveRoots) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
func main(): int {
  let caught = 0;
  try {
    const failed = Reactive.watch<int>((() => { throw Error(message: 'initial failure'); })(),
                                      (current, previous) => {});
  } catch (error: Error) { caught++; }
  signal value = 42;
  computed invalid: WatchSubscription = Reactive.watch(value, (current, previous) => {});
  try { print(invalid); } catch (error: Error) {
    if (error.code == 'ReactiveReadOnly') { caught++; }
  }
  return caught == 2 ? value : -1;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 0U);
}

TEST(ReactiveWatchTest, ReadAndCallbackFailuresKeepBaselinesAndReportOnceWithoutBlockingPeers) {
  runtime::Isolate isolate;
  std::size_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const runtime::Future&, runtime::Value) { ++errors; });
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 1; signal failing: bool = false; }
let model: Model? = null;
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
let firstCalls = 0;
let secondCalls = 0;
let baseline = 0;
func main(): int {
  const current = Model();
  model = current;
  first = Reactive.watch((() => {
    const value = current.value;
    if (current.failing) { throw Error(message: 'read failure'); }
    return value;
  })(), (value, previous) => {
    firstCalls++;
    baseline = previous;
    throw Error(message: 'callback failure');
  });
  second = Reactive.watch(current.value, (value, previous) => { secondCalls++; });
  Reactive.update(() => { current.failing = true; current.value = 2; });
  return 42;
}
func recover(): int {
  const current = model;
  if (current == null) { return -1; }
  const target: Model = current;
  Reactive.update(() => { target.failing = false; });
  return firstCalls == 0 && secondCalls == 1 ? 42 : -2;
}
func verify(): int { return firstCalls == 1 && secondCalls == 1 && baseline == 1 ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 1U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  EXPECT_EQ(errors, 1U);
  test::ExpectInteger(*instance.instance, kAnswer, "recover");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 2U);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveWatchTest, PreparedFailureVersionsDoNotConsumeErrorsPublishedByEarlierCallbacks) {
  runtime::Isolate isolate{1};
  std::size_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler([&](const auto&, auto) { ++errors; });
  const auto instance = test::CompileSource(R"(
class Model {
  signal tick: int = 0;
  signal failing: bool = false;
  computed value: int {
    if (this.failing) { throw Error(message: 'failure generation'); }
    return 0;
  }
}
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
func main(): int {
  const model = Model();
  first = Reactive.watch(model.tick, (current, previous) => {
    Reactive.update(() => { model.failing = false; });
    if (model.value != 0) { throw Error(message: 'recovery'); }
    Reactive.update(() => { model.failing = true; });
    try {
      if (model.value != 0) { throw Error(message: 'unexpected value'); }
    } catch (error: Error) {}
  });
  second = Reactive.watch(model.value, (current, previous) => {});
  Reactive.update(() => { model.tick = 1; model.failing = true; });
  return 42;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 2U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  EXPECT_EQ(errors, 2U);
}

TEST(ReactiveWatchTest, DisposalDuringReadAndCallbackCannotInvalidateTheDeliveryCursor) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; }
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
let calls = 0;
func main(): int {
  const model = Model();
  first = Reactive.watch((() => {
    const value = model.value;
    if (value == 1) {
      const current = first;
      if (current != null) { current.dispose(); }
    }
    return value;
  })(), (value, previous) => { calls += 100; });
  second = Reactive.watch(model.value, (value, previous) => {
    calls++;
    const current = second;
    if (current != null) { current.dispose(); }
  });
  Reactive.update(() => { model.value = 1; });
  return 42;
}
func verify(): int { return calls == 1 ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 0U);
}

TEST(ReactiveWatchTest, DisposedReaderFailuresDoNotBecomeTheNextCallbacksException) {
  runtime::Isolate isolate{1};
  std::size_t errors = 0;
  auto reported = ExecutionStatus::Returned;
  isolate.scheduler().SetUnhandledErrorHandler([&](const runtime::Future& failure, auto) {
    ++errors;
    reported = failure.result().diagnostic.status;
  });
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; }
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
let third: WatchSubscription? = null;
let calls = 0;
func main(): int {
  const model = Model();
  first = Reactive.watch((() => {
    const value = model.value;
    if (value == 1) {
      const active = first;
      if (active != null) { active.dispose(); }
      throw Error(message: 'discarded reader');
    }
    return value;
  })(), (current, previous) => { calls += 100; });
  second = Reactive.watch(model.value, (current, previous) => {
    const values: int[] = [];
    calls += values[current];
  });
  third = Reactive.watch(model.value, (current, previous) => { calls++; });
  Reactive.update(() => { model.value = 1; });
  return 42;
}
func verify(): int { return calls == 1 ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 1U);
  EXPECT_EQ(reported, ExecutionStatus::IndexOutOfBounds);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveWatchTest, OneWaveKeepsIndependentClosedProgramsInTheirCapturedInstances) {
  runtime::Isolate isolate{1};
  const auto first = test::CompileSource(R"(
class Model { signal value: int = 0; }
let subscription: WatchSubscription? = null;
let calls = 0;
func main(): int {
  const model = Model();
  subscription = Reactive.watch(model.value, (current, previous) => { calls += current; });
  Reactive.update(() => { model.value = 1; });
  return 42;
}
func verify(): int { return calls == 1 ? 42 : -1; }
)",
                                         isolate);
  const auto second = test::CompileSource(R"(
class Other { signal value: int = 0; }
let subscription: WatchSubscription? = null;
let calls = 0;
func main(): int {
  const model = Other();
  subscription = Reactive.watch(model.value, (current, previous) => { calls += current * 2; });
  Reactive.update(() => { model.value = 1; });
  return 42;
}
func verify(): int { return calls == 2 ? 42 : -1; }
)",
                                          isolate);
  ASSERT_TRUE(first.Succeeded()) << frontend::DiagnosticsText(first.diagnostics);
  ASSERT_TRUE(second.Succeeded()) << frontend::DiagnosticsText(second.diagnostics);
  EXPECT_FALSE(first.instance->image().IsReloadable());
  EXPECT_FALSE(second.instance->image().IsReloadable());
  EXPECT_NE(&first.instance->code_identity(), &second.instance->code_identity());
  test::ExpectAnswer(*first.instance);
  test::ExpectAnswer(*second.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*first.instance, kAnswer, "verify");
  test::ExpectInteger(*second.instance, kAnswer, "verify");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveWatchTest, DisposingAnExecutingCallbackKeepsItsComputationRootedAcrossGc) {
  runtime::Isolate isolate{1};
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; }
class Payload { value: int; next: Payload? = null; }
let subscription: WatchSubscription? = null;
let retained: Payload? = null;
let delivered = 0;
func main(): int {
  const model = Model();
  subscription = Reactive.watch(model.value, (current, previous) => {
    const active = subscription;
    if (active != null) { active.dispose(); }
    for (let index = 0; index < 128; index++) {
      retained = Payload(value: index, next: retained);
    }
    delivered = current + previous + 41;
  });
  Reactive.update(() => { model.value = 1; });
  return 42;
}
func verify(): int { return delivered; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 0U);
}

TEST(ReactiveWatchTest, ActivationRollsBackEveryFallibleAllocationBeforePublishingASubscription) {
  constexpr std::string_view kSource = R"(
class Model { signal value: int = 1; computed doubled: int = this.value * 2; }
let model: Model? = null;
let subscription: WatchSubscription? = null;
func main(): int { model = Model(); return 42; }
func subscribe(): int {
  const current = model;
  if (current == null) { return -1; }
  const target: Model = current;
  subscription = Reactive.watch(target.doubled, (value, previous) => {});
  return 42;
}
func dispose(): int { const current = subscription; if (current != null) { current.dispose(); } return 42; }
func mutate(): int {
  const current = model;
  if (current == null) { return -1; }
  const target: Model = current;
  Reactive.update(() => { target.value = 2; });
  return 42;
}
)";
  bool completed = false;
  for (std::uint64_t limit = 0; limit < kWatchFaultCases; ++limit) {
    SCOPED_TRACE(limit);
    runtime::Isolate isolate;
    const auto instance = test::CompileSource(kSource, isolate);
    ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
    test::ExpectAnswer(*instance.instance);
    auto& heap = isolate.heap();
    heap.ResetAllocationStatistics();
    heap.SetAllocationCountLimit(limit);
    const auto subscribed = test::Execute(*instance.instance, "subscribe");
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    if (subscribed.Succeeded()) {
      EXPECT_EQ(subscribed.value.AsInteger(), 42);
      test::ExpectInteger(*instance.instance, kAnswer, "dispose");
      completed = true;
    } else {
      EXPECT_EQ(subscribed.status, ExecutionStatus::OutOfMemory) << subscribed.message;
      test::ExpectInteger(*instance.instance, kAnswer, "mutate");
    }
    heap.Collect();
    if (const auto* graph = isolate.reactivity().graph()) {
      EXPECT_EQ(graph->observer_count(), 0U);
      EXPECT_EQ(graph->edge_count(), 0U);
    }
    if (completed) {
      break;
    }
  }
  EXPECT_TRUE(completed);
}

TEST(ReactiveWatchTest, ClosingOneRunDisposesItsSubscriptionsAndPreservesOtherPendingRoots) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 0; }
const model = Model();
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
let firstCalls = 0;
let secondCalls = 0;
func main(): int {
  first = Reactive.watch(model.value, (current, previous) => { firstCalls++; });
  return 42;
}
func owned(): int {
  second = Reactive.watch(model.value, (current, previous) => { secondCalls++; });
  Reactive.update(() => { model.value = 1; });
  return 42;
}
func verify(): int { return firstCalls == 1 && secondCalls == 0 ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  {
    runtime::FutureRunScope run(isolate.scheduler());
    test::ExpectInteger(*instance.instance, kAnswer, "owned");
    EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 2U);
    run.Close();
    EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 1U);
  }
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
}

TEST(ReactiveWatchTest, FailedPreparationRetainsThePendingBaselineAndRetriesAfterMemoryRecovery) {
  constexpr std::string_view kSource = R"(
class Model {
  signal chooseFirst: bool = true;
  signal first: int = 1;
  signal second: int = 2;
  computed selected: int = this.chooseFirst ? this.first : this.second;
}
let subscription: WatchSubscription? = null;
let calls = 0;
let valid = true;
func main(): int {
  const model = Model();
  subscription = Reactive.watch(model.selected, (current, previous) => {
    calls++;
    valid = valid && current == 2 && previous == 1;
  });
  Reactive.update(() => { model.chooseFirst = false; });
  return 42;
}
func verify(): int { return valid && calls == 1 ? 42 : -1; }
)";
  bool completed = false;
  for (std::uint64_t limit = 0; limit < kPreparationFaultCases; ++limit) {
    SCOPED_TRACE(limit);
    runtime::Isolate isolate;
    std::size_t errors = 0;
    isolate.scheduler().SetUnhandledErrorHandler(
        [&](const runtime::Future&, runtime::Value) { ++errors; });
    const auto instance = test::CompileSource(kSource, isolate);
    ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
    test::ExpectAnswer(*instance.instance);
    auto& heap = isolate.heap();
    heap.ResetAllocationStatistics();
    heap.SetAllocationCountLimit(limit);
    EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    if (errors != 0) {
      EXPECT_EQ(errors, 1U);
      EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
    } else {
      completed = true;
    }
    test::ExpectInteger(*instance.instance, kAnswer, "verify");
    EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 2U);
    EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 3U);
    if (completed) {
      break;
    }
  }
  EXPECT_TRUE(completed);
}

TEST(ReactiveWatchTest, FailedDependencyCyclesDeactivateImmediatelyAfterTheLastRootIsDisposed) {
  runtime::Isolate isolate(1);
  std::size_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const runtime::Future&, runtime::Value) { ++errors; });
  const auto instance = test::CompileSource(R"(
let subscription: WatchSubscription? = null;
func main(): int {
  signal failing = false;
  let invoke: () => int = () => 0;
  computed first: int = failing ? invoke() : 1;
  computed second: int = first;
  invoke = () => second;
  subscription = Reactive.watch(second, (current, previous) => {});
  Reactive.update(() => { failing = true; });
  return 42;
}
func dispose(): int {
  const current = subscription;
  if (current != null) { current.dispose(); }
  return 42;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 1U);
  auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 3U);
  EXPECT_EQ(graph.edge_count(), 4U);
  test::ExpectInteger(*instance.instance, kAnswer, "dispose");
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.reactivity().source_owner_count(), 0U);
}

TEST(ReactiveWatchTest, DeepActivationInvalidationAndDisposalStayIterativeAcrossGc) {
  runtime::Isolate isolate(1);
  const auto instance = test::CompileSource(R"(
class Counter { value: int = 0; }
class Node {
  child: Node?;
  counter: Counter;
  signal value: int = 1;
  computed total: int {
    this.counter.value++;
    const child = this.child;
    return this.value + (child == null ? 0 : child.total);
  }
}
let subscription: WatchSubscription? = null;
let retained: Node? = null;
let calls = 0;
let valid = true;
func main(): int {
  const counter = Counter();
  const leaf = Node(child: null, counter: counter);
  let root = leaf;
  if (root.total != 1) { return -1; }
  for (let index = 1; index < 512; index++) {
    root = Node(child: root, counter: counter);
    if (root.total != index + 1) { return -2; }
  }
  const target = root;
  retained = target;
  subscription = Reactive.watch(target.total, (current, previous) => {
    calls++;
    valid = valid && current == 513 && previous == 512 && counter.value == 1024;
  });
  Reactive.update(() => { leaf.value = 2; });
  return 42;
}
func verify(): int { return valid && calls == 1 ? 42 : -1; }
func dispose(): int {
  const current = subscription;
  if (current != null) { current.dispose(); }
  return 42;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 513U);
  EXPECT_EQ(graph.edge_count(), 1024U);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
  test::ExpectInteger(*instance.instance, kAnswer, "dispose");
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

TEST(ReactiveWatchTest, ActiveCachesIgnoreWritesOutsideTheirDependencyGraph) {
  constexpr std::int64_t kReadCount = 100;
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
class Model {
  signal value: int = 42;
  signal unrelated: int = 0;
  computed first = this.value;
  computed second = this.first;
}
const model = Model();
let subscription: WatchSubscription? = null;
func main(): int {
  subscription = Reactive.watch(model.second, (current, previous) => {});
  return model.second;
}
func readAfterUnrelatedWrites(): int {
  let sum = 0;
  Reactive.update(() => {
    for (let index = 0; index < 100; index++) {
      model.unrelated++;
      sum += model.second;
    }
  });
  return sum;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  auto& context = isolate.reactivity();
  context.ResetStatistics();
  test::ExpectInteger(*instance.instance, kAnswer * kReadCount, "readAfterUnrelatedWrites");
  const auto statistics = context.statistics();
  EXPECT_EQ(statistics.computed_evaluations, 0U);
  EXPECT_EQ(statistics.dependency_checks, 0U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveWatchTest, ReadingInsideABatchAllowsAnotherInvalidationBeforeDelivery) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
let subscription: WatchSubscription? = null;
let calls = 0;
let valid = true;
func main(): int {
  signal value = 1;
  computed doubled = value * 2;
  computed result = doubled + 1;
  subscription = Reactive.watch(result, (current, previous) => {
    calls++;
    valid = valid && current == 43 && previous == 3;
  });
  Reactive.update(() => {
    value = 20;
    valid = valid && result == 41;
    value = 21;
  });
  return valid && calls == 0 ? 42 : -1;
}
func verify(): int { return valid && calls == 1 ? 42 : -1; }
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
}

TEST(ReactiveWatchTest, DisposingOneRootPreservesSharedComputationsForTheOtherRoot) {
  runtime::Isolate isolate(1);
  const auto instance = test::CompileSource(R"(
class Model { signal value: int = 1; computed doubled = this.value * 2; }
const model = Model();
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
let calls = 0;
func main(): int {
  first = Reactive.watch(model.doubled, (current, previous) => { calls += 100; });
  second = Reactive.watch(model.doubled, (current, previous) => { calls++; });
  const disposable = first;
  if (disposable != null) { disposable.dispose(); }
  Reactive.update(() => { model.value = 21; });
  return 42;
}
func verify(): int { return calls == 1 && model.doubled == 42 ? 42 : -1; }
func dispose(): int {
  const disposable = second;
  if (disposable != null) { disposable.dispose(); }
  return 42;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 2U);
  EXPECT_EQ(graph.edge_count(), 2U);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*instance.instance, kAnswer, "verify");
  test::ExpectInteger(*instance.instance, kAnswer, "dispose");
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

TEST(ReactiveWatchTest, CaughtCyclesAreCollectedEvenWhenTheirCachesContainSuccessfulValues) {
  runtime::Isolate isolate(1);
  const auto instance = test::CompileSource(R"(
let subscription: WatchSubscription? = null;
func main(): int {
  signal cyclic = false;
  let invoke: () => int = () => 0;
  computed first: int {
    try { return cyclic ? invoke() : 1; }
    catch (error: Error) { return 0; }
  }
  computed second = first;
  invoke = () => second;
  subscription = Reactive.watch(second, (current, previous) => {});
  Reactive.update(() => { cyclic = true; });
  return 42;
}
func dispose(): int {
  const disposable = subscription;
  if (disposable != null) { disposable.dispose(); }
  return 42;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded()) << frontend::DiagnosticsText(instance.diagnostics);
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 3U);
  EXPECT_EQ(graph.edge_count(), 4U);
  test::ExpectInteger(*instance.instance, kAnswer, "dispose");
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.reactivity().source_owner_count(), 0U);
}

}  // namespace
}  // namespace vela::compiler
