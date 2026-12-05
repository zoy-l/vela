#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <tuple>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_function.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"

namespace vela::compiler {
namespace {

constexpr std::int64_t kAnswer = 42;
constexpr std::uint32_t kGraphChurnRounds = 8;

void FinishReactiveCollection(runtime::NativeContext& context) noexcept {
  context.isolate().heap().Collect();
}

void StartReactiveCollection(runtime::NativeContext& context) noexcept {
  context.isolate().heap().StartCollection();
}

TEST(ReactiveGraphTest, PrivateCacheStatePreservesIndependentEvaluationAndValidationFlags) {
  ComputedState state;
  EXPECT_FALSE(state.has_cache());
  EXPECT_FALSE(state.has_successful_cache());
  state.SetFlag(ComputedState::Flag::Computing);
  state.SetFlag(ComputedState::Flag::Evaluating);
  state.Cache(ExecutionStatus::Returned);
  EXPECT_TRUE(state.has_successful_cache());
  EXPECT_TRUE(state.HasFlag(ComputedState::Flag::Computing));
  EXPECT_TRUE(state.HasFlag(ComputedState::Flag::Evaluating));
  state.ClearFlag(ComputedState::Flag::Evaluating);
  state.Cache(ExecutionStatus::Thrown);
  EXPECT_TRUE(state.has_cache());
  EXPECT_FALSE(state.has_successful_cache());
  EXPECT_EQ(state.status(), ExecutionStatus::Thrown);
  EXPECT_TRUE(state.HasFlag(ComputedState::Flag::Computing));
  EXPECT_FALSE(state.HasFlag(ComputedState::Flag::Evaluating));
  state.ClearCache();
  EXPECT_FALSE(state.has_cache());
  EXPECT_TRUE(state.HasFlag(ComputedState::Flag::Computing));
  state.ClearFlag(ComputedState::Flag::Computing);
  EXPECT_EQ(state.bits(), 0U);
}

TEST(ReactiveGraphTest, ComputedSlotsAfterInheritedAndFlattenedFieldsRetainTheirOwnCaches) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
struct Padding { first: int; second: int; }
class Base { padding: Padding = Padding(first: 1, second: 2); }
class Model extends Base {
  signal input: int = 10;
  computed doubled: int = this.input * 2;
}
const first = Model();
const second = Model();
func main(): int {
  const before = first.doubled + second.doubled;
  Reactive.update(() => { first.input = 11; });
  return before == 40 && second.doubled == 20 ? first.doubled + second.doubled : -1;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto result = test::ExecuteInteger(*program.instance);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, kAnswer);
  isolate.heap().Collect();
}

TEST(ReactiveGraphTest, ExternallyPrimedCacheAllocatesItsSourceOnlyWhenCollected) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
let bodies = 0;
class Model {
  signal value: int = 21;
  computed doubled: int { bodies++; return this.value * 2; }
}
const model = Model();
let subscription: WatchSubscription? = null;
let delivered = 0;
func prime(): int { return model.doubled; }
func main(): int {
  subscription = Reactive.watch(() => model.doubled, (current, previous) => { delivered = current; });
  if (bodies != 1) { return -1; }
  Reactive.update(() => { model.value = 22; });
  return model.doubled == 44 && bodies == 2 ? 42 : -1;
}
func verify(): int { return delivered == 44 ? 42 : -1; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectInteger(*program.instance, kAnswer, "prime");
  EXPECT_EQ(isolate.reactivity().source_owner_count(), 1U);
  test::ExpectInteger(*program.instance, kAnswer, "prime");
  EXPECT_EQ(isolate.reactivity().source_owner_count(), 1U);
  isolate.heap().Collect();
  test::ExpectAnswer(*program.instance);
  std::ignore = isolate.scheduler().PumpOne();
  test::ExpectInteger(*program.instance, kAnswer, "verify");
  EXPECT_EQ(isolate.reactivity().source_owner_count(), 3U);
}

TEST(ReactiveGraphTest, DirectDirtyBranchDropsItsObsoletePendingChainBeforeEvaluatingIt) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
let bodies = 0;
class Node {
  child: Node?;
  signal value: int = 1;
  computed total: int {
    bodies++;
    const child = this.child;
    return this.value + (child == null ? 0 : child.total);
  }
}
class Model {
  const root: Node;
  signal enabled: bool = true;
  computed result = this.enabled ? this.root.total : 42;
}
let subscription: WatchSubscription? = null;
let calls = 0;
func main(): int {
  const leaf = Node(child: null);
  let root = leaf;
  for (let index = 1; index < 512; index++) { root = Node(child: root); }
  const model = Model(root: root);
  subscription = Reactive.watch(() => model.result, (current, previous) => {
    if (current == 42 && previous == 512) { calls++; }
  });
  bodies = 0;
  Reactive.update(() => { leaf.value = 2; model.enabled = false; });
  return 42;
}
func verify(): int { return calls == 1 && bodies == 0 ? 42 : -1; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "verify");
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 2U);
  EXPECT_EQ(graph.edge_count(), 2U);
}

