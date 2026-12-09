#include <span>
#include <string_view>

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "gtest/gtest.h"

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/jit/source_compiler.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/isolate/isolate.h"

namespace vela::compiler {
namespace {

TEST(TypeOperationTest, TestsAndNarrowsInterfacesWithoutChangingObjectIdentity) {
  runtime::Isolate isolate(1);
  test::ExpectRunAnswer(R"(
interface Measurable { measure(): int; }
interface Named { name(): string; }
class Rectangle implements Measurable, Named {
  width: int;
  height: int;
  measure(): int { return this.width * this.height; }
  name(): string { return "rectangle"; }
}
class Other implements Measurable { measure(): int { return 0; } }
func narrow(value: Measurable?): int {
  if (!(value is Rectangle)) { return 0; }
  const rectangle: Rectangle = value as Rectangle;
  const named: Named = rectangle as Named;
  if (named.name() != "rectangle") { return 0; }
  if (value is Other) { return 0; }
  return value.width * rectangle.height;
}
func main(): int {
  const rectangle = Rectangle(width: 6, height: 7);
  return narrow(rectangle);
}
)",
                        isolate);
}

TEST(TypeOperationTest, TestsNullableArraysAndScalars) {
  runtime::Isolate isolate;
  const auto entry = test::CompileCleanSource(R"(
func main(): bool {
  const value: int? = 42;
  const array: int[]? = [42];
  const absent: string? = null;
  return value is int && array is int[] && absent is string? &&
         !(absent is string) && (value as int) == 42 && (array as int[])[0] == 42;
}
)",
                                              isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  ASSERT_TRUE(result.Succeeded());
  EXPECT_TRUE(result.value.AsBoolean());
}

TEST(TypeOperationTest, TypeTestsSelectConditionalBranchesWithNullableTargets) {
  test::ExpectRunAnswer(R"(
class Widget {}
class Label extends Widget { value: int; }
func select(widget: Widget?): int {
  return widget is Label ? widget.value : (widget is Label? ? 2 : 0);
}
func main(): int { return select(Label(value: 40)) + select(null) + select(Widget()); }
)");
}

TEST(TypeOperationTest, ReportsCheckedCastFailure) {
  runtime::Isolate isolate;
  const auto entry = test::CompileCleanSource(R"(
interface I {}
class A implements I {}
class B implements I {}
func require(value: I): B { return value as B; }
func main(): B { return require(A()); }
)",
                                              isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  EXPECT_EQ(result.status, ExecutionStatus::InvalidCast);
}

TEST(TypeOperationTest, GenericTestsSpecializePrimitiveStructClassAndNullValues) {
  test::ExpectRunAnswer(R"(
struct Packet { value: int; }
class Item { value: int; }
func classify<K>(key: K): int {
  if (key is string) { return key.length; }
  if (key is null) { return 2; }
  if (key is Packet) { return key.value; }
  if (key is Item) { return key.value; }
  return 0;
}
func main(): int {
  return classify('vela') + classify(42) + classify(Packet(value: 10)) +
         classify(Item(value: 26)) + classify<null>(null);
}
)");
}

TEST(TypeOperationTest, GenericTestsPreserveConditionalAndLogicalRefinements) {
  test::ExpectRunAnswer(R"(
func length<K>(key: K): int { return key is string ? key.length : 0; }
func four<K>(key: K): bool { return key is string && key.length == 4; }
func otherOrFour<K>(key: K): bool { return !(key is string) || key.length == 4; }
func matches<T, K>(value: T): bool { return value is K; }
func main(): int {
  if (!four('vela') || four(42) || !otherOrFour(42) || !otherOrFour('vela')) { return 0; }
  if (matches<int, string>(42) || !matches<string, string>('vela')) { return 0; }
  if (matches<string, int>('vela') || !matches<null, null>(null)) { return 0; }
  return length('vela') + length(42) + 38;
}
)");
}

TEST(TypeOperationTest, GenericTestsKeepNullableAndDynamicResultsAtRuntime) {
  test::ExpectRunAnswer(R"(
func absent<K>(value: K): bool { return value is null; }
func text<K>(value: K): bool { return value is string; }
func nullableText<K>(value: K): bool { return value is string?; }
func main(): int {
  if (!absent<string?>(null) || absent<string?>('vela') || absent(42)) { return 0; }
  if (text<string?>(null) || !text<string?>('vela')) { return 0; }
  if (!nullableText<int?>(null) || nullableText<int?>(42)) { return 0; }
  if (!text<dynamic>('vela') || text<dynamic>(42) || !absent<dynamic>(null)) { return 0; }
  return 42;
}
)");
}

TEST(TypeOperationTest, GenericTestsPreserveOperandEffectsAndLoopConditions) {
  test::ExpectRunAnswer(R"(
let calls = 0;
func next<K>(value: K): K { calls += 1; return value; }
func touch(): bool { calls += 10; return true; }
func probe<K>(value: K): int {
  let result = 0;
  if (next(value) is string) { result = 1; }
  const choice = next(value) is string ? 2 : 3;
  const both = next(value) is string && touch();
  const either = next(value) is string || touch();
  let count = 0;
  while (next(value) is string) { count += 1; break; }
  for (let i = 0; next(value) is string && i < 1; i += 1) { count += 1; }
  if (!either || (result == 1 && !both)) { return 0; }
  return result + choice + count;
}
func main(): int {
  if (probe('vela') != 5 || calls != 17) { return 0; }
  if (probe(42) != 3 || calls != 33) { return 0; }
  return 42;
}
)");
}

TEST(TypeOperationTest, GenericTestsRetainBoundsAndMethodCloneOrigins) {
  test::ExpectRunAnswer(R"(
class Base {}
class Derived extends Base { value: int; }
func derived<U extends K, K extends Base>(value: U): int {
  return value is Derived ? value.value : 0;
}
class Tester<T> {
  value: T;
  length(): int { return this.value is string ? 0 : 1; }
  measure<K>(key: K): int { return key is string ? key.length : 0; }
  static accepts<K>(key: K): bool { return key is string; }
}
func main(): int {
  const tester = Tester<int>(value: 3);
  const item: Base = Derived(value: 37);
  if (Tester<int>.accepts(42) || !Tester<int>.accepts('vela')) { return 0; }
  return derived<Base, Base>(item) + derived<Base, Base>(Base()) +
         tester.measure('vela') + tester.measure(42) + tester.length();
}
)");
}

TEST(TypeOperationTest, GenericTestsPreserveOperandExceptionsWhenFolded) {
  test::ExpectRunAnswer(R"(
class Failure { value: int; }
func fail<K>(): K { throw Failure(value: 42); }
func text<K>(): bool { return fail<K>() is string; }
func main(): int {
  try { return text<int>() ? 0 : 1; }
  catch (error: Failure) { return error.value; }
}
)");
}

TEST(TypeOperationTest, GenericConditionAliasesKeepCrossRepresentationBranchesWellTyped) {
  test::ExpectRunAnswer(R"(
struct Packet { value: int; }
class Item {}
enum Choice { first }
func length<K>(key: K): int {
  const text = key is string;
  if (text) { return key.length; }
  return 0;
}
func main(): int {
  return length('vela') + length(42) + length(42.0) + length(true) + length(Choice.first) +
         length(Packet(value: 1)) + length(Item()) + length<null>(null) + 38;
}
)");
}

class TypeOperationTierTest : public testing::TestWithParam<NativeCodeTier> {};

TEST_P(TypeOperationTierTest, GenericTestsPreserveClosureCapturesAndNullableBranchResults) {
  constexpr std::string_view source = R"(
func capture<K>(key: K): () => int {
  return (): int => key is string ? key.length : 0;
}
func maybe<K>(key: K): int? { return key is string ? null : 42; }
func main(): int {
  if (maybe('vela') != null || maybe(42) != 42) { return 0; }
  return capture('vela')() + capture(42)() + 38;
}
)";
  const frontend::SourceInput input{.path = "main.vela", .text = source};
  runtime::Isolate isolate(1);
  jit::SourceOptions options;
  options.compilation.tier = GetParam();
  const auto compiled = test::CompileModules(std::span(&input, 1), input.path, isolate, options);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  test::ExpectAnswer(*compiled.instance);
}

