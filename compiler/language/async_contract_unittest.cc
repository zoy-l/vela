#include <cstddef>
#include <cstdint>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>

#include "compiler/frontend/diagnostic.h"
#include "gtest/gtest.h"

#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/process/process_entry.h"
#include "runtime/value/value.h"

namespace vela::compiler {
namespace {

struct AsyncCase final {
  std::string_view name;
  std::string_view source;
  std::int64_t expected;
};

void CollectAndExpectNoAsyncState(runtime::Isolate& isolate) {
  auto& heap = isolate.heap();
  // 执行中的周期可能已经标记了刚释放的程序根；先结束它，再按当前根完成新周期。
  heap.Collect();
  const auto& scheduler = isolate.scheduler();
  EXPECT_EQ(scheduler.suspended_frame_count(), 0U);
  EXPECT_EQ(scheduler.saved_state_bytes(), 0U);
  EXPECT_EQ(heap.object_count(), 0U);
}

class AsyncContractTest : public testing::TestWithParam<AsyncCase> {};

TEST_P(AsyncContractTest, ExecutesThroughNativeCode) {
  const auto& test = GetParam();
  runtime::Isolate isolate(1);
  isolate.scheduler().SetUnhandledErrorHandler([](const runtime::Future& future, runtime::Value) {
    ADD_FAILURE() << "unhandled callback: "
                  << future.error_diagnostic().value_or(runtime::FutureDiagnostic{}).message;
  });
  const auto compiled = test::CompileSource(test.source, isolate);
  EXPECT_FALSE(frontend::HasErrors(compiled.diagnostics))
      << frontend::DiagnosticsText(compiled.diagnostics);
  ASSERT_TRUE(compiled.Succeeded());
  auto result = test::StartFuture(*compiled.instance);
  isolate.heap().Collect();
  const auto value = test::AwaitInteger(result, isolate);
  ASSERT_TRUE(value) << value.error();
  EXPECT_EQ(*value, test.expected);
  EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 0);
}

TEST_P(AsyncContractTest, LoadsWithoutCompilerStateInFreshIsolate) {
  const auto& scenario = GetParam();
  runtime::Isolate isolate(1);
  const auto program = test::ReinstantiateSource(scenario.source, isolate);
  ASSERT_TRUE(program) << program.error();
  auto result = test::StartFuture(**program);
  isolate.heap().Collect();
  const auto value = test::AwaitInteger(result, isolate);
  ASSERT_TRUE(value) << value.error();
  EXPECT_EQ(*value, scenario.expected);
}

TEST(AsyncLifetimeTest, UnreachablePendingFramesAreCollected) {
  runtime::Isolate isolate(1);
  {
    const auto program = test::CompileCleanSource(R"(
async func orphan(): Future<void> { await Completer<void>().future; }
func main(): int { orphan(); return 0; }
)",
                                                  isolate);
    ASSERT_TRUE(program) << program.error();
    const auto result = test::ExecuteInteger(**program);
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, 0);
    EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 1);
  }
  CollectAndExpectNoAsyncState(isolate);
}

TEST(AsyncLifetimeTest, RepeatedScalarValueAwaitAllocatesOnlyTheResultFuture) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max());
  const auto compiled = test::CompileCleanSource(R"(
async func main(): Future<int> {
  for (let index = 0; index < 64; index++) { await Future.value(index); }
  return 42;
}
)",
                                                 isolate);
  ASSERT_TRUE(compiled) << compiled.error();
  const auto baseline = isolate.heap().object_count();
  auto result = test::StartFuture(**compiled);
  const auto value = test::AwaitInteger(result, isolate);
  ASSERT_TRUE(value) << value.error();
  constexpr std::int64_t kExpectedResult = 42;
  EXPECT_EQ(*value, kExpectedResult);
  EXPECT_EQ(isolate.heap().object_count() - baseline, 1U);
  EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 0U);
  EXPECT_EQ(isolate.scheduler().saved_state_bytes(), 0U);
}

