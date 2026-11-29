#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/value.h"

namespace vela::compiler {
namespace {

class ReactiveListLanguageTest : public testing::TestWithParam<NativeCodeTier> {
 protected:
  static test::InstanceResult CompileAtTier(std::string_view source, runtime::Isolate& isolate) {
    const frontend::SourceInput input{.path = "main.vela", .text = source};
    return test::CompileModules(
        std::span(&input, 1), input.path, isolate,
        {.diagnostics = {}, .compilation = {.tier = GetParam()}, .reflection = {}, .imports = {}});
  }
  static void ExpectRunAnswer(std::string_view source, runtime::Isolate& isolate) {
    const auto program = CompileAtTier(source, isolate);
    ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
    test::ExpectInteger(*program.instance);
  }
  static void ExpectRunAnswer(std::string_view source) {
    runtime::Isolate isolate(1);
    ExpectRunAnswer(source, isolate);
  }
};

TEST_P(ReactiveListLanguageTest,
       ContextualLiteralsAndOrdinaryArraysKeepIndependentTypesAndStorage) {
  ExpectRunAnswer(R"(
func raw(): int[] { return [1, 2]; }
func contextual(): Reactive.list<int> { return [3, 4]; }
func read<T>(values: Reactive.list<T>, index: int): T { return values[index]; }
class Model { signal values = [20, 21]; }
func main(): int {
  signal chosen = true ? [1, 2] : [3, 4];
  signal nested = [[1, 2]];
  const inner: int[] = nested[0];
  inner.push(3);
  signal arrayReference = raw();
  signal explicitArray: int[] = [1, 2];
  explicitArray.push(3);
  const fixed: Reactive.list<int> = [];
  const copied = contextual();
  const model = Model();
  Reactive.update(() => {
    fixed.push(1, 2, 3);
    chosen = [5, 6];
    copied.replaceAll(arrayReference);
    copied[0] = 10;
  });
  if (arrayReference[0] != 1 || explicitArray.length != 3 || inner.length != 3) { return -1; }
  if (chosen[0] != 5 || fixed.length != 3 || read(copied, 0) != 10) { return -2; }
  return model.values[0] + model.values[1] + 1;
}
)");
}

TEST_P(ReactiveListLanguageTest, NativeAndDynamicArgumentsKeepTheNominalListContract) {
  runtime::Isolate isolate(1);
  const auto program = CompileAtTier(R"(
func main(): Reactive.list<int> { return [20, 22]; }
export func add(values: Reactive.list<int>): int { return values[0] + values[1]; }
export func raw(values: int[]): int { return values[0] + values[1]; }
export func array(): int[] { return [20, 22]; }
export func dynamicCall(values: Reactive.list<int>): int {
  const callable: dynamic = add;
  return callable(values) as int;
}
)",
                                     isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  auto& instance = *program.instance;
  const auto list = test::Execute(instance);
  ASSERT_TRUE(list.Succeeded()) << list.message;
  std::array roots{list.value, runtime::Value::Null()};
  const runtime::RootRange root(isolate.heap(), roots.data(), roots.size(), std::nullopt);
  const auto array = test::Execute(instance, "array");
  ASSERT_TRUE(array.Succeeded()) << array.message;
  roots[1] = array.value;
  isolate.heap().WriteRootBarrier(roots);
  const auto add = instance.FindFunction("add");
  const auto raw = instance.FindFunction("raw");
  const auto dynamic = instance.FindFunction("dynamicCall");
  ASSERT_TRUE(add);
  ASSERT_TRUE(raw);
  ASSERT_TRUE(dynamic);
  const auto list_input = std::span(roots).first(1);
  const auto array_input = std::span(roots).subspan(1);
  const auto typed = runtime::ExecuteNativeFunction(instance, *add, list_input);
  ASSERT_TRUE(typed.Succeeded()) << typed.message;
  EXPECT_EQ(typed.value.AsInteger(), 42);
  const auto erased = runtime::ExecuteNativeFunction(instance, *dynamic, list_input);
  ASSERT_TRUE(erased.Succeeded()) << erased.message;
  EXPECT_EQ(erased.value.AsInteger(), 42);
  EXPECT_EQ(runtime::ExecuteNativeFunction(instance, *raw, list_input).status,
            ExecutionStatus::InvalidCast);
  EXPECT_EQ(runtime::ExecuteNativeFunction(instance, *add, array_input).status,
            ExecutionStatus::InvalidCast);
}

TEST_P(ReactiveListLanguageTest, GenericNullableConstructorsAndPredicatesShareArrayInference) {
  ExpectRunAnswer(R"(
class Box<T> { signal values: Reactive.list<T> = []; }
func nonnull<T>(values: Reactive.list<T?>): T[] { return values.filter(value => value != null); }
func select<T>(values: Reactive.list<dynamic>): T[] { return values.filter(value => value is T); }
func main(): int {
  const box = Box<int?>(values: [null, 42]);
  const present: int[] = nonnull<int>(box.values);
  const mixed: Reactive.list<dynamic> = [42, 'x', null];
  const selected: int[] = select<int>(mixed);
  const erased: dynamic = mixed;
  const narrowed: int[] = erased.filter((value: dynamic) => value is int) as int[];
  if (present.length != 1 || selected.length != 1 || narrowed.length != 1 ||
      selected[0] != 42 || narrowed[0] != 42) { return -1; }
  return present[0];
}
)");
}

TEST_P(ReactiveListLanguageTest, MutationsUseOneExplicitBoundaryAndIndependentSnapshots) {
  ExpectRunAnswer(R"(
func main(): int {
  signal list = [1, 2, 3];
  const alias = list;
  let rejected = 0;
  try { list[0] = 1; } catch (error: Error) { rejected++; }
  try { list.push(); } catch (error: Error) { rejected++; }
  try { list.reserve(0); } catch (error: Error) { rejected++; }
  const clone = list.clone();
  const snapshot = list.toArray();
  snapshot[0] = 99;
  Reactive.update(() => {
    list.push(4, 5);
    list.unshift(0);
    const removed: int[] = list.splice(1, 2, [10, 20]);
    if (removed[0] != 1 || removed[1] != 2) { throw Error(message: 'splice'); }
    list.fill(7, 1, 3);
    list.reverse();
    list.pop();
    list.shift();
    clone.clear();
    clone.push(42);
  });
  if (rejected != 3 || alias.length != 4 || list[0] != 4 || snapshot[0] != 99) { return -1; }
  if (clone.length != 1 || list.slice(1, 3).length != 2) { return -2; }
  return clone[0];
}
)");
}

TEST_P(ReactiveListLanguageTest, ContentReadsInvalidateComputedIndependentlyOfTheReferenceSlot) {
  ExpectRunAnswer(R"(
func main(): int {
  const list: Reactive.list<int> = [1, 2];
  let evaluations = 0;
  computed sum: int {
    evaluations++;
    let total = 0;
    for (const value in list) { total += value; }
    return total;
  }
  if (sum != 3 || sum != 3 || evaluations != 1) { return -1; }
  Reactive.update(() => {
    list.reserve(200);
    if (sum != 3 || evaluations != 1) { throw Error(message: 'reserve'); }
    list[0] = 10;
    if (sum != 12 || evaluations != 2) { throw Error(message: 'immediate'); }
    list.push(30);
  });
  if (evaluations != 2 || sum != 42 || evaluations != 3) { return -2; }
  return sum;
}
)");
}

TEST_P(ReactiveListLanguageTest, CallbackReceiversAreListsAndStructWritebackIsControlled) {
  runtime::Isolate isolate{1};
  ExpectRunAnswer(R"(
struct Point {
  x: int; y: int;
  move(): void { this.x++; this.y += 2; }
  fail(): void { this.x++; throw Error(message: 'partial'); }
}
func main(): int {
  signal points = [Point(x: 1, y: 2), Point(x: 3, y: 4)];
  let total = 0;
  const mapped: int[] = points.map((point, index, receiver) => {
    const list: Reactive.list<Point> = receiver;
    return point.x + index + list.length;
  });
  Reactive.update(() => {
    points[0].move();
    points[1].x += 1;
    try { points[1].fail(); } catch (error: Error) {}
  });
  for (const point in points) { total += point.x + point.y; }
  const selected: Point[] = points.filter(point => point.x > 1);
  if (selected.length != 2 || points[0].y != 4 || points[1].x != 5) { return -1; }
  return total + mapped[0] + mapped[1] + 18;
}
)",
                  isolate);
}

TEST_P(ReactiveListLanguageTest, CallbackStructuralMutationAndForInFailAtTheIterationBoundary) {
  ExpectRunAnswer(R"(
func main(): int {
  signal list = [1, 2];
  let caught = 0;
  Reactive.update(() => {
    try {
      list.map((value, index, receiver) => { receiver.push(3); return value + index; });
    } catch (error: Error) { if (error.code == 'ConcurrentModification') { caught++; } }
    try {
      for (const value in list) { list.push(value); }
    } catch (error: Error) { if (error.code == 'ConcurrentModification') { caught++; } }
    for (const value in list) { list[0] = value; }
  });
  if (list.length != 4) { return -1; }
  return caught + 40;
}
)");
}

TEST_P(ReactiveListLanguageTest, DynamicStructPlacesPreserveRootsReentryAndPartialWrites) {
  runtime::Isolate isolate{1};
  ExpectRunAnswer(R"(
struct Point {
  x: int; y: int;
  move(work: () => void): void { this.x++; work(); this.y += 2; }
  fail(): void { this.x++; throw Error(message: 'partial'); }
}
class Model { signal point: Point = Point(x: 1, y: 2); }
func main(): int {
  signal points = [Point(x: 1, y: 2)];
  const list: dynamic = points;
  const model = Model();
  const erased: dynamic = model;
  let rejected = 0;
  try { list[0].x = 10; } catch (error: Error) {
    if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
  }
  try { erased.point.fail(); } catch (error: Error) {
    if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
  }
  if (points[0].x != 1 || model.point.x != 1 || rejected != 2) { return -1; }
  Reactive.update(() => {
    list[0].x = 10;
    list[0].move(() => {
      points.push(Point(x: 0, y: 0));
      points[0].y = 100;
    });
    try { list[0].fail(); } catch (error: Error) {}
    erased.point.x = 30;
    try { erased.point.fail(); } catch (error: Error) {}
  });
  if (points[0].x != 12 || points[0].y != 102 || model.point.x != 31) { return -2; }
  return 42;
}
)",
                  isolate);
}

