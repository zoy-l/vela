#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/hash/hash.h>
#include <gtest/gtest.h>
#include <vela/host.h>

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/jit/compiler.h"
#include "compiler/jit/source_compiler.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "compiler/test_support/reflection_expectations.h"
#include "compiler/test_support/reflection_test_support.h"
#include "runtime/async/future.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/handle_access.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/value.h"

namespace vela {
namespace {
struct ReflectionCounterTag;
}

template <>
struct ScriptTypeTraits<ReflectionCounterTag> final {
  static constexpr auto kKind = ScriptTypeKind::Class;
  static constexpr std::string_view kName = "Counter";
  static constexpr std::string_view kModule = "main.vela";
  using Arguments = std::tuple<>;
};

namespace compiler::jit {
namespace {

using CounterObject = Object<ReflectionCounterTag>;
using SelectionKind = frontend::ReflectionMemberKind;
static_assert(std::is_same_v<decltype(std::declval<Type<CounterObject>>().Describe()),
                             Result<TypeInfo<CounterObject>>>);
static_assert(std::is_invocable_v<decltype(&FieldInfo<CounterObject>::GetValue),
                                  const FieldInfo<CounterObject>&,
                                  HandleScope&,
                                  Local<CounterObject>>);
static_assert(!std::is_invocable_v<decltype(&FieldInfo<CounterObject>::GetValue),
                                   const FieldInfo<CounterObject>&,
                                   HandleScope&,
                                   Local<String>>);
static_assert(!std::is_invocable_v<decltype(&MethodInfo<CounterObject>::Invoke),
                                   const MethodInfo<CounterObject>&,
                                   HandleScope&,
                                   Local<String>,
                                   CallArguments>);

TEST(ReflectionContextTest, DistinguishesUnpublishedAndStoppedDispatch) {
  runtime::Isolate isolate;
  auto& dispatch = isolate.native_dispatch();
  const auto unpublished = Reflection::Bind(dispatch);
  ASSERT_FALSE(unpublished);
  EXPECT_EQ(unpublished.error().status, ExecutionStatus::InvalidEntry);
  dispatch.Close();
  const auto stopped = Reflection::Bind(dispatch);
  ASSERT_FALSE(stopped);
  EXPECT_EQ(stopped.error().status, ExecutionStatus::ExecutionStopped);
  const auto type = Type<std::int64_t>::Bind(dispatch);
  ASSERT_FALSE(type);
  EXPECT_EQ(type.error().status, ExecutionStatus::ExecutionStopped);
}

class RuntimeReflectionTest : public ::testing::TestWithParam<NativeCodeTier> {
 protected:
  void Load(std::string_view source, std::vector<frontend::ReflectionSelection> reflection = {}) {
    const frontend::SourceInput input{.path = "main.vela", .text = source};
    LoadModules(std::span(&input, 1), std::move(reflection));
  }
  void LoadModules(std::span<const frontend::SourceInput> inputs,
                   std::vector<frontend::ReflectionSelection> reflection = {}) {
    SourceOptions options;
    options.compilation.tier = GetParam();
    options.reflection = std::move(reflection);
    auto compiled = test::CompileModules(inputs, inputs.front().path, isolate_storage_, options);
    ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
    instance_storage_ = std::move(compiled.instance);
  }
  runtime::Isolate& isolate() { return isolate_storage_; }
  runtime::NativeInstance& instance() { return *instance_storage_; }
  void ReleaseInstance() { instance_storage_.reset(); }
  void ExpectAnswer() { test::ExpectInteger(instance(), test::kExpectedAnswer, "answer"); }