TEST(ReactiveGraphTest, UnchangedDiamondStopsPullValidationAndChangedSiblingsShareOneEvaluation) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
let parityBodies = 0;
let leftBodies = 0;
let rightBodies = 0;
let totalBodies = 0;
class Model {
  signal value: int = 0;
  computed parity: int { parityBodies++; return this.value % 2; }
  computed left: int { leftBodies++; return this.parity + 10; }
  computed right: int { rightBodies++; return this.parity * 2; }
  computed total: int { totalBodies++; return this.left + this.right; }
}
const model = Model();
const subscriptions: WatchSubscription[] = [];
let calls = 0;
func main(): int {
  subscriptions.push(Reactive.watch(() => model.left, (current, previous) => { calls++; }));
  subscriptions.push(Reactive.watch(() => model.total, (current, previous) => { calls++; }));
  Reactive.update(() => { model.value = 2; });
  return 42;
}
func unchanged(): int {
  return parityBodies == 2 && leftBodies == 1 && rightBodies == 1 && totalBodies == 1 && calls == 0 ? 42 : -1;
}
func change(): int {
  Reactive.update(() => { model.value = 3; });
  return model.left == 11 ? 42 : -1;
}
func verify(): int {
  return parityBodies == 3 && leftBodies == 2 && rightBodies == 2 && totalBodies == 2 && calls == 2 ? 42 : -1;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  isolate.reactivity().ResetStatistics();
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(isolate.reactivity().statistics().computed_evaluations, 1U);
  test::ExpectInteger(*program.instance, kAnswer, "unchanged");
  test::ExpectInteger(*program.instance, kAnswer, "change");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "verify");
}