TEST_P(ReactiveListLanguageTest, DynamicGettersKeepStructLocationsAndSingleReceiverEvaluation) {
  runtime::Isolate isolate{1};
  ExpectRunAnswer(R"(
struct Counter {
  value: int;
  get next(): int { this.value++; return this.value; }
  get failing(): int { this.value++; throw Error(message: 'partial getter'); }
}
let getterCalls = 0;
struct Nested { value: int; bump(): void { this.value++; } }
struct Wrapped { inner: Nested; }
class Source {
  signal content: Wrapped = Wrapped(inner: Nested(value: 5));
  get view(): Wrapped { getterCalls++; return this.content; }
}
class Model { signal counter: Counter = Counter(value: 10); }
func main(): int {
  const source = Source();
  const erasedSource: dynamic = source;
  if (erasedSource.view.inner.value != 5 || getterCalls != 1) { return -3; }
  erasedSource.view.inner.bump();
  if (source.content.inner.value != 5 || getterCalls != 2) { return -4; }
  signal counters: Reactive.list<Counter?> = [Counter(value: 1), null];
  const erased: dynamic = counters;
  const model = Model();
  const owner: dynamic = model;
  let receivers = 0;
  let indices = 0;
  const receiver = () => { receivers++; return erased; };
  const index = () => { indices++; return 0; };
  let rejected = 0;
  try { const unused = erased[0].next; } catch (error: Error) {
    if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
  }
  if (counters[0]?.value != 1 || rejected != 1) { return -1; }
  Reactive.update(() => {
    const next = receiver()[index()]?.next as int;
    if (next != 2 || receivers != 1 || indices != 1) { throw Error(message: 'evaluation'); }
    if (erased[1]?.next != null) { throw Error(message: 'nullable'); }
    try { const unused = erased[0].failing; } catch (error: Error) {}
    if (owner.counter.next != 11) { throw Error(message: 'field getter'); }
  });
  if (counters[0]?.value != 3 || model.counter.value != 11) { return -2; }
  return 42;
}
)",
                  isolate);
}