 private:
  runtime::Isolate isolate_storage_{1};
  std::unique_ptr<runtime::NativeInstance> instance_storage_;
};

TEST_P(RuntimeReflectionTest, RejectsDynamicNonDescriptorArgument) {
  Load(R"(
export func answer(): int {
  const value: dynamic = 7;
  try { Reflect.typeInfo<int>().isAssignableFrom(value); }
  catch (error: Error) { return error.code == 'InvalidCast' ? 42 : -1; }
  return -2;
}
)");
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, ConstInstanceFieldWritesPreserveFailureControlFlow) {
  Load(R"(
[Reflect]
class Constant { const value: int = 40; }
export func answer(): int {
  const object = Constant();
  const field = Reflect.typeInfo<Constant>().findField('value');
  if (field == null) { return 0; }
  let completed = 0;
  try { field.setValue(object, 1); return 0; }
  catch (error: Error) {
    if (error.code != 'ReflectionAccessDenied') { return 0; }
    completed++;
  } finally { completed++; }
  return object.value + completed;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, StructFieldsUseLogicalIndicesAndNestedSnapshots) {
  Load(R"(
struct Position { x: int; y: int; name: string; }
[Reflect]
struct Body { position: Position?; count: int; }
export func answer(): int {
  const original = Body(position: Position(x: 10, y: 20, name: 'original'), count: 1);
  const boxed: dynamic = original;
  const info = Reflect.typeOf(boxed);
  if (info.kind != TypeKind.Struct || Reflect.typeInfo<Body?>().kind != TypeKind.Struct ||
      Reflect.typeInfo<Body[]>().typeArguments[0].kind != TypeKind.Struct) { return -6; }
  const position = info.findField('position');
  const count = info.findField('count');
  if (position == null || count == null) { return -1; }
  const copy = position.getValue(boxed) as Position;
  if (copy.x != 10 || copy.name != 'original') { return -2; }
  for (let i = 0; i < 3; i++) {
    position.setValue(boxed, Position(x: 40, y: 2, name: 'replacement'));
    count.setValue(boxed, 2);
    if (count.getValue(boxed) != 2) { return -3; }
    const loaded = position.getValue(boxed) as Position;
    if (loaded.x + loaded.y != 42) { return -4; }
  }
  position.setValue(boxed, null);
  if (position.getValue(boxed) != null || original.count != 1) { return -5; }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, EmbeddedStructFieldsKeepReflectedPhysicalOffsetsAndSnapshots) {
  Load(R"(
struct Position { x: int; y: int; name: string; }
[Reflect]
class Body { position: Position?; count: int; }
export func answer(): int {
  const body = Body(position: Position(x: 10, y: 20, name: 'original'), count: 1);
  const typedCount = Reflect.typeInfo<Body>().findField('count');
  const typedPosition = Reflect.typeInfo<Body>().findField('position');
  if (typedCount == null || typedPosition == null) { return -1; }
  typedCount.setValue(body, 2);
  if (body.count != 2 || typedCount.getValue(body) != 2) { return -2; }
  const original = typedPosition.getValue(body) as Position;
  const erased: dynamic = body;
  const info = Reflect.typeOf(erased);
  const position = info.findField('position');
  const count = info.findField('count');
  if (position == null || count == null) { return -3; }
  for (let i = 0; i < 3; i++) {
    position.setValue(erased, Position(x: 40, y: 2, name: 'replacement'));
    count.setValue(erased, i);
    if (count.getValue(erased) != i || body.count != i) { return -4; }
    const loaded = position.getValue(erased) as Position;
    if (loaded.x + loaded.y != 42 || body.position?.name != 'replacement') { return -5; }
  }
  position.setValue(erased, null);
  if (position.getValue(erased) != null || body.position != null || original.x != 10) {
    return -6;
  }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, InheritedConstructorsExposeAndBindTheBaseSignature) {
  Load(R"(
class Root<T> { value: T; bonus: int = 2; }
[Reflect]
class Generated extends Root<int> {}
class Base {
  value: int;
  constructor(initial: int = 20) { this.value = initial; }
}
[Reflect]
class Explicit extends Base {}
export func answer(): int {
  const generated = Reflect.typeInfo<Generated>().getConstructor();
  const explicit = Reflect.typeInfo<Explicit>().getConstructor();
  if (generated == null || explicit == null) { return 0; }
  if (generated.parameters.length != 2 || generated.parameters[0].name != 'value' ||
      generated.parameters[0].hasDefault || !generated.parameters[1].hasDefault ||
      explicit.parameters[0].name != 'initial' || !explicit.parameters[0].hasDefault) {
    return 0;
  }
  const first = generated.invoke(CallArguments(items: [CallArgument(value: 20, name: 'value')]));
  const second = explicit.invoke(CallArguments());
  if (first is Generated && second is Explicit) {
    return first.value + first.bonus + second.value;
  }
  return 0;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, UnifiedConstructorsReflectMergedAndForwardedDefaultParameters) {
  Load(R"(
class Root { value: int = 40; }
[Reflect]
class Generated extends Root { bonus: int = 2; constructor {} }
[Reflect]
class Forwarded extends Root { bonus: int = 2; constructor(super.value, this.bonus); }
export func answer(): int {
  const generated = Reflect.typeInfo<Generated>().getConstructor();
  const forwarded = Reflect.typeInfo<Forwarded>().getConstructor();
  if (generated == null || forwarded == null) { return -1; }
  if (generated.parameters.length != 2 || forwarded.parameters.length != 2 ||
      generated.parameters[0].name != 'value' || !generated.parameters[0].hasDefault ||
      forwarded.parameters[1].name != 'bonus' || !forwarded.parameters[1].hasDefault) { return -2; }
  const a = generated.invoke(CallArguments());
  const b = forwarded.invoke(CallArguments(items: [CallArgument(name: 'value', value: 41), CallArgument(name: 'bonus', value: 1)]));
  if (a is Generated && b is Forwarded && a.value + a.bonus == 42) { return b.value + b.bonus; }
  return 0;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, ConstructsAndUsesFieldsPropertiesMethodsAndStatics) {
  Load(R"(
class Counter {
  value: int = 10;
  static total: int = 2;
  get amount(): int { return this.value; }
  set amount(value: int): void { this.value = value; }
  add(amount: int): int { this.value += amount; return this.value; }
  static twice(value: int): int { return value * 2; }
}
)",
       {
           test::SelectReflection("Counter",
                                  {
                                      test::SelectMember(SelectionKind::Constructor),
                                      test::SelectMember(SelectionKind::Field, "value"),
                                      test::SelectMember(SelectionKind::Field, "total"),
                                      test::SelectMember(SelectionKind::Getter, "amount"),
                                      test::SelectMember(SelectionKind::Setter, "amount"),
                                      test::SelectMember(SelectionKind::Method, "add"),
                                      test::SelectMember(SelectionKind::Method, "twice"),
                                  }),
       });
  ASSERT_FALSE(HasFatalFailure());
  EXPECT_EQ(instance().program().reflection, nullptr);
  auto reflection = Reflection::Bind(instance());
  ASSERT_TRUE(reflection);
  EXPECT_EQ(instance().program().reflection, nullptr);
  auto found = test::RequireReflectionValue(reflection->FindType("main.vela", "Counter"));
  ASSERT_TRUE(found) << found.error();
  const auto& type = *found;
  auto description = type.Describe();
  ASSERT_TRUE(description);
  EXPECT_TRUE(description->is_registered);
  EXPECT_EQ(description->name, "Counter");
  const auto constructor = test::RequireReflectionValue(type.GetConstructor());
  ASSERT_TRUE(constructor) << constructor.error();
  const auto parameters = constructor->GetParameters();
  ASSERT_TRUE(parameters);
  ASSERT_EQ(parameters->size(), 1U);
  EXPECT_TRUE(parameters->front().has_default);
  HandleScope scope(isolate());
  const auto object = constructor->Invoke(scope);
  ASSERT_TRUE(object) << object.error().message;
  const auto field = test::RequireReflectionValue(type.FindField("value"));
  ASSERT_TRUE(field) << field.error();
  auto value = field->GetValue(scope, *object);
  ASSERT_TRUE(value);
  EXPECT_EQ(internal::HandleAccess::Read(*value).AsInteger(), 10);
  const auto twenty = CreateValue<std::int64_t>(scope, 20);
  ASSERT_TRUE(twenty);
  ASSERT_TRUE(field->SetValue(scope, *object, *twenty));
  const auto property = test::RequireReflectionValue(type.FindProperty("amount"));
  ASSERT_TRUE(property) << property.error();
  EXPECT_EQ(property->CanRead(), true);
  EXPECT_EQ(property->CanWrite(), true);
  value = property->GetValue(scope, *object);
  ASSERT_TRUE(value);
  EXPECT_EQ(internal::HandleAccess::Read(*value).AsInteger(), 20);
  const auto method = test::RequireReflectionValue(type.FindMethod("add"));
  ASSERT_TRUE(method) << method.error();
  const std::array arguments{CallArgument(*twenty, "amount")};
  value = method->Invoke(scope, *object, arguments);
  ASSERT_TRUE(value) << value.error().message;
  EXPECT_EQ(internal::HandleAccess::Read(*value).AsInteger(), 40);
  const auto total = test::RequireReflectionValue(type.FindStaticField("total"));
  ASSERT_TRUE(total) << total.error();
  value = total->GetValue(scope);
  ASSERT_TRUE(value);
  EXPECT_EQ(internal::HandleAccess::Read(*value).AsInteger(), 2);
  ASSERT_TRUE(total->SetValue(scope, *twenty));
  const auto twice = test::RequireReflectionValue(type.FindStaticMethod("twice"));
  ASSERT_TRUE(twice) << twice.error();
  const std::array positional{CallArgument(*twenty)};
  value = twice->Invoke(scope, positional);
  ASSERT_TRUE(value);
  EXPECT_EQ(internal::HandleAccess::Read(*value).AsInteger(), 40);
  EXPECT_EQ(type.FindField("total"), std::nullopt);
  EXPECT_EQ(type.FindMethod("twice"), std::nullopt);
  const auto static_fields = type.GetStaticFields();
  const auto static_methods = type.GetStaticMethods();
  ASSERT_TRUE(static_fields && static_methods);
  EXPECT_EQ(static_fields->size(), 1U);
  EXPECT_EQ(static_methods->size(), 1U);
  const auto observed = reflection->TypeOf(scope, *object);
  ASSERT_TRUE(observed);
  EXPECT_EQ(observed->id(), type.id());
  EXPECT_EQ(absl::HashOf(observed->id()), absl::HashOf(type.id()));
  const auto typed = Type<CounterObject>::Bind(instance());
  ASSERT_TRUE(typed);
  const auto typed_info = typed->Describe();
  ASSERT_TRUE(typed_info);
  const auto typed_object = typed->Cast(scope, *object);
  ASSERT_TRUE(typed_object);
  const auto typed_field = test::RequireReflectionValue(typed_info->FindField("value"));
  ASSERT_TRUE(typed_field) << typed_field.error();
  const auto typed_value = typed_field->GetValue(scope, *typed_object);
  ASSERT_TRUE(typed_value);
  EXPECT_EQ(internal::HandleAccess::Read(*typed_value).AsInteger(), 40);
  const auto typed_property = test::RequireReflectionValue(typed_info->FindProperty("amount"));
  ASSERT_TRUE(typed_property) << typed_property.error();
  const auto typed_getter = test::RequireReflectionValue(typed_property->GetGetter());
  ASSERT_TRUE(typed_getter) << typed_getter.error();
  ASSERT_TRUE(typed_getter->Invoke(scope, *typed_object));
}

TEST_P(RuntimeReflectionTest, KeepsPrivateMetadataAndRejectsInvalidArgumentsBeforeUserCode) {
  Load(R"(
class Box {
  value: int = 0;

  #hidden: int = 3;
  set #amount(value: int): void { this.value = value; }

  set only(value: int): void { this.value = value; }
  update(value: int, second: int): int { this.value += value; return second; }
}
)",
       {
           test::SelectReflection("Box",
                                  {
                                      test::SelectMember(SelectionKind::Constructor),
                                      test::SelectMember(SelectionKind::Field, "value"),
                                      test::SelectMember(SelectionKind::Field, "#hidden"),
                                      test::SelectMember(SelectionKind::Setter, "#amount"),
                                      test::SelectMember(SelectionKind::Setter, "only"),
                                      test::SelectMember(SelectionKind::Method, "update"),
                                  }),
       });
  ASSERT_FALSE(HasFatalFailure());
  const auto reflection = Reflection::Bind(instance());
  ASSERT_TRUE(reflection);
  const auto type = test::RequireReflectionValue(reflection->FindType("main.vela", "Box"));
  ASSERT_TRUE(type) << type.error();
  const auto constructor = test::RequireReflectionValue(type->GetConstructor());
  ASSERT_TRUE(constructor) << constructor.error();
  HandleScope scope(isolate());
  const auto object = constructor->Invoke(scope);
  ASSERT_TRUE(object);
  const auto hidden = test::RequireReflectionValue(
      type->FindField("#hidden", {.visibility = MemberVisibilityFilter::Private}));
  ASSERT_TRUE(hidden) << hidden.error();
  const auto denied = hidden->GetValue(scope, *object);
  ASSERT_FALSE(denied);
  EXPECT_EQ(denied.error().status, ExecutionStatus::ReflectionAccessDenied);
  const auto method = test::RequireReflectionValue(type->FindMethod("update"));
  ASSERT_TRUE(method) << method.error();
  const auto integer = CreateValue<std::int64_t>(scope, 8);
  const auto invalid = CreateValue<double>(scope, 1.5);
  ASSERT_TRUE(integer && invalid);
  const std::array invalid_rest{CallArgument(*integer), CallArgument(*invalid)};
  const auto rejected = method->Invoke(scope, *object, invalid_rest);
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error().status, ExecutionStatus::InvalidCast);
  const std::array duplicate{CallArgument(*integer, "value"), CallArgument(*integer, "value")};
  const auto duplicated = method->Invoke(scope, *object, duplicate);
  ASSERT_FALSE(duplicated);
  EXPECT_EQ(duplicated.error().status, ExecutionStatus::TypeError);
  const auto field = test::RequireReflectionValue(type->FindField("value"));
  ASSERT_TRUE(field) << field.error();
  const auto value = field->GetValue(scope, *object);
  ASSERT_TRUE(value);
  EXPECT_EQ(internal::HandleAccess::Read(*value).AsInteger(), 0);
}

TEST_P(RuntimeReflectionTest, PreservesLargeNamedArgumentSnapshotsAcrossCollection) {
  Load(R"(
[Reflect]
class Box {
  join(a: string, b: string, c: string, d: string, e: string,
       f: string, g: string, h: string, i: string): string {
    return a + b + c + d + e + f + g + h + i;
  }
}
export func answer(): int {
  const method = Reflect.typeInfo<Box>().findMethod('join');
  if (method == null) { return -1; }
  const receiver = Box();
  const arguments = CallArguments(items: [
    CallArgument(value: 'i', name: 'i'), CallArgument(value: 'h', name: 'h'),
    CallArgument(value: 'g', name: 'g'), CallArgument(value: 'f', name: 'f'),
    CallArgument(value: 'e', name: 'e'), CallArgument(value: 'd', name: 'd'),
    CallArgument(value: 'c', name: 'c'), CallArgument(value: 'b', name: 'b'),
    CallArgument(value: 'a', name: 'a'),
  ]);
  for (let i = 0; i < 2; i++) {
    if (method.invoke(receiver, arguments) != 'abcdefghi') { return -2; }
  }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, PreservesPositionalArgumentSnapshotsAcrossCollection) {
  Load(R"(
const first = CallArgument(value: 'a');
const second = CallArgument(value: 'b');
[Reflect]
class Box {
  pair(a: string, b: string): string {
    first.value = 'changed';
    second.value = null;
    return a + b;
  }
  join(a: string, b: string, c: string, d: string, e: string,
       f: string, g: string, h: string, i: string): string {
    return a + b + c + d + e + f + g + h + i;
  }
}
export func answer(): int {
  const info = Reflect.typeInfo<Box>();
  const foundPair = info.findMethod('pair');
  const join = info.findMethod('join');
  if (foundPair == null || join == null) { return -1; }
  const pair: MethodInfo<Box> = foundPair;
  const receiver = Box();
  const arguments = CallArguments(items: [first, second]);
  const large = CallArguments(items: [
    CallArgument(value: 'a'), CallArgument(value: 'b'), CallArgument(value: 'c'),
    CallArgument(value: 'd'), CallArgument(value: 'e'), CallArgument(value: 'f'),
    CallArgument(value: 'g'), CallArgument(value: 'h'), CallArgument(value: 'i'),
  ]);
  for (let i = 0; i < 3; i++) {
    first.value = 'a';
    second.value = 'b';
    if (pair.invoke(receiver, arguments) != 'ab') { return -2; }
    if (join.invoke(receiver, large) != 'abcdefghi') { return -3; }
  }
  first.value = 0;
  second.name = '';
  try { pair.invoke(receiver, arguments); return -4; }
  catch (error: Error) { if (error.code != 'TypeError') { return -5; } }
  second.name = null;
  try { pair.invoke(receiver, arguments); return -6; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -7; } }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, LiteralSnapshotsPreserveEvaluationOrderAndBindingFailures) {
  Load(R"(
let order = '';
let calls = 0;
func value(label: string): string { order += label; return label + '!'; }
func name(): string? { order += 'n'; return 'a'; }
[Reflect]
class Box {
  join(a: string, b: string): string {
    calls++;
    return a + b;
  }
  static read(value: int): int { return value; }
}
func receiver(): Box { order += 'r'; return Box(); }
export func answer(): int {
  const info = Reflect.typeInfo<Box>();
  const foundMethod = info.findMethod('join');
  const foundRead = info.findStaticMethod('read');
  if (foundMethod == null || foundRead == null) { return -1; }
  const method: MethodInfo<Box> = foundMethod;
  const read: StaticMethodInfo = foundRead;
  const joined = method.invoke(arguments: CallArguments(items: [
    CallArgument(name: name(), value: value('a')),
    CallArgument(value: value('b'), name: 'b'),
  ]), receiver: receiver());
  if (joined != 'a!b!' || order != 'nabr' || calls != 1) { return -2; }
  if (method.invoke(Box(), CallArguments(items: [CallArgument(value: 'x'), CallArgument(value: 'y')])) != 'xy') { return -3; }
  if (method.invoke(Box(), CallArguments(items: [CallArgument(value: 'z', name: 'b'),
      CallArgument(value: 'y', name: 'a')])) != 'yz') { return -4; }
  for (let index = 0; index < 3; index++) {
    if (read.invoke(CallArguments(items: [CallArgument(value: 42)])) != 42) { return -5; }
  }
  try { method.invoke(Box(), CallArguments(items: [CallArgument(value: 1, name: '')])); return -6; }
  catch (error: Error) { if (error.code != 'TypeError') { return -7; } }
  try { read.invoke(CallArguments(items: [CallArgument(value: 'wrong')])); return -8; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -9; } }
  return calls == 3 ? 42 : -10;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, LargeLiteralSnapshotsKeepComputedValuesAliveAcrossCollection) {
  Load(R"(
func text(value: int): string { return '${value}!'; }
[Reflect]
class Box {
  join(a: string, b: string, c: string, d: string, e: string,
       f: string, g: string, h: string, i: string): string {
    return a + b + c + d + e + f + g + h + i;
  }
}
export func answer(): int {
  const method = Reflect.typeInfo<Box>().findMethod('join');
  if (method == null) { return -1; }
  for (let index = 0; index < 3; index++) {
    const result = method.invoke(Box(), CallArguments(items: [
      CallArgument(value: text(9), name: 'i'), CallArgument(value: text(8), name: 'h'),
      CallArgument(value: text(7), name: 'g'), CallArgument(value: text(6), name: 'f'),
      CallArgument(value: text(5), name: 'e'), CallArgument(value: text(4), name: 'd'),
      CallArgument(value: text(3), name: 'c'), CallArgument(value: text(2), name: 'b'),
      CallArgument(value: text(1), name: 'a'),
    ]));
    if (result != '1!2!3!4!5!6!7!8!9!') { return -2; }
  }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, LiteralSnapshotsSurviveSuspensionBetweenArguments) {
  Load(R"(
const gate = Completer<string>();
[Reflect]
class Box { join(a: string, b: string): string { return a + b; } }
export func release(): void { gate.complete('b'); }
async func main(): Future<int> {
  const method = Reflect.typeInfo<Box>().findMethod('join');
  if (method == null) { return -1; }
  const result = method.invoke(Box(), CallArguments(items: [
    CallArgument(value: '${42}'), CallArgument(value: await gate.future),
  ]));
  return result == '42b' ? 42 : -2;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  auto pending = test::StartFuture(instance());
  auto& scheduler = isolate().scheduler();
  while (scheduler.PumpOne() == runtime::FuturePumpStep::Executed) {
  }
  EXPECT_EQ(scheduler.suspended_frame_count(), 1U);
  isolate().heap().Collect();
  const auto released = test::Execute(instance(), "release");
  ASSERT_TRUE(released.Succeeded()) << released.message;
  const auto completed = test::AwaitInteger(pending, isolate());
  ASSERT_TRUE(completed) << completed.error();
  EXPECT_EQ(*completed, 42);
}

TEST_P(RuntimeReflectionTest, ArgumentFactoriesPreserveCallsAndEffects) {
  Load(R"(
let effects = 0;
[Reflect]
class Box { read(value: int): int { return value; } }
func argument(): CallArgument {
  effects += 1;
  return CallArgument(value: 42);
}
func arguments(): CallArguments {
  effects += 10;
  return CallArguments(items: [argument()]);
}
export func answer(): int {
  const method = Reflect.typeInfo<Box>().findMethod('read');
  if (method == null) { return -1; }
  const object = Box();
  if (method.invoke(object, arguments()) != 42 || effects != 11) { return -2; }
  if (method.invoke(object, CallArguments(items: [argument()])) != 42 || effects != 12) {
    return -3;
  }
  const CallArguments = arguments;
  if (method.invoke(object, CallArguments()) != 42 || effects != 23) { return -4; }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, CachedCallsReadDerivedArgumentStorage) {
  const std::string source = std::string(test::kDerivedCallArgumentsSource) + R"(
[Reflect]
class Box { read(value: int): int { return value; } }
export func answer(): int {
  const method = Reflect.typeInfo<Box>().findMethod('read');
  if (method == null) { return -1; }
  const receiver = Box();
  const argument = Argument(value: 42);
  const arguments = Arguments(items: [argument]);
  for (let i = 0; i < 3; i++) {
    if (method.invoke(receiver, arguments) != 42) { return -2; }
  }
  argument.name = 'value';
  if (method.invoke(receiver, arguments) != 42) { return -3; }
  return argument.extra.length + arguments.extra + 33;
}
)";
  Load(source);
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, CachedCallsKeepCompletedEffectsWhenScalarCodeFails) {
  Load(R"(
[Reflect]
class Box {
  calls: int = 0;
  add(value: int): int { this.calls += 1; return value + 1; }
}
export func answer(): int {
  const method = Reflect.typeInfo<Box>().findMethod('add');
  if (method == null) { return -1; }
  const receiver = Box();
  const argument = CallArgument(value: 20);
  const arguments = CallArguments(items: [argument]);
  if (method.invoke(receiver, arguments) != 21) { return -2; }
  argument.value = 9223372036854775807;
  try { method.invoke(receiver, arguments); return -3; }
  catch (error: Error) { if (error.code != 'IntegerOverflow') { return -4; } }
  return receiver.calls + 40;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, CachedScalarBoolAndVoidFailuresKeepCompletedWrites) {
  Load(R"(
[Reflect]
class Box {
  calls: int = 0;
  value: int = 0;
  positive(divisor: int): bool { this.calls++; return 42 / divisor > 0; }
  update(divisor: int): void { this.calls++; this.value = 42 / divisor; }
}
export func answer(): int {
  const info = Reflect.typeInfo<Box>();
  const positive = info.findMethod('positive');
  const update = info.findMethod('update');
  if (positive == null || update == null) { return -1; }
  const positiveMethod: MethodInfo<Box> = positive;
  const updateMethod: MethodInfo<Box> = update;
  const receiver = Box();
  const argument = CallArgument(value: 1);
  const arguments = CallArguments(items: [argument]);
  let failures = 0;
  for (let index = 0; index < 4; index++) {
    argument.value = index == 3 ? 0 : 1;
    try {
      if (positiveMethod.invoke(receiver, arguments) != true || index == 3) { return -2; }
    } catch (error: Error) {
      if (index != 3 || error.code != 'DivisionByZero') { return -3; }
      failures++;
    }
    try {
      updateMethod.invoke(receiver, arguments);
      if (index == 3) { return -4; }
    } catch (error: Error) {
      if (index != 3 || error.code != 'DivisionByZero') { return -5; }
      failures++;
    }
  }
  return receiver.calls == 8 && receiver.value == 42 && failures == 2 ? 42 : -6;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, CachedFieldsPreserveNullableDynamicAndBoundAccess) {
  Load(R"(
[Reflect]
class Box { text: string? = null; value: dynamic = null; }
export func answer(): int {
  const object = Box();
  const info = Reflect.typeInfo<Box>();
  const text = info.findField('text');
  const value = info.findField('value');
  if (text == null || value == null) { return -1; }
  const read = text.getValue;
  const write = text.setValue;
  for (let i = 0; i < 3; i++) {
    text.setValue(object, 'kept' + i.toString());
    value.setValue(object, text.getValue(object));
    if (value.getValue(object) != 'kept' + i.toString()) { return -2; }
    write(object, null);
    if (read(object) != null) { return -3; }
    value.setValue(object, 42);
    if (value.getValue(object) != 42) { return -4; }
    value.setValue(object, true);
    if (value.getValue(object) != true) { return -5; }
    value.setValue(object, null);
    if (value.getValue(object) != null) { return -6; }
  }
  try { text.setValue(object, 0); return -7; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -8; } }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, StaticEnumFieldsPreserveDynamicBoxingAndNominalIdentity) {
  Load(R"(
enum Color { red, [Reflect] blue }
[Reflect]
class Palette {
  static selected: Color = Color.blue;
  static optional: Color? = null;
}
export func answer() : int {
  const info = Reflect.typeInfo<Palette>();
  const selected = info.findStaticField('selected');
  const optional = info.findStaticField('optional');
  if (selected == null || optional == null) {
    return -1;
  }
  const value = selected.getValue();
  if (!(value is Color) || value != Color.blue) {
    return -2;
  }
  if (optional.getValue() != null) {
    return -3;
  }
  optional.setValue(Color.red);
  if (optional.getValue() != Color.red) {
    return -4;
  }
  const members = Reflect.typeInfo<Color>().getEnumMembers();
  if (members.length != 1 || members[0].name != 'blue' || members[0].value != Color.blue) {
    return -5;
  }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  const auto reflection = Reflection::Bind(instance());
  ASSERT_TRUE(reflection);
  const auto palette = test::RequireReflectionValue(reflection->FindType("main.vela", "Palette"));
  ASSERT_TRUE(palette) << palette.error();
  const auto selected = test::RequireReflectionValue(palette->FindStaticField("selected"));
  ASSERT_TRUE(selected) << selected.error();
  const auto expected_type = selected->GetType();
  ASSERT_TRUE(expected_type);
  HandleScope scope(isolate());
  const auto value = selected->GetValue(scope);
  ASSERT_TRUE(value) << value.error().message;
  const auto actual_type = reflection->TypeOf(scope, *value);
  ASSERT_TRUE(actual_type);
  EXPECT_EQ(actual_type->id(), expected_type->id());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, SeparatesStaticAccessorsAndValidatesErasedReceiversAndValues) {
  Load(R"(
[Reflect]
class Counter {
  value: int = 0;
  static total: int = 1;
  static get amount(): int { return Counter.total; }
  static set amount(value: int): void { Counter.total = value; }
  add(value: int): int { this.value += value; return this.value; }
}
export func answer(): int {
  const object = Counter();
  const known = Reflect.typeInfo<Counter>();
  if (known.findField('total') != null || known.findProperty('amount') != null ||
      known.findStaticField('value') != null || known.findStaticMethod('add') != null) { return -1; }
  const property = known.findStaticProperty('amount');
  if (property == null || !property.canRead || !property.canWrite) { return -2; }
  const getter = property.getter;
  const setter = property.setter;
  if (getter == null || setter == null || known.getStaticProperties().length != 1) { return -3; }
  property.setValue(20);
  if (getter.invoke(CallArguments()) != 20) { return -4; }
  setter.invoke(CallArguments(items: [CallArgument(value: 42)]));
  if (property.getValue() != 42) { return -5; }
  const erased = Reflect.typeOf(object);
  const foundField = erased.findField('value');
  const foundMethod = erased.findMethod('add');
  if (foundField == null || foundMethod == null) { return -6; }
  const field: FieldInfo<dynamic> = foundField;
  const method: MethodInfo<dynamic> = foundMethod;
  field.setValue(object, 0);
  if (field.getValue(object) != 0 ||
      method.invoke(object, CallArguments(items: [CallArgument(value: 0)])) != 0) { return -14; }
  try { field.setValue('wrong receiver', 20); return -7; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -8; } }
  try { field.setValue(object, 'wrong value'); return -9; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -10; } }
  try { method.invoke(object, CallArguments(items: [CallArgument(value: 'wrong argument')])); return -11; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -12; } }
  if (object.value != 0) { return -13; }
  return Counter.total;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
  const auto reflection = Reflection::Bind(instance());
  ASSERT_TRUE(reflection);
  const auto type = test::RequireReflectionValue(reflection->FindType("main.vela", "Counter"));
  ASSERT_TRUE(type) << type.error();
  const auto property = test::RequireReflectionValue(type->FindStaticProperty("amount"));
  ASSERT_TRUE(property) << property.error();
  HandleScope scope(isolate());
  const auto setter = test::RequireReflectionValue(property->GetSetter());
  const auto getter = test::RequireReflectionValue(property->GetGetter());
  ASSERT_TRUE(setter) << setter.error();
  ASSERT_TRUE(getter) << getter.error();
  const auto value = CreateValue<std::int64_t>(scope, 30);
  ASSERT_TRUE(value);
  const std::array arguments{CallArgument(*value)};
  ASSERT_TRUE(setter->Invoke(scope, arguments));
  const auto result = getter->Invoke(scope);
  ASSERT_TRUE(result);
  EXPECT_EQ(internal::HandleAccess::Read(*result).AsInteger(), 30);
}

TEST_P(RuntimeReflectionTest, PreservesEnumIdentityAndCrossIsolateBoundaries) {
  Load("enum Color { red, green, blue }",
       {
           test::SelectReflection("Color", {test::SelectMember(SelectionKind::EnumMember, "blue")}),
       });
  ASSERT_FALSE(HasFatalFailure());
  const auto reflection = Reflection::Bind(instance());
  ASSERT_TRUE(reflection);
  const auto type = test::RequireReflectionValue(reflection->FindType("main.vela", "Color"));
  ASSERT_TRUE(type) << type.error();
  const auto member = test::RequireReflectionValue(type->FindEnumMember("blue"));
  ASSERT_TRUE(member) << member.error();
  EXPECT_EQ(member->Ordinal(), 2);
  const auto members = type->GetEnumMembers();
  ASSERT_TRUE(members);
  ASSERT_EQ(members->size(), 1U);
  EXPECT_EQ(members->front().id(), member->id());
  HandleScope scope(isolate());
  const auto value = member->GetValue(scope);
  ASSERT_TRUE(value);
  EXPECT_TRUE(internal::HandleAccess::Read(*value).IsObject());
  const auto actual = reflection->TypeOf(scope, *value);
  ASSERT_TRUE(actual);
  EXPECT_EQ(actual->id(), type->id());
  runtime::Isolate other;
  HandleScope other_scope(other);
  const auto other_value = CreateValue<std::int64_t>(other_scope, 2);
  ASSERT_TRUE(other_value);
  const auto mixed = reflection->TypeOf(scope, *other_value);
  ASSERT_FALSE(mixed);
  EXPECT_EQ(mixed.error().status, ExecutionStatus::InvalidIsolate);
}

TEST_P(RuntimeReflectionTest, GlobalStandardApiQueriesAndExecutesWithoutAnImport) {
  Load(R"(
class Counter {
  value: int = 10;
  add(amount: int): int { this.value += amount; return this.value; }
}
export func answer(): int {
  const info = Reflect.typeInfo<Counter>();
  if (info.name != 'Counter' || !info.isRegistered || info.kind != TypeKind.Class) { return -1; }
  const ctor = info.getConstructor();
  if (ctor == null) { return -2; }
  if (!ctor.parameters[0].hasDefault || ctor.parameters[0].position != 0) { return -3; }
  const object = ctor.invoke(CallArguments());
  if (!(object is Counter)) { return -11; }
  const field = info.findField('value');
  if (field == null) { return -4; }
  field.setValue(object, 20);
  const method = info.findMethod('add');
  if (method == null || method.parameters[0].name != 'amount') { return -5; }
  if (method.kind != MemberKind.Method || method.returnType.kind != TypeKind.Int) { return -6; }
  const repeated = info.findField('value');
  if (repeated == null || info.id != Reflect.typeOf(object).id || field.id != repeated.id) { return -7; }
  if (Reflect.voidType().kind != TypeKind.Void || Reflect.typeOf(null).kind != TypeKind.Null) { return -8; }
  if (Reflect.getTypes('main.vela').length != 1 || Reflect.findType('main.vela', 'Counter') == null) { return -9; }
  const values = Set<TypeId>();
  values.add(info.id);
  if (!values.has(Reflect.typeOf(object).id)) { return -10; }
  const output = method.invoke(object, CallArguments(items: [CallArgument(value: 5, name: 'amount')]));
  if (output is int) { return output; }
  return -101;
}
)",
       {
           test::SelectReflection("Counter",
                                  {
                                      test::SelectMember(SelectionKind::Constructor),
                                      test::SelectMember(SelectionKind::Field, "value"),
                                      test::SelectMember(SelectionKind::Method, "add"),
                                  }),
       });
  ASSERT_FALSE(HasFatalFailure());
  const auto result = test::Execute(instance(), "answer");
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 25);
}

TEST_P(RuntimeReflectionTest, StructuralTypesAndForwardedGenericDescriptionsPreserveTheirGraphs) {
  Load(R"(
class Box { value: int = 1; echo<T>(value: T): T { return value; } }
class Generic<T> { value: T; }
func describe<T>(): TypeInfo<T> { return Reflect.typeInfo<T>(); }
export func answer(): int {
  const info = describe<Box>();
  const signature = Reflect.typeInfo<(int) => string>().signature;
  if (signature == null || signature.parameters[0].type.kind != TypeKind.Int) { return -1; }
  const generic = Reflect.typeInfo<Generic<(int) => string>>();
  if (generic.typeArguments[0].id != Reflect.typeInfo<(int) => string>().id) { return -5; }
  const values: Box[] = [];
  if (Reflect.typeOf(values).typeArguments[0].id != info.id) { return -2; }
  const method = info.findMethod('echo', typeArguments: [Reflect.typeInfo<string>()]);
  if (method == null) { return -3; }
  const callable = info.findMethod('echo', typeArguments: [Reflect.typeInfo<(int) => string>()]);
  if (callable == null || callable.typeArguments[0].id != generic.typeArguments[0].id) { return -6; }
  const result = method.invoke(Box(), CallArguments(items: [CallArgument(value: 'ok')]));
  return result == 'ok' ? 42 : -4;
}
)",
       {
           test::SelectReflection(
               "Box",
               {
                   test::SelectMember(SelectionKind::Method, "echo", {"string"}),
                   test::SelectMember(SelectionKind::Method, "echo", {"(int) => string"}),
               }),
       });
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST(RuntimeReflectionBuiltinTest, DescribesAndChecksStructuralHostTypesWithoutAProgram) {
  runtime::Isolate isolate(1);
  const auto integer = Type<std::int64_t>::Bind(isolate);
  const auto nullable = Type<Nullable<std::int64_t>>::Bind(isolate);
  const auto array = Type<Array<Future<std::int64_t>>>::Bind(isolate);
  const auto function = Type<Function<String(std::int64_t)>>::Bind(isolate);
  ASSERT_TRUE(integer && nullable && array && function);
  const auto info = integer->Describe();
  const auto nullable_info = nullable->Describe();
  const auto array_info = array->Describe();
  const auto function_info = function->Describe();
  ASSERT_TRUE(info && nullable_info && array_info && function_info);
  const auto description = info->Describe();
  ASSERT_TRUE(description) << description.error().message;
  EXPECT_EQ(description->kind, TypeKind::Int);
  EXPECT_FALSE(description->is_registered);
  EXPECT_EQ(info->GetFields()->size(), 0U);
  EXPECT_EQ(info->FindMethod("missing"), std::nullopt);
  const auto enumeration = info->GetEnumMembers();
  ASSERT_FALSE(enumeration);
  EXPECT_EQ(enumeration.error().status, ExecutionStatus::TypeError);
  const auto elements = array_info->Describe();
  ASSERT_TRUE(elements);
  ASSERT_EQ(elements->type_arguments.size(), 1U);
  const auto payload = elements->type_arguments.front().Describe();
  ASSERT_TRUE(payload);
  EXPECT_EQ(payload->kind, TypeKind::Future);
  ASSERT_EQ(payload->type_arguments.size(), 1U);
  EXPECT_EQ(payload->type_arguments.front().id(), info->id());
  const auto signature = function_info->Describe();
  ASSERT_TRUE(signature);
  const auto& function_signature = signature->signature;
  if (!function_signature) {
    FAIL() << "function type description omitted its signature";
  }
  EXPECT_EQ(function_signature->parameters.front().type.id(), info->id());
  HandleScope scope(isolate);
  const auto value = CreateValue<std::int64_t>(scope, 42);
  const auto null = CreateValue<Nullable<std::int64_t>>(scope, std::nullopt);
  ASSERT_TRUE(value && null);
  EXPECT_EQ(info->IsInstance(scope, *value), true);
  EXPECT_EQ(info->IsInstance(scope, *null), false);
  EXPECT_EQ(nullable_info->IsInstance(scope, *null), true);
  EXPECT_EQ(nullable_info->IsAssignableFrom(*info), true);
  EXPECT_EQ(info->IsAssignableFrom(*nullable_info), false);
}

TEST_P(RuntimeReflectionTest, InheritedQueriesRespectOverridesOwnersAndInterfaceDispatch) {
  Load(R"(
interface Reader { read(): int; }
class Base {
  base: int = 10;

  #hidden: int = 1;

  static total: int = 3;
  read(): int { return 1; }
}
class Derived extends Base implements Reader {
  last: int = 20;
  override read(): int { return 2; }
}
export func answer(): int {
  const info = Reflect.typeInfo<Derived>();
  const base = Reflect.typeInfo<Base>();
  const object = Derived();
  if (!base.isAssignableFrom(info) || info.isAssignableFrom(base)) { return -1; }
  if (!base.isInstance(object) || !Reflect.typeInfo<Reader>().isInstance(object)) { return -2; }
  const fields = info.getFields(MemberQuery());
  if (fields.length != 2 || fields[0].name != 'base' || fields[1].name != 'last') { return -3; }
  if (fields[0].declaringType.id != base.id) { return -4; }
  if (info.getFields(MemberQuery(scope: MemberScope.Declared)).length != 1) { return -5; }
  if (info.getFields(MemberQuery(visibility: MemberVisibilityFilter.All)).length != 3) { return -6; }
  if (info.findMethod('read') != null) { return -7; }
  const declared = base.findMethod('read');
  const interfaceMethod = Reflect.typeInfo<Reader>().findMethod('read');
  if (declared == null || interfaceMethod == null) { return -8; }
  if (declared.invoke(object, CallArguments()) != 2) { return -9; }
  if (interfaceMethod.invoke(object, CallArguments()) != 2) { return -10; }
  return 42;
}
)",
       {
           test::SelectReflection("Base",
                                  {
                                      test::SelectMember(SelectionKind::Field, "base"),
                                      test::SelectMember(SelectionKind::Field, "#hidden"),
                                      test::SelectMember(SelectionKind::Field, "total"),
                                      test::SelectMember(SelectionKind::Method, "read"),
                                  }),
           test::SelectReflection("Derived", {test::SelectMember(SelectionKind::Field, "last")}),
           test::SelectReflection("Reader", {test::SelectMember(SelectionKind::Method, "read")}),
       });
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, ConstructorsValidateBeforeDefaultsAndPreserveNullAndUserExceptions) {
  Load(
      R"(
let defaults = 0;
let bodies = 0;
const expected = Error(message: 'original', code: 'Original');
func next(): int { defaults++; return 10; }
class Generated {
  required: int;
  nullable: string?;
  value: int = next();
  fail(): void { throw expected; }
  clear(): void { this.value = 0; }
}
class Explicit {
  value: int;
  constructor(value: int) { bodies++; this.value = value; }
}
export func answer(): int {
  const info = Reflect.typeInfo<Generated>();
  const foundCtor = info.getConstructor();
  if (foundCtor == null) { return -1; }
  const ctor: ConstructorInfo = foundCtor;
  const foundExplicitCtor = Reflect.typeInfo<Explicit>().getConstructor();
  if (foundExplicitCtor == null) { return -1; }
  const explicitCtor: ConstructorInfo = foundExplicitCtor;
  try { ctor.invoke(CallArguments()); return -2; }
  catch (error: Error) { if (error.code != 'TypeError') { return -3; } }
  try { ctor.invoke(CallArguments(items: [CallArgument(value: 42, name: 'required'),
      CallArgument(value: 2, name: 'nullable')])); return -4; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -5; } }
  if (defaults != 0 || bodies != 0) { return -6; }
  const createdObject = ctor.invoke(CallArguments(items: [CallArgument(value: 42, name: 'required'),
      CallArgument(value: null, name: 'nullable')]));
  if (!(createdObject is Generated)) { return -16; }
  const object: Generated = createdObject;
  if (defaults != 1) { return -7; }
  const foundValue = info.findField('value');
  if (foundValue == null) { return -100; }
  const value: FieldInfo<Generated> = foundValue;
  const foundNullable = info.findField('nullable');
  if (foundNullable == null) { return -100; }
  const nullable: FieldInfo<Generated> = foundNullable;
  const fail = info.findMethod('fail');
  if (fail == null) { return -100; }
  const foundClear = info.findMethod('clear');
  if (foundClear == null) { return -100; }
  const clear: MethodInfo<Generated> = foundClear;
  if (nullable.getValue(object) != null || value.getValue(object) != 10) { return -9; }
  try { fail.invoke(object, CallArguments()); return -10; }
  catch (error: Error) { if (error != expected) { return -11; } }
  if (clear.invoke(object, CallArguments()) != null || value.getValue(object) != 0) { return -12; }
  try { explicitCtor.invoke(CallArguments(items: [CallArgument(value: 42)])); return -13; }
  catch (error: Error) { if (error.code != 'TypeError') { return -14; } }
  const created = explicitCtor.invoke(CallArguments(items: [CallArgument(value: 42, name: 'value')]));
  if (!(created is Explicit)) { return -15; }
  const actual = created;
  if (bodies != 1 || actual.value != 42 || defaults != 1) { return -15; }
  const omitted = ctor.invoke(CallArguments(items: [CallArgument(value: 42, name: 'required')]));
  if (!(omitted is Generated) || nullable.getValue(omitted) != null || defaults != 2) { return -17; }
  return 42;
}
)",
      {
          test::SelectReflection("Generated",
                                 {
                                     test::SelectMember(SelectionKind::Constructor),
                                     test::SelectMember(SelectionKind::Field, "required"),
                                     test::SelectMember(SelectionKind::Field, "nullable"),
                                     test::SelectMember(SelectionKind::Field, "value"),
                                     test::SelectMember(SelectionKind::Method, "fail"),
                                     test::SelectMember(SelectionKind::Method, "clear"),
                                 }),
          test::SelectReflection("Explicit", {test::SelectMember(SelectionKind::Constructor)}),
      });
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, AsyncCallsReturnTheOriginalFutureWithItsPayloadContract) {
  Load(R"(
const source = Completer<int>();
const original = source.future;
class Worker {
  fetch(): Future<int> { return original; }
  async work(): Future<int> { return await original; }
}
async func main(): Future<int> {
  const info = Reflect.typeInfo<Worker>();
  const fetch = info.findMethod('fetch');
  const work = info.findMethod('work');
  if (fetch == null || work == null || fetch.isAsync || !work.isAsync) { return -1; }
  if (work.returnType.kind != TypeKind.Future || work.returnType.typeArguments[0].kind != TypeKind.Int) { return -2; }
  const object = Worker();
  const returned = fetch.invoke(object, CallArguments());
  if (!(returned is Future<int>)) { return -3; }
  if (returned != original) { return -3; }
  const pending = work.invoke(object, CallArguments());
  if (!(pending is Future<int>)) { return -4; }
  source.complete(42);
  return await pending;
}
)",
       {
           test::SelectReflection("Worker",
                                  {
                                      test::SelectMember(SelectionKind::Method, "fetch"),
                                      test::SelectMember(SelectionKind::Method, "work"),
                                  }),
       });
  ASSERT_FALSE(HasFatalFailure());
  auto result = test::StartFuture(instance());
  isolate().heap().Collect();
  const auto completed = test::AwaitInteger(result, isolate());
  ASSERT_TRUE(completed) << completed.error();
  EXPECT_EQ(*completed, 42);
}

TEST_P(RuntimeReflectionTest, RegisteredStandardStaticsRespectReadonlyFieldsAndBuiltinSignatures) {
  Load(R"(
export func answer(): int {
  const info = Reflect.typeInfo<Math>();
  const constant = info.findStaticField('PI');
  const foundSqrt = info.findStaticMethod('sqrt');
  if (foundSqrt == null) { return -100; }
  const sqrt: StaticMethodInfo = foundSqrt;
  if (constant == null || !info.isRegistered) { return -1; }
  if (constant.getValue() != Math.PI) { return -2; }
  try { constant.setValue(0.0); return -3; }
  catch (error: Error) { if (error.code != 'ReflectionAccessDenied') { return -4; } }
  if (sqrt.invoke(CallArguments(items: [CallArgument(value: 9.0)])) != 3.0) { return -5; }
  const integer = Reflect.typeInfo<int>();
  const foundParse = integer.findStaticMethod('parse');
  if (foundParse == null) { return -100; }
  const parse: StaticMethodInfo = foundParse;
  if (!integer.isRegistered) { return -6; }
  if (!parse.parameters[1].isOptional || parse.parameters[1].hasDefault) { return -7; }
  if (parse.invoke(CallArguments(items: [CallArgument(value: '2a'), CallArgument(value: 16, name: 'radix')])) != 42) { return -8; }
  if (!parse.parameters[1].type.isNullable) { return -9; }
  if (parse.invoke(CallArguments(items: [CallArgument(value: '42'), CallArgument(value: null)])) != 42) { return -10; }
  try { parse.invoke(CallArguments(items: [CallArgument(value: '42'), CallArgument(value: 1.5)])); return -11; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -12; } }
  const output = parse.invoke(CallArguments(items: [CallArgument(value: '42')]));
  if (output is int) { return output; }
  return -101;
}
)",
       {
           test::SelectReflection("Math",
                                  {
                                      test::SelectMember(SelectionKind::Field, "PI"),
                                      test::SelectMember(SelectionKind::Method, "sqrt"),
                                  },
                                  "builtin:Math"),
           test::SelectReflection("int", {test::SelectMember(SelectionKind::Method, "parse")},
                                  "builtin:int"),
       });
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, UnreachableProgramAndManagedDescriptorCyclesAreCollected) {
  Load(R"(
class Button extends Reflect { label: string = 'saved'; }
class Box { value: int = 42; [Button] read(): int { return this.value; } }
let saved: TypeInfo<Box>? = null;
let field: FieldInfo<Box>? = null;
let matches: MethodAttributeMatch<Button>[]? = null;
export func remember(): void {
  saved = Reflect.typeInfo<Box>();
  field = Reflect.typeInfo<Box>().findField('value');
  matches = Reflect.findMethods<Button>();
}
)",
       {
           test::SelectReflection("Box", {test::SelectMember(SelectionKind::Field, "value")}),
       });
  ASSERT_FALSE(HasFatalFailure());
  const auto result = test::Execute(instance(), "remember");
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_GT(isolate().heap().object_count(), 0U);
  ReleaseInstance();
  isolate().heap().Collect();
  EXPECT_EQ(isolate().heap().object_count(), 0U);
}

TEST_P(RuntimeReflectionTest, CachedLookupDescriptorsSurviveCollectionWithoutRetainingPrograms) {
  Load(R"(
[Reflect]
class Box { value: int = 42; }
const info = Reflect.typeInfo<Box>();
const module = info.module;
export func field(): FieldInfo<Box>? { return info.findField('value'); }
export func lookupType(): TypeInfo<dynamic>? {
  const owner = module;
  if (owner == null) { return null; }
  return Reflect.findType(owner, 'Box');
}
)");
  ASSERT_FALSE(HasFatalFailure());
  const auto field = test::Execute(instance(), "field");
  const auto type = test::Execute(instance(), "lookupType");
  ASSERT_TRUE(field.Succeeded() && type.Succeeded());
  ASSERT_TRUE(field.value.IsObject() && type.value.IsObject());
  isolate().heap().Collect();
  const auto repeated_field = test::Execute(instance(), "field");
  const auto repeated_type = test::Execute(instance(), "lookupType");
  ASSERT_TRUE(repeated_field.Succeeded() && repeated_type.Succeeded());
  EXPECT_EQ(repeated_field.value.AsObject(), field.value.AsObject());
  EXPECT_EQ(repeated_type.value.AsObject(), type.value.AsObject());
  ReleaseInstance();
  isolate().heap().Collect();
  EXPECT_EQ(isolate().heap().object_count(), 0U);
}

TEST_P(RuntimeReflectionTest, CachedLookupsKeepNamesQueriesAndGenericResultContractsDistinct) {
  Load(R"(
[Reflect]
class Box { value: int = 42; other: int = 1; }
const info = Reflect.typeInfo<Box>();
export func answer(): int {
  const first = info.findField('value');
  const missing = info.findField('missing');
  const second = info.findField('other');
  const repeated = info.findField('value');
  if (first == null || missing != null || second == null || repeated == null) { return -1; }
  if (first.name != 'value' || second.name != 'other' || repeated.name != 'value') { return -2; }
  if (info.findField('value') == null) { return -3; }
  if (info.findField('value', MemberQuery(visibility: MemberVisibilityFilter.Private)) != null) { return -4; }
  if (info.findField('value') == null) { return -5; }
  const module = info.module;
  if (module == null) { return -6; }
  const generic = Reflect.findType(module, 'Box');
  if (generic == null) { return -7; }
  const erased = generic.findField('value');
  if (erased == null) { return -8; }
  const object = Box();
  if (first.getValue(object) != 42 || erased.getValue(object) != 42) { return -9; }
  return 42;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, MetadataQueriesArePureAndAccessorFailuresRemainDistinct) {
  Load(
      R"(
let initialized = 0;
let setters = 0;
func next(): int { initialized++; return 42; }
class Box {
  static value: int = next();
  get readOnly(): int { return 1; }
  get omittedSetter(): int { return 2; }
  set omittedSetter(value: int): void { setters++; }
  set onlySetter(value: int): void { setters++; }
  get failing(): int { throw Error(message: 'getter failed', code: 'GetterFailure'); }
}
export func answer(): int {
  const info = Reflect.typeInfo<Box>();
  const fields = info.getStaticFields();
  const properties = info.getProperties();
  if (initialized != 0 || setters != 0) { return -1; }
  const field = info.findStaticField('value');
  if (field == null) { return -100; }
  if (field.getValue() != 42 || field.getValue() != 42 || initialized != 1) { return -2; }
  const omitted = info.findProperty('omittedSetter');
  if (omitted == null) { return -100; }
  if (omitted.canWrite || omitted.setter != null) { return -3; }
  try { omitted.setValue(Box(), 5); return -4; }
  catch (error: Error) { if (error.code != 'ReflectionUnavailable') { return -5; } }
  const readOnly = info.findProperty('readOnly');
  if (readOnly == null) { return -100; }
  try { readOnly.setValue(Box(), 5); return -6; }
  catch (error: Error) { if (error.code != 'TypeError') { return -7; } }
  const foundWriteOnly = info.findProperty('onlySetter');
  if (foundWriteOnly == null) { return -100; }
  const writeOnly: PropertyInfo<Box> = foundWriteOnly;
  try { writeOnly.getValue(Box()); return -8; }
  catch (error: Error) { if (error.code != 'TypeError') { return -9; } }
  try { writeOnly.setValue(Box(), 1.5); return -10; }
  catch (error: Error) { if (error.code != 'InvalidCast') { return -11; } }
  const failing = info.findProperty('failing');
  if (failing == null) { return -100; }
  try { failing.getValue(Box()); return -12; }
  catch (error: Error) { if (error.code != 'GetterFailure') { return -13; } }
  return initialized == 1 && setters == 0 ? 42 : -14;
}
)",
      {
          test::SelectReflection("Box",
                                 {
                                     test::SelectMember(SelectionKind::Field, "value"),
                                     test::SelectMember(SelectionKind::Getter, "readOnly"),
                                     test::SelectMember(SelectionKind::Getter, "omittedSetter"),
                                     test::SelectMember(SelectionKind::Setter, "onlySetter"),
                                     test::SelectMember(SelectionKind::Getter, "failing"),
                                 }),
      });
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, SourceAttributesRegisterMembersAndCopyMethodData) {
  Load(R"(
[AttributeUsage(allowMultiple: true)]
class Button extends Reflect { label: string = ''; }
class PrimaryButton extends Button { priority: int = 7; }
class Note extends Attribute {}
[Reflect]
class Whole {
  value: int = 1;

  #secret: int = 2;

  get amount(): int { return this.value; }

  set #amount(value: int): void { this.value = value; }

  [Note]
  plain(): int { return 3; }
}
class Counter {
  value: int = 0;
  [Button(label: 'first')]
  [Button(label: 'second')]
  reset(): int { this.value = 42; return this.value; }
  [PrimaryButton]
  static run(): int { return 42; }

  [Button(label: 'hidden')]
  #hidden(): int { return -1; }

  [Button(label: 'getter')]
  get amount(): int { return this.value; }
  [Note]
  ignored(): void {}
}
class Child extends Counter {}
export func answer(): int {
  const whole = Reflect.typeInfo<Whole>();
  if (!whole.isRegistered || whole.getFields().length != 1 || whole.getConstructor() == null) { return -1; }
  const amount = whole.findProperty('amount');
  if (amount == null) { return -100; }
  if (!amount.canRead || amount.canWrite || amount.setter != null) { return -2; }
  const counter = Reflect.findType('main.vela', 'Counter');
  if (counter == null) { return -100; }
  if (counter.findField('value') != null || counter.getConstructor() != null) { return -3; }
  const matches = Reflect.findMethods<Button>();
  if (matches.length != 3 || Reflect.findMethods<Reflect>().length != 3) { return -4; }
  if (Reflect.findMethods<Note>().length != 1 || Reflect.findMethods<AttributeUsage>().length != 0 || Reflect.typeInfo<Button>().isRegistered) { return -11; }
  if (counter.findMethod('ignored') != null) { return -12; }
  if (matches[0].method.name != 'reset' || matches[0].attribute.label != 'first' || matches[1].attribute.label != 'second') { return -5; }
  if (matches[2].method.name != 'run' || !matches[2].method.isStatic || !(matches[2].attribute is PrimaryButton)) { return -6; }
  const primary = matches[2].attribute;
  if (!(primary is PrimaryButton) || primary.priority != 7) { return -7; }
  if (Reflect.findMethods<Button>(module: 'missing.vela').length != 0 || Reflect.findMethods<Button>(module: 'main.vela').length != 3) { return -8; }
  matches[0].attribute.label = 'changed';
  const again = Reflect.findMethods<Button>(module: null);
  if (again[0].attribute.label != 'first' || again[1].attribute.label != 'second') { return -9; }
  const object = Counter();
  const reset = matches[0].instanceMethod;
  const run = matches[2].staticMethod;
  if (reset == null || run == null || matches[0].staticMethod != null || matches[2].instanceMethod != null) { return -13; }
  if (reset.invoke(object, CallArguments()) != 42 || object.value != 42) { return -10; }
  const output = run.invoke(CallArguments());
  if (output is int) { return output; }
  return -101;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, AttributeDataPreservesScalarTypesWithoutInitializationEffects) {
  Load(R"(
enum Color { Red, Blue }
let effects = 0;
func initialize(): int { effects++; return 1; }
class Data extends Reflect {
  static effect: int = initialize();
  count: int = -42;
  ratio: double = -1.5;
  enabled: bool = true;
  title: string = 'data';
  color: Color = Color.Blue;
  boxed: dynamic = Color.Red;
  optional: int? = null;
  empty: dynamic = null;
}
class Target {
  [Data]
  constructor() { effects++; }
  [Data]
  static run(): int { effects++; return 42; }
}
export func answer(): int {
  const matches = Reflect.findMethods<Data>();
  if (matches.length != 1 || effects != 0) { return -1; }
  const data = matches[0].attribute;
  if (data.count != -42 || data.ratio != -1.5 || !data.enabled || data.title != 'data') { return -2; }
  if (data.color != Color.Blue || !(data.boxed is Color) || data.boxed != Color.Red || data.optional != null || data.empty != null) { return -3; }
  data.count = 7;
  if (Reflect.findMethods<Data>()[0].attribute.count != -42 || effects != 0) { return -4; }
  const run = matches[0].staticMethod;
  if (run == null) { return -5; }
  const output = run.invoke(CallArguments());
  if (output is int) { return output; }
  return -101;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, AttributeDiscoveryUsesConcreteSpecializationsAndInterfaceSelectors) {
  Load(R"(
class Tag<T> extends Reflect { label: string = 'generic'; }
[Reflect]
class Box<T> {
  value: T;
  [Tag<T>]
  echo<U>(value: U): U { return value; }
}
interface Action {
  [Tag<string>(label: 'interface')]
  run(): int;
}
class Implementation implements Action { run(): int { return 42; } }
export func answer(): int {
  const box = Box<int>(value: 40);
  if (box.echo<int>(2) != 2) { return -1; }
  const generic = Reflect.findMethods<Tag<int>>();
  if (generic.length != 1 || generic[0].method.name != 'echo') { return -2; }
  const echo = generic[0].instanceMethod;
  if (echo == null || echo.typeArguments.length != 1) { return -5; }
  if (echo.invoke(box, CallArguments(items: [CallArgument(value: 42)])) != 42) { return -3; }
  const actions = Reflect.findMethods<Tag<string>>();
  if (actions.length != 1 || actions[0].method.declaringType.name != 'Action') { return -4; }
  const run = actions[0].instanceMethod;
  if (run == null) { return -6; }
  const output = run.invoke(Implementation(), CallArguments());
  if (output is int) { return output; }
  return -101;
}
)");
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

TEST_P(RuntimeReflectionTest, AttributeDiscoveryOrdersByDeclaringModuleAndDeduplicatesInheritance) {
  const std::array sources{
      frontend::SourceInput{
          .path = "main.vela",
          .text = R"(
import 'zeta' as z;
import 'alpha' as a;
import 'attributes' as tags;
class Child extends a.Target { override run(): int { return 0; } }
class Other extends a.Target {}
export func answer(): int {
  const matches = Reflect.findMethods<Reflect>();
  if (matches.length != 2 || matches[0].method.declaringType.module != 'alpha.vela' || matches[1].method.declaringType.module != 'zeta.vela') { return -1; }
  if (Reflect.findMethods<Reflect>(module: 'alpha.vela').length != 1) { return -2; }
  const tagged = Reflect.findMethods<tags.Tag>();
  if (tagged.length != 2 || tagged[0].attribute.label != 'alpha' || tagged[1].attribute.label != 'zeta' || tagged[0].attribute.kind != tags.Kind.Active) { return -3; }
  const run = matches[0].instanceMethod;
  if (run == null) { return -4; }
  const output = run.invoke(Other(), CallArguments());
  if (output is int) { return output; }
  return -101;
}
)",
      },
      frontend::SourceInput{
          .path = "zeta.vela",
          .text = "import 'attributes' as tags; export class Target { "
                  "[tags.Tag(label: 'zeta')] static run(): int { return 1; } }",
      },
      frontend::SourceInput{
          .path = "alpha.vela",
          .text = "import 'attributes' as tags; type Mark = tags.Tag; export class Target { "
                  "[Mark(label: 'alpha')] run(): int { return 42; } }",
      },
      frontend::SourceInput{
          .path = "attributes.vela",
          .text = "export enum Kind { Active } export class Tag extends Reflect "
                  "{ label: string = ''; kind: Kind = Kind.Active; }",
      },
  };
  LoadModules(sources);
  ASSERT_FALSE(HasFatalFailure());
  ExpectAnswer();
}

INSTANTIATE_TEST_SUITE_P(ReflectionTiers,
                         RuntimeReflectionTest,
                         ::testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));

}  // namespace
}  // namespace compiler::jit
}  // namespace vela
