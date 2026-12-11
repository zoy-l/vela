#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include "base/execution_status.h"
#include "gtest/gtest.h"

#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "compiler/test_support/test_sources.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_function.h"

namespace vela::compiler {
namespace {

class CollectionLanguageTest : public testing::TestWithParam<std::string_view> {};

TEST(CollectionSizeTest, ObservesInsertionsReplacementDeletionGrowthAndClear) {
  test::ExpectRunAnswer(R"(
func main(): int {
  const map = Map<int, int>();
  const set = Set<int>();
  if (map.size != 0 || set.size != 0) { return 0; }
  for (let i = 0; i < 257; i++) {
    map.set(i, i); set.add(i);
    if (map.size != i + 1 || set.size != i + 1) { return 0; }
    map.set(i, 42); set.add(i);
    if (map.size != i + 1 || set.size != i + 1) { return 0; }
  }
  for (let i = 0; i < 257; i++) {
    map.delete(i); set.delete(i);
    if (map.size != 256 - i || set.size != 256 - i) { return 0; }
  }
  map.set(42, 42); set.add(42);
  map.clear(); set.clear();
  return map.size == 0 && set.size == 0 ? 42 : 0;
}
)");
}

TEST(CollectionScalarMembershipTest, PreservesNullableAndDynamicKeyKinds) {
  test::ExpectRunAnswer(R"(
func main(): int {
  const integers = Set<int>(); integers.add(42);
  const strings = Set<string>(); strings.add('same');
  const nullable = Set<int?>(); nullable.add(null); nullable.add(42);
  const nullableStrings = Set<string?>(); nullableStrings.add(null); nullableStrings.add('same');
  const dynamicKeys = Set<dynamic>(); dynamicKeys.add(null); dynamicKeys.add(42); dynamicKeys.add('same');
  const map = Map<int, string>(); map.set(42, 'same');
  if (!integers.has(42) || integers.has(0) || !map.has(42) || map.has(0)) { return 0; }
  if (!strings.has('same') || strings.has('missing')) { return 0; }
  if (!nullable.has(null) || !nullable.has(42) || nullable.has(0)) { return 0; }
  if (!nullableStrings.has(null) || !nullableStrings.has('same') || nullableStrings.has('missing')) { return 0; }
  if (!dynamicKeys.has(null) || !dynamicKeys.has(42) || !dynamicKeys.has('same') || dynamicKeys.has(42.0)) { return 0; }
  integers.delete(42); strings.delete('same');
  if (integers.has(42) || strings.has('same')) { return 0; }
  return 42;
}
)");
}

TEST(CollectionScalarMapReadTest, PreservesNullValuesAndCopiedStructResults) {
  test::ExpectRunAnswer(R"(
struct Data { number: int; label: string; }
func main(): int {
  const plain = Map<int, int>(); plain.set(1, 40); plain.set(2, 2);
  if ((plain.get(1) ?? 0) + (plain.get(2) ?? 0) != 42 || plain.get(3) != null) { return 0; }
  const nullable = Map<int?, int?>(); nullable.set(null, null); nullable.set(42, 42);
  if (nullable.get(null) != null || !nullable.has(null) || nullable.get(42) != 42) { return 0; }
  const text = Map<string, string?>(); text.set('null', null); text.set('same', 'value');
  if (text.get('null') != null || !text.has('null') || text.get('same') != 'value' || text.get('missing') != null) { return 0; }
  const dynamicKeys = Map<dynamic, int>(); dynamicKeys.set(1, 40); dynamicKeys.set('1', 2);
  if ((dynamicKeys.get(1) ?? 0) + (dynamicKeys.get('1') ?? 0) != 42 || dynamicKeys.get(1.0) != null) { return 0; }
  const structs = Map<int, Data>(); structs.set(1, Data(number: 42, label: 'value'.toUpperCase()));
  const loaded = structs.get(1);
  if (loaded == null || loaded.number != 42 || loaded.label != 'VALUE') { return 0; }
  const erased: dynamic = loaded;
  erased.number = 0;
  const again = structs.get(1);
  if (again == null || again.number != 42 || structs.get(2) != null) { return 0; }
  plain.delete(1); plain.set(1, 42);
  return plain.get(1) ?? 0;
}
)");
}

TEST(CollectionScalarMapReadTest, RetainsResultsAcrossClearingLazyInitializationAndAllocation) {
  runtime::Isolate isolate(1);
  test::ExpectStableAnswer(R"(
struct Data { number: int; label: string; }
func initialize(): string { return 'lazy'.toUpperCase(); }
let lazyText: string = initialize();
func main(): int {
  const strings = Map<int, string>(); strings.set(1, 'kept'.toUpperCase());
  const first = strings.get(1);
  if (first == null) { return 0; }
  strings.clear();
  const records = Map<string, Data>();
  records.set('record', Data(number: 42, label: 'record'.toUpperCase()));
  const second = records.get('record');
  if (second == null) { return 0; }
  records.clear();
  if (lazyText != 'LAZY') { return 0; }
  for (let index = 0; index < 100; index++) {
    const pressure = ['pressure' + index.toString()];
    if (pressure[0].length < 8) { return 0; }
  }
  if (first != 'KEPT' || second.label != 'RECORD' || second.number != 42) { return 0; }
  if (strings.get(1) != null || records.get('record') != null) { return 0; }
  return second.number;
}
)",
                           isolate);
}

constexpr std::string_view kBorrowedStructCollectionSource = R"(
struct Leaf { label: string; number: double; }
struct Key { id: int; leaf: Leaf?; }
struct Other { id: int; leaf: Leaf?; }
struct Empty {}
func contains(set: Set<Key?>, key: Key?): bool { return set.has(key); }
func read(map: Map<Key?, Key>, key: Key?): Key? { return map.get(key); }
func emptyContains(set: Set<Empty?>, key: Empty?): bool { return set.has(key); }
func main(): int {
  const nan = Math.pow(-1.0, 0.5);
  const key = Key(id: 42, leaf: Leaf(label: 'VALUE'.toLowerCase(), number: nan));
  const same = Key(id: 42, leaf: Leaf(label: 'value', number: -nan));
  const missing = Key(id: 43, leaf: null);
  const set = Set<Key?>(); set.add(null); set.add(key); set.add(Key(id: 7, leaf: null));
  if (!contains(set, null) || !contains(set, same) || contains(set, missing) ||
      !set.has(Key(id: 7, leaf: null)) || set.has(Key(id: 7, leaf: key.leaf))) { return 0; }
  const map = Map<Key?, Key>(); map.set(key, key); map.set(null, missing);
  if (!map.has(same) || !map.has(null) || map.has(missing)) { return 0; }
  const loaded = read(map, same);
  if (loaded == null || loaded.id != 42) { return 0; }
  const loadedLeaf = loaded.leaf;
  if (loadedLeaf == null || loadedLeaf.label != 'value') { return 0; }
  const erased: dynamic = loaded; erased.id = 0;
  const again = read(map, same);
  const absent = read(map, null);
  if (again == null || again.id != 42 || absent == null || absent.id != 43 ||
      read(map, missing) != null) { return 0; }
  const dynamicKeys = Map<dynamic, int>(); dynamicKeys.set(key, 42); dynamicKeys.set(null, 7);
  if (!dynamicKeys.has(same) || dynamicKeys.get(same) != 42 ||
      dynamicKeys.has(Other(id: 42, leaf: key.leaf)) || dynamicKeys.get(missing) != null) { return 0; }
  const zeros = Set<Leaf>(); zeros.add(Leaf(label: 'zero', number: -0.0));
  if (!zeros.has(Leaf(label: 'zero', number: 0.0))) { return 0; }
  const empty = Set<Empty?>(); empty.add(Empty());
  if (!emptyContains(empty, Empty()) || emptyContains(empty, null)) { return 0; }
  empty.add(null);
  if (!emptyContains(empty, null) || empty.size != 2) { return 0; }
  const nonNullableEmpty = Set<Empty>(); nonNullableEmpty.add(Empty());
  if (!nonNullableEmpty.has(Empty()) || nonNullableEmpty.size != 1) { return 0; }
  set.delete(key); map.delete(key);
  if (set.has(same) || map.get(same) != null) { return 0; }
  set.add(same); map.set(same, key);
  return set.has(key) && map.has(key) ? 42 : 0;
}
)";

