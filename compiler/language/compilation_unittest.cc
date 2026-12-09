#include <array>
#include <cstdint>
#include <string>
#include <string_view>

#include "gtest/gtest.h"

#include "base/execution_status.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_image.h"
#include "runtime/value/value.h"

namespace vela::compiler {
namespace {

constexpr std::int64_t kExpectedSum = 42;
constexpr int kTemporaryAllocationCount = 32;

using vela::runtime::Isolate;
using vela::runtime::RootRange;
using vela::runtime::Value;

void AllocateAndCollectTemporaryStrings(Isolate& isolate) {
  for (int index = 0; index < kTemporaryAllocationCount; ++index) {
    static_cast<void>(isolate.heap().AllocateString("temporary"));
    isolate.heap().Collect();
  }
}

TEST(CompilerTest, CompilesQualifiedEnumMemberWithoutExpectedType) {
  constexpr std::string_view source = R"(
enum Shade { light, dark }
func main(): Shade {
  const value = Shade.dark;
  return value;
}
)";
  Isolate isolate;
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  ASSERT_TRUE(result.Succeeded());
  ASSERT_TRUE(result.value.IsObject());
  const auto* layout = runtime::Heap::ClassOf(*result.value.AsObject());
  ASSERT_NE(layout, nullptr);
  EXPECT_TRUE(layout->IsEnum());
  const auto result_field_0 = runtime::Heap::GetField(*result.value.AsObject(), 0);
  if (!result_field_0.has_value()) {
    FAIL() << "Expected result_field_0 to have a value";
  }
  EXPECT_EQ(result_field_0->AsInteger(), 1);
}

TEST(CompilerTest, NullSafeAccessCoalescesAndSkipsArgumentsAndIndices) {
  constexpr std::string_view source = R"(
class Item {
  value: int;
  read(_unused: int): int { return this.value; }
}
func fail(): int { return 1 / 0; }
func main(): int {
  const missing: Item? = null;
  const present: Item? = Item(value: 20);
  const absent: int[]? = null;
  const values: int[]? = [22];
  const field: int? = present?.value;
  const method: int? = missing?.read(fail());
  const skipped: int? = absent?.[fail()];
  const indexed: int? = values?.[0];
  return (field ?? fail()) + (indexed ?? fail()) +
         (missing?.value ?? 0) + (present?.read(0) ?? fail()) - 20 +
         (method ?? 0) + (skipped ?? 0);
}
)";
  Isolate isolate;
  const auto result = test::RunInteger(source, isolate);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, kExpectedSum);
}

TEST(CompilerTest, NullSafePropertiesAndStringIndicesPreserveShortCircuiting) {
  constexpr std::string_view source = R"(
let fallback_calls: int = 0;
let index_calls: int = 0;
let getter_calls: int = 0;
class Label {
  text: string;
  get display(): string { getter_calls += 1; return this.text; }
  get size(): int { getter_calls += 1; return this.text.length; }
}
func fallback(): string { fallback_calls += 1; return 'missing'; }
func position(): int { index_calls += 1; return 0; }
func main(): int {
  const present: Label? = Label(text: 'Vela');
  const missing: Label? = null;
  const text: string? = 'Vela';
  const absent: string? = null;
  const field = present?.text ?? fallback();
  const getter = present?.display ?? fallback();
  const size = present?.size ?? -1;
  const length = text?.length ?? -1;
  const initial = text?.[position()] ?? fallback();
  const missing_field = missing?.text ?? fallback();
  const missing_getter = missing?.display ?? fallback();
  const missing_size = missing?.size ?? 7;
  const missing_initial = absent?.[position()] ?? fallback();
  const missing_length = absent?.length ?? 7;
  return field == 'Vela' && getter == 'Vela' && size == 4 && length == 4 && initial == 'V' &&
         missing_field == 'missing' && missing_getter == 'missing' &&
         missing_size == 7 && missing_initial == 'missing' && missing_length == 7 &&
         fallback_calls == 3 && index_calls == 1 && getter_calls == 2 ? 42 : 0;
}
)";
  Isolate isolate(1);
  const auto result = test::RunInteger(source, isolate);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, kExpectedSum);
}