TEST(ReactiveGraphTest, ReorderedAndDuplicateInputsReuseTheSameRecordsAcrossGc) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
class Model {
  signal reverse: bool = false;
  signal a: int = 1;
  signal b: int = 2;
  signal c: int = 3;
  computed total: int {
    return this.reverse ? this.c + this.b + this.a + this.b : this.a + this.b + this.c + this.a + 1;
  }
}
const model = Model();
let subscription: WatchSubscription? = null;
func main(): int {
  subscription = Reactive.watch(() => model.total, (current, previous) => {});
  return model.total == 8 ? 42 : -1;
}
func reorder(): int {
  Reactive.update(() => { model.reverse = !model.reverse; });
  return model.total == 8 ? 42 : -1;
}
func owner(): Model { return model; }
func dispose(): int {
  const current = subscription;
  if (current != null) { current.dispose(); }
  return 42;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  test::ExpectInteger(*program.instance, kAnswer, "reorder");
  const auto owner = test::Execute(*program.instance, "owner");
  ASSERT_TRUE(owner.Succeeded());
  const auto& cell = *runtime::Heap::LoadField(*owner.value.AsObject(), 4).AsObject();
  using runtime::reactive_internal::DependencyHead;
  using runtime::reactive_internal::Read;
  const auto* map = Read(cell, ComputedStorageField::DependencyIndex).AsObject();
  std::array<runtime::ReactiveDependency*, 4> original{};
  auto* record = DependencyHead(cell);
  for (auto& entry : original) {
    ASSERT_NE(record, nullptr);
    entry = record;
    record = record->next;
  }
  EXPECT_EQ(record, nullptr);
  auto& heap = isolate.heap();
  for (std::uint32_t iteration = 0; iteration < kGraphChurnRounds; ++iteration) {
    heap.Collect();
    const auto result = test::Execute(*program.instance, "reorder");
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), kAnswer);
    EXPECT_EQ(Read(cell, ComputedStorageField::DependencyIndex).AsObject(), map);
    record = DependencyHead(cell);
    for (std::size_t index = 0; index < original.size(); ++index) {
      ASSERT_NE(record, nullptr);
      EXPECT_NE(std::ranges::find(original, record), original.end());
      ASSERT_TRUE(record->IsLinked());
      EXPECT_EQ(&runtime::ReactiveSources::Consumer(*record), &cell);
      EXPECT_EQ(record->kind, runtime::ReactiveDependencyKind::Signal);
      EXPECT_TRUE(record->successful);
      record = record->next;
    }
    EXPECT_EQ(record, nullptr);
    EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 5U);
  }
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "dispose");
  heap.Collect();
  for (const auto* entry : original) {
    EXPECT_FALSE(entry->IsLinked());
    EXPECT_EQ(entry->kind, runtime::ReactiveDependencyKind::Signal);
    EXPECT_TRUE(entry->successful);
  }
}