TEST_P(ReactiveListLanguageTest, SortPreparesAWorkingCopyAndKeepsCallbackWritesOnFailure) {
  ExpectRunAnswer(R"(
func main(): int {
  signal list = [3, 1, 2];
  let caught = 0;
  try { list.sort(); } catch (error: Error) { caught++; }
  Reactive.update(() => {
    try {
      list.sort((left, right) => {
        list[0] = 9;
        if (left != right) { throw Error(message: 'compare'); }
        return 0;
      });
    } catch (error: Error) { caught++; }
    if (list[0] != 9 || list[1] != 1 || list[2] != 2) { throw Error(message: 'sort committed'); }
    list.sort((left, right) => left - right);
  });
  if (list[0] != 1 || list[1] != 2 || list[2] != 9) { return -1; }
  return caught + 40;
}
)");
}

void StopReactiveSort(runtime::NativeContext& context) noexcept {
  auto& isolate = context.isolate();
  isolate.heap().SetAllocationCountLimit(isolate.heap().allocation_statistics().count);
  isolate.native_control().RequestStop();
}

TEST_P(ReactiveListLanguageTest, StoppedComparatorSealsCompletedWritesWithoutUnwindAllocations) {
  runtime::Isolate isolate(1);
  ASSERT_TRUE(isolate.RegisterNative(runtime::NativeFunction::Bind<StopReactiveSort>("stop")));
  const auto program = CompileAtTier(R"(
external func stop(): void;
const values: Reactive.list<int> = [3, 1, 2];
export func list(): Reactive.list<int> { return values; }
func main(): int {
  Reactive.update(() => {
    values.sort((left, right) => { values[0] = 9; stop(); return left - right; });
  });
  return 0;
}
)",
                                     isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto list = test::Execute(*program.instance, "list");
  ASSERT_TRUE(list.Succeeded()) << list.message;
  const runtime::RootRange root(isolate.heap(), &list.value, 1, std::nullopt);
  auto subscription = runtime::ReactiveListSubscription::Subscribe(isolate, *list.value.AsObject());
  ASSERT_TRUE(subscription);
  ASSERT_TRUE(subscription->Next());
  ASSERT_TRUE(subscription->Acknowledge(0));
  const auto stopped = test::Execute(*program.instance);
  isolate.heap().SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  EXPECT_EQ(stopped.status, ExecutionStatus::ExecutionStopped) << stopped.message;
  EXPECT_EQ(isolate.reactivity().update_depth(), 0U);
  EXPECT_EQ(isolate.reactivity().phase(), runtime::ReactivePhase::Execution);
  EXPECT_EQ(runtime::ReactiveList::Get(isolate, *list.value.AsObject(), 0)->AsInteger(), 9);
  EXPECT_EQ(runtime::ReactiveList::Get(isolate, *list.value.AsObject(), 1)->AsInteger(), 1);
  EXPECT_EQ(runtime::ReactiveList::Get(isolate, *list.value.AsObject(), 2)->AsInteger(), 2);
  isolate.heap().Collect();
  const auto delta = subscription->Next();
  ASSERT_TRUE(delta);
  ASSERT_TRUE(*delta);
  EXPECT_EQ((**delta).end_version(), 1U);
  ASSERT_EQ((**delta).operation_count(), 1U);
  const auto operation = (**delta).Operation(0);
  ASSERT_TRUE(operation);
  EXPECT_EQ(operation->Get(0)->AsInteger(), 9);
}