TEST(CompilerTest, NullSafeChainSkipsTheWholeSuffixAndEvaluatesEachReceiverOnce) {
  test::ExpectRunAnswer(R"(
struct Point { x: int; }
class State {
  values: Point[];
  callback: (int) => int;
  read(index: int): Point { return this.values[index]; }
}
class Node { committed: State; pending: State?; }
let receivers = 0;
let arguments = 0;
func load(value: Node?): Node? { receivers++; return value; }
func next(): int { arguments++; return 0; }
func value(node: Node?): Point? { return load(node)?.committed.values[next()]; }
func main(): int {
  const state = State(values: [Point(x: 42)], callback: i => i + 1);
  const node = Node(committed: state, pending: null);
  const missing: Node? = null;
  if (value(missing) != null || arguments != 0 || receivers != 1) return -1;
  if (missing?.committed.read(next()).x != null || missing?.committed.callback(next()) != null) return -2;
  if (node?.pending?.values[next()].x != null || arguments != 0) return -3;
  const point = value(node);
  if (point == null || receivers != 2 || arguments != 1) return -4;
  if (node?.committed.callback(next()) != 1 || arguments != 2) return -5;
  return point.x;
}
)");
}

TEST(CompilerTest, DynamicNullSafeChainPreservesGetterEffectsAndStructWriteback) {
  test::ExpectRunAnswer(R"(
struct Counter { value: int; advance(): void { this.value++; } }
class Holder {
  counter: Counter;
  child: Holder?;
  get current(): Holder? { reads++; return this.child; }
}
let reads = 0;
func main(): int {
  const child = Holder(counter: Counter(value: 40));
  const parent = Holder(counter: Counter(value: 0), child: child);
  const erased: dynamic = parent;
  erased.current?.counter.advance();
  if (child.counter.value != 41 || reads != 1) return -1;
  erased.child.counter?.advance();
  if (child.counter.value != 42) return -2;
  parent.child = null;
  if (erased.current?.counter.value != null || reads != 2) return -3;
  try { erased?.child.counter; return -4; }
  catch (error: dynamic) { return child.counter.value; }
}
)");
}

TEST(CompilerTest, NullSafeChainWritesReachStorageOnlyOnTheNonNullPath) {
  test::ExpectRunAnswer(R"(
struct Counter { value: int; }
class Node { counter: Counter?; }
let writes = 0;
func next(): int { writes++; return 40; }
func set(node: Node?): int? { return node?.counter?.value = next(); }
func main(): int {
  const node = Node(counter: Counter(value: 1));
  if (set(null) != null || set(Node()) != null || writes != 0) return -1;
  if (set(node) != 40 || writes != 1) return -2;
  const previous = node?.counter?.value++;
  if (previous != 40) return -3;
  return ++node?.counter?.value ?? -4;
}
)");
}

TEST(CompilerTest, CoalescePreservesStorageAndSkipsUnneededDefaults) {
  constexpr std::string_view source = R"(
let fallback_calls: int = 0;
let global_value: int? = null;
class Box { value: int?; }
func fallback(): int {
  fallback_calls += 1;
  return 42;
}
func main(): bool {
  let missing: int? = null;
  let present: int? = 7;
  const box = Box(value: null);
  const values: int?[] = [null, 7];
  const local_result: int = missing ?? fallback();
  const global_result: int = global_value ?? fallback();
  const field_result: int = box.value ?? fallback();
  const element_result: int = values[0] ?? fallback();
  const present_result: int = present ?? fallback();
  const present_element: int = values[1] ?? fallback();
  return local_result == 42 && global_result == 42 && field_result == 42 &&
         element_result == 42 && present_result == 7 && present_element == 7 &&
         fallback_calls == 4 && missing == null && global_value == null &&
         box.value == null && values[0] == null && present == 7 && values[1] == 7;
}
)";
  Isolate isolate(1);
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  ASSERT_TRUE(result.Succeeded());
  ASSERT_TRUE(result.value.IsBoolean());
  EXPECT_TRUE(result.value.AsBoolean());
}