TEST(ReactiveGraphTest, WarmOrderedReadsKeepFirstReadOrderAndFailureInputsAcrossReactivation) {
  runtime::Isolate isolate(1);
  ASSERT_TRUE(
      isolate.RegisterNative(runtime::NativeFunction::Bind<FinishReactiveCollection>("collect")));
  const auto program = test::CompileSource(R"(
external func collect(): void;
let visits = 0;
let bodies = 0;
class Model {
  signal order: int = 0;
  signal a: int = 1;
  signal b: int = 2;
  signal c: int = 3;
  signal d: int = 4;
  computed first: int { visits = visits * 10 + 1; return this.a; }
  computed second: int { visits = visits * 10 + 2; return this.b; }
  computed third: int { visits = visits * 10 + 3; return this.c; }
  computed fourth: int { visits = visits * 10 + 4; return this.d; }
  computed total: int {
    bodies++;
    const first = this.first;
    const order = this.order;
    if (order == 0) { return first + this.second + this.third; }
    collect();
    const third = this.third;
    const again = this.first;
    if (order == 2) {
      const fourth = this.fourth;
      throw Error(message: 'retry ' + fourth.toString());
    }
    return first + third + again + this.second;
  }
}
const model = Model();
let subscription: WatchSubscription? = null;
func main(): int {
  subscription = Reactive.watch(() => model.total, (current, previous) => {});
  return model.total == 6 ? 42 : -1;
}
func warm(): int {
  Reactive.update(() => { model.a++; });
  return model.total == model.a + model.b + model.c ? 42 : -1;
}
func reorder(): int {
  Reactive.update(() => { model.order = 1; model.a = 4; model.b = 5; model.c = 6; });
  visits = 0;
  const value = model.total;
  return value == 19 && visits == 132 ? 42 : -1;
}
func repeat(): int {
  Reactive.update(() => { model.a = 7; model.b = 8; model.c = 9; });
  visits = 0;
  const value = model.total;
  return value == 31 && visits == 132 ? 42 : -1;
}
func fail(): int {
  const current = subscription;
  if (current != null) { current.dispose(); }
  subscription = null;
  Reactive.update(() => { model.order = 2; model.a = 10; model.b = 11;
                         model.c = 12; model.d = 13; });
  const before = bodies;
  try { const unused = model.total; return unused; }
  catch (error: Error) { return error.message == 'retry 13' && bodies == before + 1 ? 42 : -1; }
}
func retry(): int {
  const before = bodies;
  Reactive.update(() => { model.b = 12; });
  try { const unused = model.total; return unused; }
  catch (error: Error) { return error.message == 'retry 13' && bodies == before + 1 ? 42 : -1; }
}
func recover(): int {
  Reactive.update(() => { model.order = 0; model.b = 11; });
  return model.total == 33 ? 42 : -1;
}
func dormantWarm(): int {
  Reactive.update(() => { model.a = 11; });
  return model.total == 34 ? 42 : -1;
}
func reactivate(): int {
  subscription = Reactive.watch(() => model.total, (current, previous) => {});
  return model.total == 34 ? 42 : -1;
}
func afterActivation(): int {
  Reactive.update(() => { model.a = 12; model.b = 13; model.c = 14; });
  visits = 0;
  const value = model.total;
  return value == 39 && visits == 123 ? 42 : -1;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  for (const auto* function : std::array{
           "warm",
           "warm",
           "reorder",
           "repeat",
           "fail",
           "retry",
           "recover",
           "dormantWarm",
           "reactivate",
           "afterActivation",
       }) {
    SCOPED_TRACE(function);
    test::ExpectInteger(*program.instance, kAnswer, function);
    std::ignore = isolate.scheduler().PumpOne();
    isolate.heap().Collect();
  }
}

TEST(ReactiveGraphTest, FailureBeforeOldInputsSettlesTheirVersionsAndRetriesOnTheirNextChange) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
let bodies = 0;
class Model {
  signal failing: bool = false;
  signal value: int = 1;
  computed upstream = this.value * 2;
  computed result: int {
    bodies++;
    if (this.failing) { throw Error(message: 'before old input'); }
    return this.upstream;
  }
}
const model = Model();
let subscription: WatchSubscription? = null;
func main(): int {
  subscription = Reactive.watch(() => model.result, (current, previous) => {});
  Reactive.update(() => { model.failing = true; model.value = 2; });
  return 42;
}
func retry(): int {
  if (bodies != 2) { return -1; }
  Reactive.update(() => { model.value = 3; });
  return 42;
}
func recover(): int {
  if (bodies != 3) { return -1; }
  Reactive.update(() => { model.failing = false; model.value = 21; });
  return model.result;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  std::uint32_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const runtime::Future&, runtime::Value) { ++errors; });
  test::ExpectAnswer(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  isolate.heap().Collect();
  test::ExpectInteger(*program.instance, kAnswer, "retry");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 2U);
  test::ExpectInteger(*program.instance, kAnswer, "recover");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
}