TEST_P(ReactiveListLanguageTest, DynamicIndexMethodsAndCallbackReceiversUseTheSameListContracts) {
  ExpectRunAnswer(R"(
func main(): int {
  signal source = [3, 1, 2];
  const list: dynamic = source;
  let rejected = 0;
  try { list[0] = 3; } catch (error: Error) { rejected++; }
  const copy = list.toArray() as int[];
  const mapped = list.map((value: int, index: int, receiver: Reactive.list<int>) => {
    return value + index + receiver.length;
  }) as int[];
  Reactive.update(() => {
    list.push(4, 5);
    list.unshift(0);
    const removed = list.splice(1, 2) as int[];
    if (removed[0] != 3 || removed[1] != 1) { throw Error(message: 'dynamic splice'); }
    list[0] = 8;
    list.sort((left: int, right: int) => left - right);
  });
  if (list.length != 4 || list[0] != 2 || copy[0] != 3 || mapped[0] != 6) { return -1; }
  return (list[3] as int) + rejected + 33;
}
)");
}

TEST_P(ReactiveListLanguageTest, NestedListsAndEnumPayloadsPreserveRuntimeTypeIdentity) {
  ExpectRunAnswer(R"(
enum Choice { First, Last }
func main(): int {
  const nested: Reactive.list<Reactive.list<int>> = [[40], [2]];
  const array: Reactive.list<int>[] = [[3]];
  signal choices = [Choice.First];
  const erased: dynamic = choices;
  const ordinary = [Choice.First];
  const ordinaryAlias: dynamic = ordinary;
  const wrapped = Reflect.typeOf(nested);
  if (wrapped.kind != TypeKind.ReactiveList) { return -1; }
  if (Reflect.typeOf(array).kind != TypeKind.Array) { return -2; }
  Reactive.update(() => {
    erased[0] = Choice.Last;
    erased.push(Choice.First);
    ordinaryAlias.push(Choice.Last);
    nested[0][0] = 40;
  });
  const first = erased[0] as Choice;
  if (first != Choice.Last || choices[1] != Choice.First) { return -3; }
  if (ordinary[1] != Choice.Last) { return -4; }
  return nested[0][0] + nested[1][0];
}
)");
}