TEST(AsyncLifetimeTest, QueuedObserversRetainDiscardedActivationAcrossRepeatedAwait) {
  runtime::Isolate isolate(1);
  const auto compiled = test::CompileCleanSource(R"(
let answer = 0;
async func task(): Future<void> {
  const saved = [40, 2];
  await Future.value(0);
  await 0;
  answer = saved[0] + saved[1];
}
func main(): int { task(); return answer; }
func read(): int { return answer; }
)",
                                                 isolate);
  ASSERT_TRUE(compiled) << compiled.error();
  const auto initial = test::ExecuteInteger(**compiled);
  ASSERT_TRUE(initial) << initial.error();
  EXPECT_EQ(*initial, 0);
  EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 1U);
  isolate.heap().Collect();
  ASSERT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  const auto result = test::Execute(**compiled, "read");
  ASSERT_TRUE(result.Succeeded()) << result.message;
  ASSERT_TRUE(result.value.IsInteger());
  EXPECT_EQ(result.value.AsInteger(), 42);
  EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 0U);
  EXPECT_EQ(isolate.scheduler().saved_state_bytes(), 0U);
}

TEST(AsyncLifetimeTest, UnreachableResuspendedActivationIsCollected) {
  runtime::Isolate isolate(1);
  {
    const auto program = test::CompileCleanSource(R"(
async func orphan(): Future<void> { await 0; await Completer<void>().future; }
func main(): int { orphan(); return 0; }
)",
                                                  isolate);
    ASSERT_TRUE(program) << program.error();
    const auto result = test::ExecuteInteger(**program);
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, 0);
    ASSERT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
    EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 1U);
  }
  CollectAndExpectNoAsyncState(isolate);
}

TEST(AsyncLifetimeTest, PendingGlobalProducerDoesNotRootItsOwnProgram) {
  runtime::Isolate isolate(1);
  {
    const auto program = test::CompileCleanSource(R"(
const producer = Completer<void>();
async func task(): Future<void> { await producer.future; }
func main(): int { task(); return 0; }
)",
                                                  isolate);
    ASSERT_TRUE(program) << program.error();
    const auto result = test::ExecuteInteger(**program);
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, 0);
  }
  CollectAndExpectNoAsyncState(isolate);
}

TEST(AsyncLifetimeTest, HostWaitReportsIdleAndLeavesRootPending) {
  runtime::Isolate isolate;
  const auto compiled =
      test::CompileSource("func main(): Future<int> { return Future.race<int>([]); }", isolate);
  ASSERT_TRUE(compiled.Succeeded());
  auto root = test::StartFuture(*compiled.instance);
  EXPECT_EQ(isolate.scheduler().PumpUntil(root), runtime::FuturePumpResult::Idle);
  EXPECT_EQ(root.state(), runtime::FutureState::Pending);
}

TEST(AsyncLifetimeTest, ProgramCompletionReleasesSuspensionsWithoutRunningTheirFinally) {
  runtime::Isolate isolate(1);
  std::ostringstream output;
  std::ostringstream errors;
  isolate.SetOutput(output);
  {
    const auto compiled = test::CompileCleanSource(R"(
const pending = Completer<void>();
async func background(): Future<void> {
  try { await pending.future; }
  finally { print('finally'); }
}
async func timed(): Future<void> { await sleep(100000); print('timer'); }
async func main(): Future<string> {
  background();
  timed();
  await 0;
  return 'ready';
}
)",
                                                   isolate);
    ASSERT_TRUE(compiled) << compiled.error();
    auto& instance = **compiled;
    const auto main = instance.FindFunction("main");
    if (!main) {
      FAIL() << "missing main function";
    }
    const auto main_function = *main;
    const auto type = instance.call_signature(main_function).result;
    if (!type) {
      FAIL() << "missing main result type";
    }
    const auto result_type = *type;
    runtime::ProcessEntry process(isolate, errors);
    const auto result = test::Execute(instance);
    ASSERT_TRUE(result.Succeeded());
    EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 3U);
    EXPECT_EQ(process.Finish(result.value, &instance.layouts().types[result_type]), 0);
    EXPECT_EQ(output.str(), "ready\n");
    EXPECT_TRUE(errors.str().empty());
    EXPECT_EQ(isolate.scheduler().suspended_frame_count(), 0U);
    EXPECT_EQ(isolate.scheduler().saved_state_bytes(), 0U);
    EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  }
  EXPECT_TRUE(isolate.ReloadBlockers().empty());
  CollectAndExpectNoAsyncState(isolate);
}