TEST(ReactiveGraphTest, SuccessfulReadMembershipReplacesOldSourcesAcrossFailuresAndGc) {
  runtime::Isolate isolate(1);
  ASSERT_TRUE(
      isolate.RegisterNative(runtime::NativeFunction::Bind<FinishReactiveCollection>("collect")));
  const auto program = test::CompileSource(R"(
external func collect(): void;
class Model {
  signal choice: int = 0;
  signal a: int = 10;
  signal b: int = 20;
  calls: int = 0;
  computed value: int {
    this.calls++;
    const choice = this.choice;
    if (choice == 0) { return this.a; }
    if (choice == 1) { return this.b; }
    return 1 / (choice - 2);
  }
  read(): int {
    try { return this.value; }
    catch (error: Error) { return error.code == 'DivisionByZero' ? -1 : -2; }
  }
}
func scenario(active: bool): int {
  const model = Model();
  const subscription: WatchSubscription? = active
      ? Reactive.watch(() => model.value, (current, previous) => {}) : null;
  if (model.read() != 10 || model.calls != 1) { return -1; }
  Reactive.update(() => { model.a = 11; });
  if (model.read() != 11 || model.calls != 2) { return -2; }
  collect();
  Reactive.update(() => { model.choice = 1; });
  if (model.read() != 20 || model.calls != 3) { return -3; }
  collect();
  Reactive.update(() => { model.choice = 2; });
  if (model.read() != -1 || model.calls != 4) { return -4; }
  collect();
  Reactive.update(() => { model.a = 12; });
  if (model.read() != -1 || model.calls != 4) { return -5; }
  Reactive.update(() => { model.b = 21; });
  if (model.read() != -1 || model.calls != 5) { return -6; }
  Reactive.update(() => { model.choice = 0; });
  if (model.read() != 12 || model.calls != 6) { return -7; }
  collect();
  Reactive.update(() => { model.choice = 2; });
  if (model.read() != -1 || model.calls != 7) { return -8; }
  Reactive.update(() => { model.b = 22; });
  if (model.read() != -1 || model.calls != 7) { return -9; }
  Reactive.update(() => { model.a = 13; });
  if (model.read() != -1 || model.calls != 8) { return -10; }
  if (subscription != null) { subscription.dispose(); }
  return 42;
}
func main(): int {
  const dormant = scenario(false);
  if (dormant != 42) { return dormant; }
  return scenario(true);
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  isolate.heap().Collect();
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
  EXPECT_FALSE(graph.HasPending());
}

TEST(ReactiveGraphTest, CachedOrdinaryFailuresCanFormCyclesWithoutThrowingANewCycleError) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
let subscription: WatchSubscription? = null;
let step: () => int = () => -1;
let cycleErrors = 0;
func main(): int {
  signal stage = 0;
  let invoke: () => int = () => 0;
  computed first: int {
    if (stage == 1) { throw Error(message: 'ordinary failure'); }
    if (stage == 2) {
      try { print(invoke()); }
      catch (error: Error) { if (error.code == 'ReactiveCycle') { cycleErrors++; } }
      throw Error(message: 'retained failure');
    }
    return 1;
  }
  computed second = first;
  invoke = () => second;
  step = () => {
    Reactive.update(() => { stage = 2; });
    try { print(first); } catch (error: Error) {}
    return cycleErrors == 0 ? 42 : -1;
  };
  subscription = Reactive.watch(() => second, (current, previous) => {});
  Reactive.update(() => { stage = 1; });
  return 42;
}
func cycle(): int { return step(); }
func dispose(): int {
  const current = subscription;
  if (current != null) { current.dispose(); }
  return cycleErrors == 0 ? 42 : -1;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  isolate.scheduler().SetUnhandledErrorHandler([](const runtime::Future&, runtime::Value) {});
  test::ExpectAnswer(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "cycle");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "dispose");
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

TEST(ReactiveGraphTest, RecoveredCyclesRetainIndependentRootsAndReleaseSharedUpstreamAtTheEnd) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
class Shared { signal value: int = 1; computed total = this.value + 1; }
const shared = Shared();
let firstRoot: WatchSubscription? = null;
let secondRoot: WatchSubscription? = null;
let change: () => void = () => {};
func main(): int {
  signal cyclic = false;
  let invoke: () => int = () => 0;
  computed first: int {
    try { return cyclic ? invoke() : shared.total; }
    catch (error: Error) { return 0; }
  }
  computed second = first;
  invoke = () => second;
  change = () => { Reactive.update(() => { cyclic = !cyclic; }); };
  firstRoot = Reactive.watch(() => first, (current, previous) => {});
  secondRoot = Reactive.watch(() => second, (current, previous) => {});
  return 42;
}
func toggle(): int { change(); return 42; }
func disposeFirst(): int {
  const current = firstRoot;
  if (current != null) { current.dispose(); }
  return 42;
}
func disposeSecond(): int {
  const current = secondRoot;
  if (current != null) { current.dispose(); }
  return 42;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  for (std::uint32_t iteration = 0; iteration < kGraphChurnRounds; ++iteration) {
    test::ExpectInteger(*program.instance, kAnswer, "toggle");
    EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
    isolate.heap().Collect();
  }
  test::ExpectInteger(*program.instance, kAnswer, "disposeFirst");
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 4U);
  test::ExpectInteger(*program.instance, kAnswer, "disposeSecond");
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

TEST(ReactiveGraphTest, LosingBothObserverPathsReleasesACycleAfterReconciliation) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
let firstRoot: WatchSubscription? = null;
let secondRoot: WatchSubscription? = null;
let toggle: () => void = () => {};
func main(): int {
  signal cyclic = false;
  let readFirst: () => int = () => 0;
  computed second: int {
    if (!cyclic) { return 42; }
    try { return readFirst(); }
    catch (error: Error) { return 42; }
  }
  computed first = second;
  readFirst = () => first;
  firstRoot = Reactive.watch(() => first, (current, previous) => {});
  secondRoot = Reactive.watch(() => second, (current, previous) => {});
  toggle = () => { Reactive.update(() => { cyclic = true; }); };
  return 42;
}
func formCycle(): int { toggle(); return 42; }
func disposeFirst(): int {
  const watch = firstRoot;
  if (watch != null) { watch.dispose(); }
  return 42;
}
func disposeSecond(): int {
  const watch = secondRoot;
  if (watch != null) { watch.dispose(); }
  return 42;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  test::ExpectInteger(*program.instance, kAnswer, "formCycle");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.edge_count(), 5U);
  test::ExpectInteger(*program.instance, kAnswer, "disposeFirst");
  EXPECT_EQ(graph.observer_count(), 3U);
  test::ExpectInteger(*program.instance, kAnswer, "disposeSecond");
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

TEST(ReactiveGraphTest, ActualDirtyGetterCallsRespectStackLimitsAndRecoverAfterCaughtOverflow) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
class Shared { signal value: int = 1; signal recover: bool = false; }
class Node {
  child: Node?;
  const shared: Shared;
  computed total: int {
    if (this.shared.recover) { return 42; }
    const child = this.child;
    return this.shared.value + (child == null ? 0 : child.total);
  }
}
let subscription: WatchSubscription? = null;
func main(): int {
  const shared = Shared();
  let root = Node(child: null, shared: shared);
  if (root.total != 1) { return -1; }
  for (let index = 1; index < 1100; index++) {
    root = Node(child: root, shared: shared);
    if (root.total != index + 1) { return -2; }
  }
  const target = root;
  subscription = Reactive.watch(() => target.total, (current, previous) => {});
  Reactive.update(() => { shared.value = 2; });
  let caught = false;
  try { print(target.total); }
  catch (error: Error) { caught = error.code == 'StackOverflow'; }
  if (!caught) { return -3; }
  Reactive.update(() => { shared.recover = true; });
  return target.total;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 2U);
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 2U);
}