TEST_P(ReactiveListLanguageTest, DynamicNestedPlacesPreserveEvaluationOrderAndNativeValueLayouts) {
  runtime::Isolate isolate{1};
  const auto program = CompileAtTier(R"(
struct Inner {
  x: int; text: string; flag: bool; optional: int?; number: double;
  advance(): void {
    this.x++; this.text += '!'; this.flag = !this.flag;
    this.optional = (this.optional ?? 0) + 1; this.number += 0.5;
  }
  set failing(value: int): void { this.x = value; throw Error(message: 'setter'); }
}
struct Outer { inner: Inner; other: int; }
func main(): int {
  signal values = [Outer(inner: Inner(x: 1, text: 'initial', flag: false, optional: null, number: 1.5), other: 2)];
  const list: dynamic = values;
  let receivers = 0;
  let indices = 0;
  let calls = 0;
  const receiver = (): dynamic => { receivers++; return list; };
  const index = (): int => { indices++; return 0; };
  const work = (): int => { calls++; values[0].inner.text = 'live'; return 5; };
  Reactive.update(() => {
    receiver()[index()].inner.x += work();
    const before = list[0].inner.x++;
    if (before != 6) { throw Error(message: 'postfix'); }
    list[0].inner.advance();
    try { list[0].inner.failing = 42; } catch (error: Error) {}
  });
  const current = values[0].inner;
  if (current.x != 42 || current.text != 'live!' || !current.flag || current.optional != 1 || current.number != 2.0) { return -1; }
  if (receivers != 1 || indices != 1 || calls != 1 || values[0].other != 2) { return -2; }
  const optional: Reactive.list<Inner?> = [null, current];
  const erased: dynamic = optional;
  Reactive.update(() => { erased[0]?.advance(); erased[1]?.advance(); });
  const second = optional[1];
  if (second == null || second.x != 43 || optional[0] != null) { return -3; }
  return 42;
}
)",
                                     isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectAnswer(*program.instance);
}