TEST(CollectionBorrowedStructTest, PreservesNestedNullableAndNominalSemanticsUnderGcPressure) {
  runtime::Isolate isolate(1);
  test::ExpectStableAnswer(kBorrowedStructCollectionSource, isolate);
}

TEST(CollectionBorrowedStructTest, RestoresBorrowedQueriesWithoutCompilerMetadata) {
  test::ExpectRestoredAnswer(kBorrowedStructCollectionSource);
}

TEST(CollectionBorrowedStructTest, UsesNativeFrameStorageForLargeBorrowedKeys) {
  constexpr auto kFieldCount = 300;
  std::string source = "struct Large {";
  for (auto field = 0; field < kFieldCount; ++field) {
    source += "v" + std::to_string(field) + ": int;";
  }
  source +=
      "} func query(set: Set<Large>, key: Large): bool { return set.has(key); }"
      "func main(): int { const key = Large(";
  for (auto field = 0; field < kFieldCount; ++field) {
    if (field != 0) {
      source += ',';
    }
    source += "v" + std::to_string(field) + ": " + std::to_string(field);
  }
  source += "); const set = Set<Large>(); set.add(key); return query(set, key) ? 42 : 0; }";
  runtime::Isolate isolate(1);
  test::ExpectStableAnswer(source, isolate);
}