TEST(AsyncLifetimeTest, PendingAggregateAndCallbacksDoNotRootTheirOwnProgram) {
  runtime::Isolate isolate(1);
  {
    const auto program = test::CompileCleanSource(R"(
const producer = Completer<int>();
func main(): int {
  Future.wait([producer.future, producer.future]).then(values => values.length);
  return 0;
}
)",
                                                  isolate);
    ASSERT_TRUE(program) << program.error();
    const auto result = test::ExecuteInteger(**program);
    ASSERT_TRUE(result) << result.error();
    EXPECT_EQ(*result, 0);
  }
  CollectAndExpectNoAsyncState(isolate);
}

INSTANTIATE_TEST_SUITE_P(
    AsyncSemantics,
    AsyncContractTest,
    testing::Values(AsyncCase{"ScalarFactoryAwaitKeepsFifoAndEvaluatesPayloadOnce", R"(
let order = 0;
func payload(): int { order = order * 10 + 1; return 40; }
async func child(): Future<int> {
  const value = await Future.value(payload());
  order = order * 10 + 3;
  return value;
}
async func main(): Future<int> {
  const task = child();
  order = order * 10 + 2;
  const value = await task;
  return order == 123 && value == 40 ? 42 : 0;
})",
                              42},
                    AsyncCase{"ScalarFactoryAwaitPreservesNullableBoolAndDouble", R"(
async func main(): Future<int> {
  const absent: int? = null;
  const value = await Future.value(absent);
  const real = await Future.value(40.0);
  const flag = await Future.value(true);
  return (value ?? 0) + (real == 40.0 && flag ? 42 : 0);
})",
                              42},
                    AsyncCase{"ShadowedFutureFactoryStillInvokesUserMethod", R"(
class Factory {
  value(input: int): Future<int> { return Future.value(input + 1); }
}
async func main(): Future<int> {
  const Future = Factory();
  return await Future.value(41);
})",
                              42},
                    AsyncCase{"InfersAsyncClosureResultsWithoutReturnContext", R"(
func invoke<T>(callback: (int) => Future<T>): Future<T> { return callback(0); }
async func main(): Future<int> {
  let base = 18;
  const settle = async { await 0; base += 2; };
  const settled: Future<void> = settle();
  await settled;
  const add = async (offset: int) => base + offset;
  const result = invoke(async { await 0; return add(22); });
  return await result;
})",
                              42},
                    AsyncCase{"InfersCommonAsyncPayloadFromValuesAndFutures", R"(
async func main(): Future<int> {
  const select = async (useFuture: bool) => {
    if (useFuture) { return Future.value(40); }
    return 2;
  };
  const empty = async { return; };
  await empty();
  return await select(true) + await select(false);
})",
                              42},
                    AsyncCase{"InfersNullablePayloadWhenReturningANullableFuture", R"(
func optionalTask(value: int?): Future<int>? {
  if (value == null) { return null; }
  return Future.value(value);
}
async func main(): Future<int> {
  const forward = async (value: int?) => optionalTask(value);
  const missing: Future<int?> = forward(null);
  return (await missing ?? 0) + (await forward(42) ?? 0);
})",
                              42},
                    AsyncCase{"UnifiedInferenceAcrossFactoriesAndAsyncReturns", R"(
func empty<T>(): T[] { return []; }
func ready(): Future<int> { return Future.value(40); }
async func items(): Future<int[]> { return empty(); }
async func main(): Future<int> {
  const value: Future<int> = Future.value(ready());
  const missing: Future<int?> = Future.value(null);
  const pending: Completer<int> = Completer();
  pending.complete(2);
  return await value + await pending.future + (await items()).length + (await missing ?? 0);
})",
                              42},
                    AsyncCase{"CallerContinues", R"(
let order: int = 0;
async func child(): Future<int> {
  order = 1;
  await sleep(0);
  order = order * 10 + 3;
  return order;
}
async func main(): Future<int> {
  const task = child();
  order = order * 10 + 2;
  return await task;
})",
                              123},
                    AsyncCase{"PlainAwaitYields", R"(
let order: int = 0;
async func child(): Future<int> {
  order = 1;
  await 0;
  order = order * 10 + 3;
  return order;
}
async func main(): Future<int> {
  const task = child();
  order = order * 10 + 2;
  return await task;
})",
                              123},
                    AsyncCase{"NullableAwait", R"(
async func main(): Future<int> {
  const missing: Future<int>? = null;
  const value: int? = await missing;
  return value ?? 42;
})",
                              42},
                    AsyncCase{"AsyncThrowDoesNotEscape", R"(
async func fail(): Future<int> { throw Error(message: 'failed'); }
async func main(): Future<int> {
  let task: Future<int> = Future.value(0);
  try { task = fail(); } catch { return 1; }
  try { return await task; } catch (error: Error) { return 42; }
})",
                              42},
                    AsyncCase{"ThenInfersCallback", R"(
async func main(): Future<int> {
  return await Future.value(40).then((value) => value + 2);
})",
                              42},
                    AsyncCase{"ThenAdoptsCallbackFuture", R"(
async func add(value: int): Future<int> { await 0; return value + 2; }
async func main(): Future<int> { return await Future.value(40).then(add); }
)",
                              42},
                    AsyncCase{"SyncCapturesRuntimeError", R"(
async func main(): Future<int> {
  const task = Future.sync((): int => 1 / 0);
  return await task.catchError((error) => error.code == 'DivisionByZero' ? 42 : 0);
})",
                              42},
                    AsyncCase{"ThenErrorCallback", R"(
async func main(): Future<int> {
  return await Future.error<int>(Error(message: 'x')).then(
    (value) => value + 1, onError: (error) => 42);
})",
                              42},
                    AsyncCase{"TypedErrorCallback", R"(
class Failure { value: int; }
async func main(): Future<int> {
  return await Future.error<int>(Failure(value: 42)).catchError((error: Failure) => error.value);
})",
                              42},
                    AsyncCase{"UnmatchedErrorPropagates", R"(
class Failure {}
async func main(): Future<int> {
  try {
    return await Future.error<int>(Failure()).catchError((error: Error) => 1);
  } catch (error: Failure) { return 42; }
})",
                              42},
                    AsyncCase{"WhenCompleteAwaitsAction", R"(
let value: int = 0;
async func action(): Future<void> { await 0; value = 2; }
async func main(): Future<int> {
  const original = await Future.value(40).whenComplete(action);
  return original + value;
})",
                              42},
                    AsyncCase{"WhenCompletePreservesError", R"(
let value: int = 0;
async func main(): Future<int> {
  try {
    await Future.error<int>(Error(message: 'x')).whenComplete((): void => { value = 42; });
    return 0;
  } catch (error: Error) { return value; }
})",
                              42},
                    AsyncCase{"WhenCompleteActionErrorWins", R"(
func action(): void { throw Error(message: 'action', code: 'Action'); }
async func main(): Future<int> {
  try { return await Future.value(1).whenComplete(action); }
  catch (error: Error) { return error.code == 'Action' ? 42 : 0; }
})",
                              42},
                    AsyncCase{"CompleterAndDuplicateCompletion", R"(
async func main(): Future<int> {
  const completer = Completer<int>();
  const future = completer.future;
  completer.complete(40);
  let extra = 0;
  try { completer.complete(1); }
  catch (error: Error) { extra = error.code == 'FutureAlreadyCompleted' ? 2 : 0; }
  return await future + extra;
})",
                              42},
                    AsyncCase{"CompleterAdoptionClaimsCompletion", R"(
async func main(): Future<int> {
  const source = Completer<int>();
  const target = Completer<int>();
  target.complete(source.future);
  const claimed = target.isCompleted;
  source.complete(40);
  return await target.future + (claimed ? 2 : 0);
})",
                              42},
                    AsyncCase{"CompleterSelfAdoptionIsCatchable", R"(
async func main(): Future<int> {
  const value = Completer<int>();
  try { value.complete(value.future); }
  catch (error: Error) {
    value.complete(error.code == 'FutureSelfAdoption' ? 42 : 0);
  }
  return await value.future;
})",
                              42},
                    AsyncCase{"VoidCompleter", R"(
async func main(): Future<int> {
  const value = Completer<void>();
  value.complete();
  await value.future;
  return 42;
})",
                              42},
                    AsyncCase{"TimeoutReplacement", R"(
async func main(): Future<int> {
  const value = Completer<int>();
  return await value.future.timeout(0, onTimeout: () => 42);
})",
                              42},
                    AsyncCase{"TimeoutExceptionType", R"(
async func main(): Future<int> {
  try { return await Completer<int>().future.timeout(0); }
  catch (error: TimeoutException) { return 42; }
})",
                              42},
                    AsyncCase{"SourceTimeoutExceptionDoesNotRunReplacement", R"(
async func main(): Future<int> {
  let called = false;
  const source: Future<int> = Future.error(TimeoutException());
  try { return await source.timeout(0, onTimeout: (): int => { called = true; return 1; }); }
  catch (error: TimeoutException) { return called ? 0 : 42; }
})",
                              42},
                    AsyncCase{"WaitCleansSuccessesBeforeAndAfterError", R"(
async func main(): Future<int> {
  let sum = 0;
  const later = Completer<int>();
  const eager = true;
  const input: Future<int>[] = [Future.value(20), Future.error(Error(message: 'x')), later.future];
  const all = Future.wait(input, eagerError: eager, cleanUp: (value): void => { sum += value; });
  try { await all; } catch {}
  later.complete(22);
  await later.future;
  return sum;
})",
                              42},
                    AsyncCase{"EmptyWait", R"(
async func main(): Future<int> {
  const empty = await Future.wait<int>([]);
  return empty.length + 42;
})",
                              42},
                    AsyncCase{"CancelledTimerDoesNotFire", R"(
async func main(): Future<int> {
  let value = 42;
  const timer = Timer.after(0, (): void => { value = 0; });
  timer.cancel();
  await sleep(0);
  return value;
})",
                              42},
                    AsyncCase{"TimerCompletesProducer", R"(
async func main(): Future<int> {
  const result = Completer<int>();
  Timer.after(0, (): void => { result.complete(42); });
  return await result.future;
})",
                              42},
                    AsyncCase{"CancellationToken", R"(
async func main(): Future<int> {
  const token = CancellationToken();
  if (token.isCancelled) { return 0; }
  token.cancel();
  token.cancel();
  return token.isCancelled ? 42 : 0;
})",
                              42},
                    AsyncCase{"FutureMethodValue", R"(
async func main(): Future<int> {
  const source = Future.value(40);
  const then: ((int) => int) => Future<int> = source.then;
  return await then((value) => value + 2);
})",
                              42},
                    AsyncCase{"WaitForVoidTasks", R"(
async func main(): Future<int> {
  await Future.wait([sleep(0), sleep(0)]);
  await Future.wait<void>([]);
  return 42;
})",
                              42},
                    AsyncCase{"NullableValueFactory", R"(
async func main(): Future<int> {
  const pending: Future<int?> = Future.value(null);
  return await pending ?? 42;
})",
                              42},
                    AsyncCase{"OptionalCallbackVariable", R"(
async func main(): Future<int> {
  const callback: ((Error) => int)? = null;
  return await Future.value(42).then((value) => value, onError: callback);
})",
                              42},
                    AsyncCase{"FutureFieldsSurviveSuspension", R"(
class Holder { task: Future<int>; }
async func main(): Future<int> {
  const holder = Holder(task: Future.value(42));
  await 0;
  return await holder.task;
})",
                              42},
                    AsyncCase{"MicrotasksPrecedeTimers", R"(
async func main(): Future<int> {
  let order = 0;
  Timer.after(0, (): void => { order = order * 10 + 2; });
  Future.microtask((): void => { order = order * 10 + 4; });
  await sleep(0);
  return order;
})",
                              42},
                    AsyncCase{"FinallyAcrossAwait", R"(
let order = 0;
async func task(): Future<int> {
  try { await 0; return 40; }
  finally { await 0; order = 2; }
}
async func main(): Future<int> { const value = await task(); return value + order; }
)",
                              42},
                    AsyncCase{"ErrorCodeAcrossMultipleAwaits", R"(
async func fail(): Future<int> { await 0; return 1 / 0; }
async func middle(): Future<int> { return await fail(); }
async func main(): Future<int> {
  try { return await middle(); }
  catch (error: Error) { return error.code == 'DivisionByZero' ? 42 : 0; }
})",
                              42},
                    AsyncCase{"AsyncInterfaceMethodValue", R"(
interface Worker { run(): Future<int>; }
class Task implements Worker { async run(): Future<int> { await 0; return 42; } }
async func main(): Future<int> {
  const worker: Worker = Task();
  const run = worker.run;
  return await run();
})",
                              42},
                    AsyncCase{"VoidThenCallback", R"(
async func main(): Future<int> {
  let value = 0;
  await sleep(0).then((): void => { value = 42; });
  return value;
})",
                              42},
                    AsyncCase{"CompleterMethodValue", R"(
async func main(): Future<int> {
  const completer = Completer<int>();
  const complete = completer.complete;
  complete(42);
  return await completer.future;
})",
                              42},
                    AsyncCase{"DynamicMemberGenerationPreservesSyncFutureIdentity", R"(
enum Choice { first, second }
async func main(): Future<int> {
  const selected = await Future.sync((): Choice => Choice.second);
  const present = await Future.sync((): Choice? => Choice.first);
  const absent = await Future.sync((): Choice? => null);
  const token: dynamic = CancellationToken();
  token.cancel();
  return selected == Choice.second && present == Choice.first && absent == null &&
         token.isCancelled ? 42 : 0;
})",
                              42},
                    AsyncCase{"AwaitCompletionHasNoIntermediateForwardingTurn", R"(
async func input(): Future<int> { await 0; return 42; }
async func main(): Future<int> {
  let order = 0;
  const value = input();
  Future.microtask((): void => {
    order = order * 10 + 1;
    Future.microtask((): void => { order = order * 10 + 3; });
  });
  const result = await value;
  order = order * 10 + 2;
  return result == 42 && order == 12 ? 42 : 0;
})",
                              42},
                    AsyncCase{"RepeatedAwaitCompletesObjectWithoutForwardingTurns", R"(
class Box { value: int; }
let order = 0;
async func input(): Future<Box> {
  await 0;
  await 0;
  Future.microtask((): void => {
    order = order * 10 + 1;
    Future.microtask((): void => { order = order * 10 + 3; });
  });
  return Box(value: 42);
}
async func main(): Future<int> {
  const result = await input();
  order = order * 10 + 2;
  return result.value == 42 && order == 12 ? 42 : 0;
})",
                              42},
                    AsyncCase{"InferredNullFuture", R"(
async func main(): Future<int> {
  const pending = Future.value(null);
  const typed: Future<null> = pending;
  return await typed == null ? 42 : 0;
})",
                              42},
                    AsyncCase{"ExplicitComputationFactories", R"(
async func main(): Future<int> {
  const first = await Future.sync<int>(() => 10);
  const second = await Future.microtask<int>(() => Future.value(20));
  return first + second + await Future.delayed<int>(0, () => 12);
})",
                              42}),
    [](const testing::TestParamInfo<AsyncCase>& info) { return std::string(info.param.name); });