TEST(ReactiveGraphTest, SuccessEpochRetainsOnlyTheLastSuccessAndTheCurrentFailedReadSet) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
let bodies = 0;
class Model {
  signal stage: int = 0;
  signal a: int = 20;
  signal b: int = 22;
  signal c: int = 3;
  signal d: int = 4;
  computed result: int {
    bodies++;
    if (this.stage == 1) { const unused = this.a + this.c; throw Error(message: 'first'); }
    if (this.stage == 2) { const unused = this.b + this.d; throw Error(message: 'second'); }
    return this.a + this.b;
  }
}
const model = Model();
let subscription: WatchSubscription? = null;
func main(): int {
  subscription = Reactive.watch(() => model.result, (current, previous) => {});
  return model.result;
}
func first(): int { Reactive.update(() => { model.stage = 1; }); return 42; }
func second(): int { Reactive.update(() => { model.stage = 2; }); return 42; }
func obsolete(): int { Reactive.update(() => { model.c++; }); return bodies == 3 ? 42 : -1; }
func retained(): int { Reactive.update(() => { model.a++; }); return 42; }
func recover(): int {
  if (bodies != 4) { return -1; }
  Reactive.update(() => { model.stage = 0; model.a = 20; });
  return model.result;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  isolate.scheduler().SetUnhandledErrorHandler([](const runtime::Future&, runtime::Value) {});
  test::ExpectAnswer(*program.instance);
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.edge_count(), 4U);
  for (const auto* entry : {"first", "second"}) {
    test::ExpectInteger(*program.instance, kAnswer, entry);
    EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
    isolate.heap().Collect();
    EXPECT_EQ(graph.edge_count(), 5U);
  }
  test::ExpectInteger(*program.instance, kAnswer, "obsolete");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  test::ExpectInteger(*program.instance, kAnswer, "retained");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "recover");
  EXPECT_EQ(graph.edge_count(), 4U);
}