constexpr std::string_view kCollectionIdentitySource = R"(
func sameMap<T>(left: Map<string, T>?, right: Map<string, T>?): bool {
  return left == right;
}
func sameSet<T>(left: Set<T>?, right: Set<T>?): bool {
  return left == right;
}
func sameArray<T>(left: T[]?, right: T[]?): bool {
  return left == right;
}
func main(): int {
  const map = Map<string, int>();
  const otherMap = Map<string, int>();
  map.set('value', 42);
  otherMap.set('value', 42);
  const mapAlias = map;
  const set = Set<int>();
  const otherSet = Set<int>();
  set.add(42);
  otherSet.add(42);
  const setAlias = set;
  const array = [42];
  const otherArray = [42];
  const arrayAlias = array;
  if (map != mapAlias || map == otherMap || set != setAlias || set == otherSet ||
      array != arrayAlias || array == otherArray) {
    return 0;
  }
  if (!sameMap(map, mapAlias) || sameMap(map, otherMap) ||
      !sameSet(set, setAlias) || sameSet(set, otherSet) ||
      !sameArray(array, arrayAlias) || sameArray(array, otherArray)) {
    return 0;
  }
  if (!sameMap<int>(null, null) || sameMap(map, null) || sameMap(null, map) ||
      !sameSet<int>(null, null) || sameSet(set, null) || sameSet(null, set) ||
      !sameArray<int>(null, null) || sameArray(array, null) || sameArray(null, array)) {
    return 0;
  }
  const dynamicMap: dynamic = map;
  const dynamicSet: dynamic = set;
  const dynamicArray: dynamic = array;
  if (dynamicMap != mapAlias || dynamicSet != setAlias ||
      dynamicMap == otherMap || dynamicSet == otherSet || dynamicArray != arrayAlias ||
      dynamicArray == otherArray) {
    return 0;
  }
  map.clear();
  set.clear();
  array[0] = 0;
  if (map != mapAlias || set != setAlias || map == otherMap || set == otherSet ||
      array != arrayAlias || array == otherArray) {
    return 0;
  }
  return 42;
}
)";