class AsyncTypeErrorTest : public testing::TestWithParam<std::string_view> {};

TEST_P(AsyncTypeErrorTest, RejectsInvalidContract) {
  test::ExpectRejectedSource(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    AsyncTypes,
    AsyncTypeErrorTest,
    testing::Values(
        "func main(): Future<int> { return Future.value('wrong'); }",
        "func main(): Future<int> { return Future.error(42); }",
        "func main(): Future<int> { return Future.sync(() => 'wrong'); }",
        "func main(): void { Future.sync<int>(() => 'wrong'); }",
        "func main(): void { Future.microtask<int>(() => 'wrong'); }",
        "func main(): void { Future.delayed<int>(0, () => 'wrong'); }",
        "func main(): void { Future.sync<int, string>(() => 1); }",
        "func main(): Future<int> { return Future.microtask((value: int) => value); }",
        "func main(): Future<int[]> { return Future.wait<int>([], wrong: false); }",
        "func main(): Future<int> { return Future.race<int>([], eagerError: true); }",
        "func main(): Future<int> { return Future.value(1).then((value: string) => 1); }",
        "func main(): void { Future.value(1).then(value => missing); }",
        "func main(): Future<int> { return Future.value(1).catchError((error: int) => 1); }",
        "func main(): void { Completer<int>().complete('wrong'); }",
        "func main(): void { Completer<int>().completeError(null); }",
        "func main(): Future<int> { return Future.value(1).timeout(0, onTimeout: () => 'wrong'); }",
        "func main(): void { Timer.after(0, () => 1); }",
        "func main(): void { const task = async (): int => 42; task(); }",
        "func main(): void { const task = async (take: bool) => { if (take) { return 1; } }; "
        "task(true); }",
        "func main(): void { const task = async (take: bool) => {"
        " if (take) { return Future.value(1); } return 'wrong'; }; task(true); }",
        "func main(): Future<Future<int>> { return Future.value(1); }"));

}  // namespace
}  // namespace vela::compiler