TEST(ReactiveGraphTest, SignalRoundTripsKeepImmediateVersionsAndSuppressEqualWatchResults) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
let bodies = 0;
let calls = 0;
class Model {
  signal value: int = 0;
  computed result: int { bodies++; return this.value; }
}
const model = Model();
let subscription: WatchSubscription? = null;
func main(): int {
  subscription = Reactive.watch(() => model.result, (current, previous) => { calls++; });
  let valid = true;
  Reactive.update(() => { model.value = 1; valid = model.value == 1; model.value = 0; });
  return valid ? 42 : -1;
}
func verify(): int { return bodies == 2 && calls == 0 ? 42 : -1; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "verify");
}

TEST(ReactiveGraphTest, UnwatchingRetainsTheValidDormantCacheWithoutKeepingAnyReverseEdges) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
let bodies = 0;
class Model {
  signal value: int = 21;
  computed result: int { bodies++; return this.value * 2; }
}
const model = Model();
func main(): int {
  const subscription = Reactive.watch(() => model.result, (current, previous) => {});
  subscription.dispose();
  return model.result == 42 && model.result == 42 && bodies == 1 ? 42 : -1;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 0U);
}

TEST(ReactiveGraphTest,
     GcDuringObserverPreparationDrainsDeferredUnwatchingBeforeActivationReturns) {
  runtime::Isolate isolate;
  ASSERT_TRUE(isolate.RegisterNative(
      runtime::NativeFunction::Bind<FinishReactiveCollection>("finishCollection")));
  ASSERT_TRUE(isolate.RegisterNative(
      runtime::NativeFunction::Bind<StartReactiveCollection>("startCollection")));
  const auto program = test::CompileSource(R"(
external func finishCollection(): void;
external func startCollection(): void;
class Model { signal value: int = 1; computed total = this.value * 2; }
const retained = Model();
let old: WatchSubscription? = null;
let current: WatchSubscription? = null;
func main(): int {
  old = Reactive.watch(() => retained.total, (value, previous) => {});
  const models: Model[] = [];
  for (let index = 0; index < 128; index++) { models.push(Model()); }
  current = Reactive.watch(() => {
    let sum = 0;
    for (const model in models) { sum += model.total; }
    finishCollection();
    old = null;
    startCollection();
    return sum;
  }, (value, previous) => {});
  return 42;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 129U);
  EXPECT_EQ(graph.edge_count(), 256U);
}

TEST(ReactiveGraphTest, DormantDependencyRecordsReactivateAcrossGcWithoutReevaluatingValidCaches) {
  runtime::Isolate isolate(1);
  ASSERT_TRUE(
      isolate.RegisterNative(runtime::NativeFunction::Bind<FinishReactiveCollection>("collect")));
  const auto program = test::CompileSource(R"(
external func collect(): void;
let bodies = 0;
class Model {
  signal value: int = 21;
  computed result: int { bodies++; return this.value * 2; }
}
const model = Model();
func main(): int {
  for (let index = 0; index < 8; index++) {
    const subscription = Reactive.watch(() => model.result, (current, previous) => {});
    collect();
    Reactive.update(() => { model.value++; });
    if (model.result != model.value * 2) { return -1; }
    subscription.dispose();
    collect();
  }
  return bodies == 9 && model.result == 58 ? 42 : -1;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  isolate.heap().Collect();
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

}  // namespace
}  // namespace vela::compiler
