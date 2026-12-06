#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string_view>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"

namespace vela::compiler {
namespace {

constexpr std::int64_t kAnswer = 42;

class ReactiveListWatchTest : public testing::TestWithParam<NativeCodeTier> {
 protected:
  static test::InstanceResult Compile(std::string_view source, runtime::Isolate& isolate) {
    const frontend::SourceInput input{.path = "main.vela", .text = source};
    return test::CompileModules(
        std::span(&input, 1), input.path, isolate,
        {.diagnostics = {}, .compilation = {.tier = GetParam()}, .reflection = {}, .imports = {}});
  }
};

TEST_P(ReactiveListWatchTest, DeliversInitialAndOrderedHistoricalPayloadsAtTheCheckpoint) {
  runtime::Isolate isolate(1);
  const auto program = Compile(R"(
signal rows = [1, 2];
let watcher: WatchSubscription? = null;
const delivered: ListBatch<int>[] = [];
func remember(batch: ListBatch<int>, unused: int = 0): void { delivered.push(batch); }
func main(): int {
  watcher = Reactive.watch(onChanged: remember, read: rows);
  return delivered.length == 0 ? 42 : -1;
}
func initial(): int {
  const batch = delivered[0];
  const operation = batch.operation(0);
  return delivered.length == 1 && batch.isInitial && batch.startLength == 0 &&
      batch.endLength == 2 && batch.startVersion == batch.endVersion &&
      batch.operationCount == 1 && operation.kind == ListOperationKind.replaceAll &&
      operation.length == 2 && operation.get(0) == 1 && operation.get(1) == 2 ? 42 : -1;
}
func mutate(): int {
  Reactive.update(() => { rows[0] = 7; rows.push(9); });
  Reactive.update(() => { rows.pop(); });
  Reactive.update(() => { rows.reverse(); });
  return delivered.length == 1 ? 42 : -1;
}
func verify(): int {
  if (delivered.length != 4) { return -1; }
  const first = delivered[1];
  const removed = delivered[2].operation(0);
  const replaced = delivered[3].operation(0);
  return !first.isInitial && first.startLength == 2 && first.endLength == 3 &&
      first.endVersion == delivered[2].startVersion &&
      delivered[2].endVersion == delivered[3].startVersion &&
      first.operationCount == 2 && first.operation(0).index == 0 &&
      first.operation(0).removed == 1 && first.operation(0).get(0) == 7 &&
      first.operation(1).get(0) == 9 && removed.index == 2 && removed.removed == 1 &&
      removed.length == 0 && replaced.kind == ListOperationKind.replaceAll &&
      replaced.get(0) == 2 && replaced.get(1) == 7 &&
      delivered[0].operation(0).get(0) == 1 ? 42 : -2;
}
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  auto& instance = *program.instance;
  test::ExpectAnswer(instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "initial");
  test::ExpectInteger(instance, kAnswer, "mutate");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  isolate.heap().Collect();
  test::ExpectInteger(instance, kAnswer, "verify");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST_P(ReactiveListWatchTest, PreparesPeerBatchesBeforeCallbacksAndDeliversWritesInTheNextWave) {
  runtime::Isolate isolate(1);
  const auto program = Compile(R"(
class Model {
  signal rows = [1];
  computed selected: Reactive.list<int> = this.rows;
}
const model = Model();
let first: WatchSubscription? = null;
let second: WatchSubscription? = null;
let firstCalls = 0;
let secondCalls = 0;
let valid = true;
func main(): int {
  const read: Reactive.read<Reactive.list<int>> = model.selected;
  first = Reactive.watch(read, batch => {
    firstCalls++;
    if (batch.isInitial) {
      valid = valid && batch.endLength == 1;
      Reactive.update(() => { model.rows.push(2); });
    } else {
      valid = valid && batch.startLength == 1 && batch.endLength == 2;
    }
  });
  second = Reactive.watch(read, batch => {
    secondCalls++;
    valid = valid && firstCalls == secondCalls;
    if (batch.isInitial) {
      valid = valid && batch.endLength == 1 && batch.operation(0).get(0) == 1 &&
          model.rows.length == 2;
    } else {
      valid = valid && batch.operation(0).get(0) == 2;
    }
  });
  return 42;
}
func verify(): int { return valid && firstCalls == 2 && secondCalls == 2 ? 42 : -1; }
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "verify");
}

TEST_P(ReactiveListWatchTest, ResolvesValueAndBatchOverloadsInTheSameProgram) {
  runtime::Isolate isolate(1);
  const auto program = Compile(R"(
signal rows = [20];
signal count = 0;
let listWatch: WatchSubscription? = null;
let referenceWatch: WatchSubscription? = null;
let valueWatch: WatchSubscription? = null;
let initialBatches = 0;
let edits = 0;
let replacements = 0;
let value = 0;
func main(): int {
  const batches: (Reactive.read<Reactive.list<int>>, (ListBatch<int>) => void) => WatchSubscription =
      Reactive.watch<int>;
  const values: (Reactive.read<int>, (int, int) => void) => WatchSubscription = Reactive.watch<int>;
  listWatch = batches(rows, batch => {
    if (batch.isInitial) { initialBatches++; }
    else { edits += batch.operation(0).get(0); }
  });
  referenceWatch = Reactive.watch(rows, (current, previous) => {
    if (previous.length == 2 && previous[0] == 20 && current[0] == 21) { replacements++; }
  });
  valueWatch = values(count, (current, previous) => { value = current + previous; });
  return 42;
}
func edit(): int {
  Reactive.update(() => { rows.push(22); count = 20; });
  return initialBatches == 1 && edits == 0 && replacements == 0 && value == 0 ? 42 : -1;
}
func replace(): int {
  Reactive.update(() => { rows = [21]; });
  return initialBatches == 1 && edits == 22 && replacements == 0 && value == 20 ? 42 : -1;
}
func verify(): int {
  return initialBatches == 2 && edits == 22 && replacements == 1 && value == 20 ? 42 : -1;
}
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  auto& instance = *program.instance;
  test::ExpectAnswer(instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "edit");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "replace");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "verify");
}

TEST_P(ReactiveListWatchTest, GenericFunctionValuesRebindAndScopeDisposalCancelsDelivery) {
  runtime::Isolate isolate(1);
  const auto program = Compile(R"(
class Model { signal rows = [1]; }
const model = Model();
const oldRows = model.rows;
const replacement: Reactive.list<int> = [20];
let owner: Reactive.scope<void>? = null;
const batches: ListBatch<int>[] = [];
func observe<T>(read: Reactive.read<Reactive.list<T>>, callback: (ListBatch<T>) => void): WatchSubscription {
  const watch: (Reactive.read<Reactive.list<T>>, (ListBatch<T>) => void) => WatchSubscription =
      Reactive.watch<T>;
  return watch(read, callback);
}
func main(): int {
  owner = Reactive.scope(() => { observe(model.rows, batch => { batches.push(batch); }); });
  return 42;
}
func rebind(): int {
  Reactive.update(() => { oldRows.push(2); model.rows = replacement; replacement.push(22); });
  return 42;
}
func verify(): int {
  const batch = batches[1];
  return batches.length == 2 && batch.isInitial && batch.endLength == 2 &&
      batch.operation(0).get(0) == 20 && batch.operation(0).get(1) == 22 ? 42 : -1;
}
func dispose(): int {
  Reactive.update(() => { oldRows.push(3); replacement.push(30); });
  owner?.dispose();
  owner?.dispose();
  return 42;
}
func disposed(): int { return batches.length == 2 ? 42 : -1; }
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  auto& instance = *program.instance;
  test::ExpectAnswer(instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "rebind");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "verify");
  test::ExpectInteger(instance, kAnswer, "dispose");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  test::ExpectInteger(instance, kAnswer, "disposed");
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
}

TEST_P(ReactiveListWatchTest, RetainedStructPayloadsKeepValueSemanticsAfterAcknowledgementAndGc) {
  runtime::Isolate isolate(1);
  const auto program = Compile(R"(
struct Row { value: int; }
signal rows = [Row(value: 1)];
let watcher: WatchSubscription? = null;
const batches: ListBatch<Row>[] = [];
func main(): int {
  watcher = Reactive.watch(rows, batch => { batches.push(batch); });
  return 42;
}
func mutate(): int { Reactive.update(() => { rows[0].value = 9; }); return 42; }
func verify(): int {
  let copy = batches[0].operation(0).get(0);
  copy.value = 77;
  return batches.length == 2 && batches[0].operation(0).get(0).value == 1 &&
      batches[1].operation(0).get(0).value == 9 && rows[0].value == 9 ? 42 : -1;
}
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  auto& instance = *program.instance;
  test::ExpectAnswer(instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "mutate");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  isolate.heap().Collect();
  test::ExpectInteger(instance, kAnswer, "verify");
}

TEST_P(ReactiveListWatchTest, UnreachableListAndSubscriptionCyclesAreCollected) {
  runtime::Isolate isolate;
  const auto program = Compile(R"(
class Node {
  rows: Reactive.list<Node> = [];
  watcher: WatchSubscription? = null;
}
func main(): int {
  const node = Node();
  node.watcher = Reactive.watch(node.rows, batch => { print(node.rows.length); });
  Reactive.update(() => { node.rows.push(node); });
  return 42;
}
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 0U);
}

TEST_P(ReactiveListWatchTest, UnreachableCyclesWithPendingHistoryAreCollectedAfterReadFailure) {
  runtime::Isolate isolate;
  std::size_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler([&](const auto&, auto) { ++errors; });
  const auto program = Compile(R"(
class Node {
  rows: Reactive.list<Node> = [];
  signal failing = false;
  watcher: WatchSubscription? = null;
}
func main(): int {
  const node = Node();
  node.watcher = Reactive.watch((() => {
    if (node.failing) { throw Error(message: 'read'); }
    return node.rows;
  })(), batch => {
    Reactive.update(() => { node.rows.push(node); node.failing = true; });
  });
  return 42;
}
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 1U);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 0U);
}

TEST_P(ReactiveListWatchTest, ReadFailuresRetainJournalProgressAndCallbackFailuresAreNotReplayed) {
  runtime::Isolate isolate;
  std::size_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler([&](const auto&, auto) { ++errors; });
  const auto program = Compile(R"(
signal rows = [1];
signal failing = false;
let watcher: WatchSubscription? = null;
let calls = 0;
let value = 0;
func main(): int {
  watcher = Reactive.watch((() => {
    if (failing) { throw Error(message: 'read'); }
    return rows;
  })(), batch => {
    calls++;
    value = batch.operation(0).get(0);
    if (!batch.isInitial) { throw Error(message: 'callback'); }
  });
  return 42;
}
func fail(): int { Reactive.update(() => { rows[0] = 2; failing = true; }); return 42; }
func recover(): int { Reactive.update(() => { failing = false; }); return 42; }
func verify(): int { return calls == 2 && value == 2 ? 42 : -1; }
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  auto& instance = *program.instance;
  test::ExpectAnswer(instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "fail");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 1U);
  test::ExpectInteger(instance, kAnswer, "recover");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 2U);
  test::ExpectInteger(instance, kAnswer, "verify");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

void FailListWatchExceptionAllocation(runtime::NativeContext& context) noexcept {
  context.isolate().heap().SetAllocationCountLimit(0);
}

void RestoreListWatchAllocations(runtime::NativeContext& context) noexcept {
  context.isolate().heap().SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
}

TEST_P(ReactiveListWatchTest, CallbackOutOfMemoryDoesNotPreventTheNextBatchFromCatchingExceptions) {
  runtime::Isolate isolate;
  ASSERT_TRUE(isolate.RegisterNative(
      runtime::NativeFunction::Bind<FailListWatchExceptionAllocation>("failExceptionAllocation")));
  ASSERT_TRUE(isolate.RegisterNative(
      runtime::NativeFunction::Bind<RestoreListWatchAllocations>("restoreAllocations")));
  std::size_t errors = 0;
  auto reported = ExecutionStatus::Returned;
  isolate.scheduler().SetUnhandledErrorHandler([&](const runtime::Future& failure, auto) {
    ++errors;
    reported = failure.result().diagnostic.status;
  });
  const auto program = Compile(R"(
external func failExceptionAllocation(): void;
external func restoreAllocations(): void;
signal rows = [0];
let watcher: WatchSubscription? = null;
let calls = 0;
let caught = 0;
func main(): int {
  const failure = Error(message: 'callback');
  watcher = Reactive.watch(rows, batch => {
    calls++;
    if (batch.isInitial) { return; }
    if (batch.operation(0).get(0) == 1) {
      failExceptionAllocation();
      throw failure;
    }
    restoreAllocations();
    try { throw failure; }
    catch (error: Error) { if (error.message == 'callback') { caught++; } }
  });
  return 42;
}
func mutate(): int {
  Reactive.update(() => { rows[0] = 1; });
  Reactive.update(() => { rows[0] = 2; });
  return 42;
}
func verify(): int { return calls == 3 && caught == 1 ? 42 : -1; }
)",
                               isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  auto& instance = *program.instance;
  test::ExpectAnswer(instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(instance, kAnswer, "mutate");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  isolate.heap().SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  EXPECT_EQ(errors, 1U);
  EXPECT_EQ(reported, ExecutionStatus::OutOfMemory);
  test::ExpectInteger(instance, kAnswer, "verify");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

INSTANTIATE_TEST_SUITE_P(NativeTiers,
                         ReactiveListWatchTest,
                         testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));

TEST(ReactiveListWatchFailureTest, FailedPreparationRetainsEveryAcknowledgedBatchUntilRecovery) {
  runtime::Isolate compiler_isolate;
  const auto compiled = test::CompileSource(R"(
signal rows = [1];
let watcher: WatchSubscription? = null;
let calls = 0;
let sum = 0;
func main(): int {
  watcher = Reactive.watch(rows, batch => { calls++; sum += batch.operation(0).get(0); });
  return 42;
}
func mutate(): int {
  Reactive.update(() => { rows[0] = 2; });
  Reactive.update(() => { rows[0] = 3; });
  return 42;
}
func verify(): int { return calls == 3 && sum == 6 ? 42 : -1; }
)",
                                            compiler_isolate);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  bool completed = false;
  constexpr std::uint64_t kAllocationCases = 24;
  for (std::uint64_t limit = 0; limit < kAllocationCases; ++limit) {
    SCOPED_TRACE(limit);
    runtime::Isolate isolate(1);
    std::size_t errors = 0;
    isolate.scheduler().SetUnhandledErrorHandler([&](const auto&, auto) { ++errors; });
    const auto instance = runtime::NativeInstance::Instantiate(isolate, compiled.instance->image());
    ASSERT_TRUE(instance) << instance.error().message;
    test::ExpectAnswer(**instance);
    EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
    test::ExpectInteger(**instance, kAnswer, "mutate");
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
    test::ExpectInteger(**instance, kAnswer, "verify");
    EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
    if (completed) {
      break;
    }
  }
  EXPECT_TRUE(completed);
}

class ReactiveListWatchTypeErrorTest : public testing::TestWithParam<std::string_view> {};

TEST_P(ReactiveListWatchTypeErrorTest, RejectsInvalidSourcesCallbacksAndPayloadWrites) {
  test::ExpectRejectedCheck(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    InvalidContracts,
    ReactiveListWatchTypeErrorTest,
    testing::Values("func main(): void { Reactive.watch(1, batch => {}); }",
                    "func main(): void { const rows = [1]; Reactive.watch(rows, batch => {}); }",
                    "func main(): void { signal rows = [1]; Reactive.watch(rows, () => {}); }",
                    "func main(): void { signal rows = [1]; Reactive.watch(1, () => {}); }",
                    "func main(): void { const watch = Reactive.watch<int>; }",
                    "func main(): void { const batch = ListBatch<int>(); }",
                    "func main(): void { signal rows = [1]; Reactive.watch(rows, batch => { "
                    "batch.endLength = 0; }); }"));

}  // namespace
}  // namespace vela::compiler