TEST_P(ReactiveListLanguageTest, DynamicClassReceiversKeepTheReferenceCapturedBeforeTheRightSide) {
  ExpectRunAnswer(R"(
class Row { value: int; }
func main(): int {
  const first = Row(value: 1);
  const second = Row(value: 2);
  const rows: Reactive.list<Row> = [first];
  const erased: dynamic = rows;
  const replacement = (): int => { rows[0] = second; return 42; };
  Reactive.update(() => { erased[0].value = replacement(); });
  if (rows[0] != second || second.value != 2) { return -1; }
  return first.value;
}
)");
}

TEST_P(ReactiveListLanguageTest, SiblingEvidenceInfersEmptyResultBranchesThroughSharedInference) {
  ExpectRunAnswer(R"(
func select<T>(value: T, empty: bool): Reactive.list<T> {
  signal result = empty ? [] : [value];
  return result;
}
func matched(input: int?): Reactive.list<int> {
  signal result = match (input) { null => [], let present => [present] };
  return result;
}
func echo<T>(values: T[]): T[] { return values; }
func main(): int {
  signal left = false ? [] : [40];
  signal right = true ? [2] : [];
  signal first = match (false) { true => [], false => [1] };
  signal last = match (false) { true => [1], false => [] };
  signal nested = true ? (false ? [] : []) : [1];
  const typed: Reactive.list<int> = left;
  const explicit: Reactive.list<int> = true ? [] : [];
  signal ordinary: int[] = false ? [] : [];
  const raw = echo(false ? [] : [42]);
  const rawMatch = echo(match (false) { true => [], false => [42] });
  if (first.length != 1 || last.length != 0 || nested.length != 0 || explicit.length != 0 || ordinary.length != 0) { return -1; }
  if (select(1, true).length != 0 || matched(1).length != 1 || raw[0] != 42 || rawMatch[0] != 42) { return -2; }
  return typed[0] + right[0];
}
)");
}

INSTANTIATE_TEST_SUITE_P(NativeTiers,
                         ReactiveListLanguageTest,
                         testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));

class ReactiveListTypeErrorTest : public testing::TestWithParam<std::string_view> {};

TEST_P(ReactiveListTypeErrorTest, RejectsInvalidTypesAndConversions) {
  test::ExpectRejectedCheck(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    IndependentNominalContracts,
    ReactiveListTypeErrorTest,
    testing::Values(
        "func main(): void { signal unknown = []; }",
        "func main(): void { signal unknown = true ? [] : []; }",
        "func main(): void { signal unknown = match (true) { true => [], false => [] }; }",
        "func main(): void { const values: Reactive.list<void> = []; }",
        "func main(): void { const values: Reactive.list = []; }",
        "func main(): void { const values = Reactive.list<int>(); }",
        "func main(): void { const values = Reactive.list; }",
        "func main(): void { const array = [1]; const values: Reactive.list<int> = array; }",
        "func main(): void { signal values = [1]; const array: int[] = values; }",
        "func main(): void { const values: Reactive.list<int?> = [1]; const other: "
        "Reactive.list<int> = values; }",
        "func read<Reactive>(values: Reactive.list<int>): void {}",
        "func read(values: int[]): void {} func main(): void { signal values = [1]; read(values); "
        "}"));

}  // namespace
}  // namespace vela::compiler