TEST(CompilerTest, ExecutesAsyncMainThroughRootFuture) {
  constexpr std::int64_t kAsyncResult = 3;
  constexpr std::string_view source = R"(
async func main(): Future<int> {
  return 3;
}
)";
  Isolate isolate;
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto main = (*entry)->FindFunction("main");
  if (!main) {
    FAIL() << "missing main entry";
  }
  EXPECT_NE((*entry)->image().functions.values().subspan(*main).front().flags &
                runtime::kNativeAsyncFunction,
            0U);
  auto root = test::StartFuture(**entry);
  EXPECT_EQ(root.state(), runtime::FutureState::Succeeded);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  const auto value = test::AwaitInteger(root, isolate);
  ASSERT_TRUE(value) << value.error();
  EXPECT_EQ(*value, kAsyncResult);
}

TEST(CompilerTest, AsyncFailureRetainsDiagnosticAcrossRootFuture) {
  constexpr std::string_view source = R"(
async func main(): Future<void> {
  throw Error(message: "async failure");
}
)";
  Isolate isolate;
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  auto root = test::StartFuture(**entry);
  ASSERT_EQ(isolate.scheduler().PumpUntil(root), runtime::FuturePumpResult::Completed);
  ASSERT_EQ(root.state(), runtime::FutureState::Failed);
  const auto diagnostic = root.error_diagnostic();
  if (!diagnostic) {
    FAIL() << "missing async failure diagnostic";
  }
  const auto& diagnostic_value = *diagnostic;
  EXPECT_EQ(diagnostic_value.message, "async failure");
  ASSERT_FALSE(diagnostic_value.stack_trace.empty());
  EXPECT_EQ(diagnostic_value.stack_trace.front().function, "main");
}

TEST(CompilerTest, SuspendedAsyncExecutionSurvivesHeapCollection) {
  constexpr std::string_view source = R"(
async func main(): Future<int> {
  await sleep(1);
  return 7;
}
)";
  Isolate isolate(1);
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  auto root = test::StartFuture(**entry);
  ASSERT_EQ(root.state(), runtime::FutureState::Pending);
  AllocateAndCollectTemporaryStrings(isolate);

  const auto value = test::AwaitInteger(root, isolate);
  ASSERT_TRUE(value) << value.error();
  EXPECT_EQ(*value, 7);
}

TEST(CompilerTest, FutureWaitAndRaceAreAvailableToVelaCode) {
  constexpr std::string_view source = R"(
async func main(): Future<int> {
  let values: Future<int>[] = [Future.value(2), Future.value(3)];
  let waited: int[] = await Future.wait(values);
  let winner: int = await Future.race(values);
  return waited[0] + waited[1] + winner;
}
)";
  constexpr std::int64_t kExpectedResult = 7;
  test::ExpectFutureAnswer(source, kExpectedResult);
}

TEST(CompilerTest, FutureWaitCollectsPendingResultsInInputOrder) {
  constexpr std::string_view source = R"(
async func delayed(): Future<int> {
  await sleep(1);
  return 5;
}
async func main(): Future<int> {
  let values: Future<int>[] = [delayed(), Future.value(6)];
  let waited: int[] = await Future.wait(values);
  return waited[0] * 10 + waited[1];
}
)";
  constexpr std::int64_t kExpectedResult = 56;
  test::ExpectFutureAnswer(source, kExpectedResult);
}

TEST(CompilerTest, AsyncStructPayloadsKeepLargeNullableValuesAndFlatWaitResults) {
  constexpr std::string_view source = R"(
struct Position { x: int; y: int; label: string; }
struct Body { position: Position?; mass: double?; active: bool?; }
async func delayed(value: Body?): Future<Body?> {
  await sleep(1);
  for (let i = 0; i < 100; i++) { const garbage = 'temporary:${i}'.toUpperCase(); }
  return value;
}
async func main(): Future<int> {
  let original = Body(position: Position(x: 20, y: 22, label: 'value'.toUpperCase()),
                      mass: 3.0, active: true);
  const pending = delayed(original);
  original.position = null;
  const values = await Future.wait([pending, delayed(null)]);
  const first = values[0];
  if (first == null || values[1] != null || first.mass != 3.0 || first.active != true) {
    return -1;
  }
  const position = first.position;
  if (position == null || position.label != 'VALUE') { return -2; }
  values[0] = null;
  return position.x + position.y;
}
)";
  test::ExpectFutureAnswer(source, kExpectedSum);
}