INSTANTIATE_TEST_SUITE_P(NativeTiers,
                         TypeOperationTierTest,
                         testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));

TEST(TypeOperationTest, GenericTestsRefineMutableStructLocationsThroughConditionAliases) {
  test::ExpectRunAnswer(R"(
struct Packet {
  value: int;
  bump(): void { this.value += 1; }
}
func measure<K>(key: K): int {
  const packet = key is Packet;
  if (packet) {
    key.value += 1;
    key.bump();
    return key.value;
  }
  return 0;
}
func main(): int {
  return measure(42) + measure('vela') + measure(Packet(value: 19)) +
         measure<dynamic>(Packet(value: 19));
}
)");
}

TEST(TypeOperationTest, NarrowedDynamicWritesKeepScalarAndMaterializedRepresentations) {
  test::ExpectRunAnswer(R"(
struct Packet { value: int; }
enum Choice { first, second }
func update(value: dynamic): dynamic {
  if (value is int) { value += 1; ++value; return value; }
  if (value is double) { value += 0.5; return value; }
  if (value is string) { value += 'a'; return value; }
  if (value is Packet) { value.value += 1; return value; }
  if (value is Choice) { value = Choice.second; return value; }
  return value;
}
func main(): int {
  if (update(40) as int != 42 || update(1.0) as double != 1.5) { return 0; }
  if (update('vel') as string != 'vela' || update(Choice.first) as Choice != Choice.second) {
    return 0;
  }
  if (update(null) != null) { return 0; }
  return (update(Packet(value: 41)) as Packet).value;
}
)");
}

class TypeOperationErrorTest : public testing::TestWithParam<std::string_view> {};

TEST_P(TypeOperationErrorTest, RejectsConversionsAndInvalidatedRefinements) {
  test::ExpectRejectedSource(GetParam());
}

INSTANTIATE_TEST_SUITE_P(StrictTypes,
                         TypeOperationErrorTest,
                         testing::Values("func main(): double { return 42 as double; }",
                                         "func main(): int { return 42.5 as int; }",
                                         R"(
interface I {}
class A implements I { value: int; }
class B implements I {}
func main(): int {
  let value: I = A(value: 42);
  const change = (): void => { value = B(); };
  if (value is A) { change(); return value.value; }
  return 0;
}
)"));

}  // namespace
}  // namespace vela::compiler