TEST(CollectionIdentityTest, PreservesAliasesAndNullableIdentityUnderGcPressure) {
  runtime::Isolate isolate(1);
  test::ExpectStableAnswer(kCollectionIdentitySource, isolate);
}

TEST(CollectionIdentityTest, RestoresIdentityWithoutCompilerMetadata) {
  test::ExpectRestoredAnswer(kCollectionIdentitySource);
}

TEST(CollectionIdentityTest, RejectsIncompatibleCollectionTypes) {
  test::ExpectRejectedCheck("func main(): bool { return Map<int, int>() == Set<int>(); }");
  test::ExpectRejectedCheck("func main(): bool { return Map<int, int>() == Map<int, string>(); }");
}

TEST_P(CollectionLanguageTest, ExecutesTypedCollectionsUnderGcPressure) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileCleanSource(GetParam(), isolate);
  ASSERT_TRUE(program) << program.error();
  test::ExpectStableAnswer(**program);
}

INSTANTIATE_TEST_SUITE_P(OrderedStorage,
                         CollectionLanguageTest,
                         testing::Values(test::kMapLiteralSource,
                                         R"(
func main(): int {
  const values = Set<int>();
  values.add(40); values.add(1); values.add(2); values.delete(1); values.add(1);
  if (!values.add(40) && values.has(1) && values.size == 3) {
    const ordered = values.values();
    return ordered[0] + ordered[1];
  }
  return 0;
}
)",
                                         R"(
func main(): int {
  const values: Map<string, int> = Map();
  values.set(key: "a" + "b", value: 40);
  values.set("next", 2);
  values.set("ab", 41);
  if (values.size != 2 || !values.has("ab")) { return 0; }
  const first = values.get("ab");
  const missing = values.get("missing");
  const ordered = values.keys();
  if (first != null && missing == null && ordered[0] == "ab") { return first + 1; }
  return 0;
}
)",
                                         R"(
class Item { value: int; }
func main(): int {
  const key = Item(value: 40);
  const values = Map<Item, string>();
  values.set(key, "a" + "b");
  if (values.has(Item(value: 40))) { return 0; }
  const stored = values.get(key);
  if (stored != null) { return key.value + stored.length; }
  return 0;
}
)",
                                         R"(
func main(): int {
  const inner = Set<int>(); inner.add(42);
  const outer = Map<string, Set<int>>(); outer.set("items", inner);
  const nested: Map<string, Set<int>>[] = [outer];
  const copy = nested[0].get("items");
  if (copy != null) { return copy.values()[0]; }
  return 0;
}
)",
                                         R"(
func main(): int {
  const values = Map<int?, int?>();
  values.set(null, null); values.set(40, 42);
  if (!values.has(null) || values.get(null) != null) { return 0; }
  const result = values.get(40);
  values.clear();
  if (result != null && values.size == 0) { return result; }
  return 0;
}
)",
                                         R"(
func main(): int {
  const infinity: double = 1e308 * 1e308;
  const nan: double = infinity - infinity;
  const values = Set<double>();
  values.add(0.0); values.add(-0.0); values.add(nan); values.add(-nan);
  if (values.has(nan) && values.size == 2) { return 42; }
  return 0;
}
)",
                                         R"(
class Box { value: int; }
func main(): int {
  const values = Map<int, Box>();
  values.set(1, Box(value: 42));
  const result = values.get(1);
  if (result != null) { return result.value; }
  return 0;
}
)",
                                         R"(
func main(): int {
  const values = Map<int, int>(); values.set(1, 9); values.set(41, 30);
  let total = 0;
  for (const key in values) {
    total += key;
    values.clear(); values.set(100, 100);
  }
  return total;
}
)",
                                         R"(
func main(): int {
  const values = Set<int>(); values.add(1); values.add(41);
  let total = 0;
  for (const value in values) {
    total += value;
    values.clear(); values.add(100);
  }
  return total;
}
)"));

class CollectionTypeErrorTest : public testing::TestWithParam<std::string_view> {};