TEST(CompilerTest, CompilesNestedClassConstruction) {
  constexpr std::string_view source = R"(
class Theme {
  brightness: int;
}

class App {
  theme: Theme;
}

func main(): App {
  return App(theme: Theme(brightness: 1));
}
)";

  Isolate isolate;
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto baseline = isolate.heap().object_count();
  const auto result = test::Execute(**entry);
  ASSERT_EQ(result.status, ExecutionStatus::Returned);
  ASSERT_TRUE(result.value.IsObject());
  ASSERT_NE(result.value.AsObject(), nullptr);

  Value result_root = result.value;
  RootRange root(isolate.heap(), &result_root, 1);
  const auto theme = vela::runtime::Heap::GetField(*result_root.AsObject(), 0);
  if (!theme.has_value()) {
    FAIL() << "Expected theme to have a value";
  }
  ASSERT_TRUE(theme->IsObject());
  ASSERT_NE(theme->AsObject(), nullptr);
  const auto brightness = vela::runtime::Heap::GetField(*theme->AsObject(), 0);
  if (!brightness.has_value()) {
    FAIL() << "Expected brightness to have a value";
  }
  ASSERT_TRUE(brightness->IsInteger());
  EXPECT_EQ(brightness->AsInteger(), 1);

  result_root = Value::Null();
  isolate.heap().Collect();
  EXPECT_EQ(isolate.heap().object_count(), baseline);
}

TEST(CompilerTest, BindsNamedMethodArgumentsInDeclarationOrder) {
  test::ExpectRunAnswer(R"(
class Digits {
  combine(tens: int, ones: int): int { return tens * 10 + ones; }
}
func main(): int { return Digits().combine(ones: 2, tens: 4); }
)");
}

TEST(CompilerTest, PreservesSymbolsAndShadowingAcrossTableGrowth) {
  constexpr std::int64_t kSymbolCount = 64;
  constexpr std::int64_t kLocalCount = 32;
  constexpr std::int64_t kExpectedResult = (kLocalCount * 2) - 1;
  std::string source;
  for (std::int64_t index = 0; index < kSymbolCount; ++index) {
    const std::string suffix = std::to_string(index);
    source += "enum SymbolEnum" + suffix + " { first, second }\n";
    source +=
        "class SymbolClass" + suffix + " { value: int; read(): int { return this.value; } }\n";
    source += "func symbol_function_" + suffix + "(value: int): int { return value; }\n";
  }
  source += "func main(): int { let sum: int = 0;\n";
  for (std::int64_t index = 0; index < kLocalCount; ++index) {
    const std::string suffix = std::to_string(index);
    source.append("let local_variable_with_a_long_name_")
        .append(suffix)
        .append(": int = ")
        .append(suffix)
        .append(";\n");
  }
  source += "if (true) {\n";
  for (std::int64_t index = 0; index < kLocalCount; ++index) {
    source += "let local_variable_with_a_long_name_" + std::to_string(index) +
              ": int = " + std::to_string(index + 1) + ";\n";
  }
  const std::string last_local =
      "local_variable_with_a_long_name_" + std::to_string(kLocalCount - 1);
  source += "sum = " + last_local + "; } sum = sum + " + last_local + ";\n";
  const std::string last_class = "SymbolClass" + std::to_string(kSymbolCount - 1);
  source += "let instance: " + last_class + " = " + last_class + "(value: sum);\n";
  source += "return symbol_function_0(instance.read()); }\n";

  Isolate isolate;
  const auto result = test::RunInteger(source, isolate);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, kExpectedResult);
}

TEST(CompilerTest, ExecutesTypedArraysAcrossCallsMethodsAndAssignments) {
  constexpr std::string_view source = R"(
enum Shade { light, dark }
class Item {
  value: int;
  read(): int { return this.value; }
}
class Store {
  items: Item[][];
  labels: string[];
  flags: bool[];
  shades: Shade[];
  read(): int { return this.items[0][0].read(); }
  replace(items: Item[]): Item[] {
    this.items[0] = items;
    return this.items[0];
  }
}
func identity(input: int[][]): int[][] { return input; }
func shades(): Shade[] { return [Shade.light, Shade.dark]; }
func flag(input: bool[]): bool { return input[0]; }
func main(): bool {
  let store: Store = Store(items: [[Item(value: 40)]], labels: ["old"],
                      flags: [false], shades: shades());
  let alias: bool[] = store.flags;
  alias[0] = true;
  store.labels[0] = "new";
  store.shades[0] = Shade.dark;
  store.items[0][0].value = 42;
  let replaced: Item[] = store.replace([Item(value: 42)]);
  let matrix: int[][] = identity([[], [1, 2]]);
  matrix[0] = [3];
  let row: int[] = matrix[1] = [4, 5];
  return store.read() == 42 && replaced[0].value == 42 && flag(store.flags) &&
         store.labels[0] == "new" && store.shades[0] == Shade.dark &&
         matrix[0][0] == 3 && row[1] == 5 &&
         [Item(value: 7)][0].read() == 7 && [true, false][0] &&
         ["a", "b"][1] == "b";
}
)";
  Isolate isolate;
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  ASSERT_TRUE(result.Succeeded());
  ASSERT_TRUE(result.value.IsBoolean());
  EXPECT_TRUE(result.value.AsBoolean());
}

TEST(CompilerTest, ArrayFieldsAndNestedArraysRetainTheirObjects) {
  constexpr std::string_view source = R"(
class Item { value: int; }
class Store { items: Item[][]; flags: bool[]; labels: string[]; }
func main(): Store {
  return Store(items: [[Item(value: 42)]], flags: [true], labels: ["alive"]);
}
)";
  Isolate isolate(1);
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto baseline = isolate.heap().object_count();
  const auto result = test::Execute(**entry);
  ASSERT_TRUE(result.Succeeded());
  Value root = result.value;
  auto& heap = isolate.heap();
  RootRange roots(heap, &root, 1);
  heap.Collect();
  // Store、Item、两层 items 数组、flags 和 labels 共六个返回对象。
  EXPECT_EQ(heap.object_count(), baseline + 6U);
  const auto items = runtime::Heap::GetField(*root.AsObject(), 0);
  if (!items.has_value()) {
    FAIL() << "Expected items to have a value";
  }
  const auto row = heap.GetElement(*items->AsObject(), 0);
  ASSERT_TRUE(row.has_value());
  const auto item = heap.GetElement(*row->AsObject(), 0);
  ASSERT_TRUE(item.has_value());
  const auto item_field_0 = runtime::Heap::GetField(*item->AsObject(), 0);
  if (!item_field_0.has_value()) {
    FAIL() << "Expected item_field_0 to have a value";
  }
  EXPECT_EQ(item_field_0->AsInteger(), kExpectedSum);
  root = Value::Null();
  heap.Collect();
  // 原生实例与 "alive" 常量仍存活，返回对象图已全部回收。
  EXPECT_EQ(heap.object_count(), baseline);
}

TEST(CompilerTest, ReportsArrayBoundsErrors) {
  constexpr auto kSources = std::to_array<std::string_view>({
      "func main(): int { let a: int[] = []; return a[0]; }",
      "func main(): int { let a: int[] = [1]; return a[-1]; }",
      "func main(): int { let a: int[] = [1]; a[1] = 2; return 0; }",
  });
  for (const auto source : kSources) {
    SCOPED_TRACE(source);
    Isolate isolate;
    const auto entry = test::CompileCleanSource(source, isolate);
    ASSERT_TRUE(entry) << entry.error();
    EXPECT_EQ(test::Execute(**entry).status, ExecutionStatus::IndexOutOfBounds);
  }
}

}  // namespace
}  // namespace vela::compiler