TEST(MapLiteralTest, KeepsMapAndKeyAliveAcrossSuspensionAndFailure) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileCleanSource(test::kMapLiteralAsyncSource, isolate);
  ASSERT_TRUE(program) << program.error();
  const auto result = test::ExecuteFutureInteger(**program);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, 42);
}

TEST(MapLiteralTest, GlobalLiteralInitializationRetriesAndDetectsCycles) {
  test::ExpectRunAnswer(test::kMapLiteralInitializationSource);
}

std::int64_t FreezeMapHeap(runtime::NativeContext& context) noexcept {
  auto& heap = context.isolate().heap();
  heap.SetAllocationLimit(heap.allocated_bytes());
  return 1;
}

TEST(MapLiteralTest, AllocationAndInsertionFailuresStopAtTheirActualBoundaries) {
  runtime::Isolate isolate;
  ASSERT_TRUE(isolate.RegisterNative(runtime::NativeFunction::Bind<FreezeMapHeap>("freeze")));
  const auto program = test::CompileCleanSource(R"(
external func freeze(): int;
let calls = 0;
func key(): int { calls++; return 1; }
func item(): int { calls++; return 42; }
func allocate(): int { const map = [key(): item()]; return map.size; }
func insert(): int {
  // 前八项使用内联表，第九项在值表达式求值后首次扩容。
  const map = [0: 0, 2: 2, 3: 3, 4: 4, 5: 5, 6: 6, 7: 7, 8: 8,
    freeze(): item(), key(): item()];
  return map.size;
}
func count(): int { return calls; }
)",
                                                isolate);
  ASSERT_TRUE(program) << program.error();
  EXPECT_EQ(test::Execute(**program, "count").value.AsInteger(), 0);
  auto& heap = isolate.heap();
  heap.Collect();
  const auto baseline = heap.allocated_bytes();
  heap.SetAllocationLimit(baseline);
  const auto allocation = test::Execute(**program, "allocate");
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  EXPECT_EQ(allocation.status, ExecutionStatus::OutOfMemory);
  EXPECT_EQ(test::Execute(**program, "count").value.AsInteger(), 0);
  const auto insertion = test::Execute(**program, "insert");
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  EXPECT_EQ(insertion.status, ExecutionStatus::OutOfMemory);
  EXPECT_EQ(test::Execute(**program, "count").value.AsInteger(), 1);
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), baseline);
}

TEST(MapLiteralTest, ImplicitDynamicChecksRunBeforeTheFollowingExpressions) {
  runtime::Isolate isolate(1);
  const auto compiled = test::CompileSource(R"(
let calls = 0;
func item(): int { calls++; return 42; }
func checked(key: dynamic, value: dynamic): Map<int, int> { return [key: value, 2: item()]; }
func main(): int {
  try { checked('wrong', 42); } catch (error: Error) { }
  if (calls != 0) { return 0; }
  try { checked(1, 'wrong'); } catch (error: Error) { }
  return calls == 0 ? 42 : 0;
}
)",
                                            isolate);
  ASSERT_TRUE(compiled.Succeeded());
  ASSERT_EQ(compiled.diagnostics.size(), 2U);
  const auto result = test::ExecuteInteger(*compiled.instance);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, 42);
}

TEST_P(CollectionTypeErrorTest, RejectsInvalidKeysValuesAndImplicitConversions) {
  test::ExpectRejectedSource(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    StaticTypes,
    CollectionTypeErrorTest,
    testing::Values("func main(): void { const values = Set<int>(); values.add(1.0); }",
                    "func main(): void { const values = Map<int, int>(); values.set(1, 2.0); }",
                    "func main(): void { const values = Set(); }",
                    "func main(): void { const values = Map<int>(); }",
                    "func main(): void { const values = Set<void>(); }",
                    "func main(): void { const values: Set<double> = Set<int>(); }",
                    "func main(): int { const values = Map<int, int>(); return values.get(1); }",
                    "type MaybeSet = Set<int>?; func main(): void { const values = MaybeSet(); }"));

}  // namespace
}  // namespace vela::compiler
