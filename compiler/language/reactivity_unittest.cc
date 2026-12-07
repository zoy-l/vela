#include <algorithm>
#include <expected>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/test_support/checker_test_support.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/reactivity/context.h"

namespace vela::compiler {
namespace {

TEST(ReactiveScopeTest, CascadesInReverseRegistrationOrderAndCancelsPendingWatches) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
signal input = 0;
let order = '';
let updates = 0;
func main(): int {
  const owner: Reactive.scope<int> = Reactive.scope(() => {
    Reactive.onDispose(() => { order += 'a'; });
    const early = Reactive.scope<void>(() => {
      Reactive.onDispose(() => { order += 'd'; });
    });
    early.dispose();
    const child = Reactive.scope(() => {
      Reactive.onDispose(() => { order += 'b'; });
      const retained = Reactive.watch(input, (_value, _previous) => { updates++; });
      return 42;
    });
    Reactive.untrack(() => { Reactive.onDispose(() => { order += 'c'; }); });
    return child.value;
  });
  owner.onDispose(() => { order += 'e'; });
  Reactive.update(() => { input++; });
  owner.dispose();
  owner.dispose();
  try { owner.onDispose(() => {}); }
  catch (error: Error) {
    if (error.code == 'ReactiveScopeInactive' && order == 'decba' && updates == 0) {
      return owner.value;
    }
  }
  return -1;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectInteger(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveScopeTest, RollsBackFailedInitializationAndDrainsThrowingCleanups) {
  test::ExpectRunAnswer(R"(
func main(): int {
  let order = '';
  try {
    Reactive.scope<void>(() => {
      Reactive.onDispose(() => { order += 'a'; throw Error(message: 'cleanup'); });
      throw Error(message: 'initializer');
    });
  } catch (error: Error) {
    if (error.message != 'initializer') { return -1; }
  }
  const parent = Reactive.scope(() => {
    Reactive.onDispose(() => { order += 'b'; throw Error(message: 'later cleanup'); });
    return Reactive.scope<void>(() => {
      Reactive.onDispose(() => { order += 'c'; throw Error(message: 'dispose'); });
    });
  });
  const child = parent.value;
  try { parent.dispose(); }
  catch (error: Error) {
    if (error.message != 'dispose') { return -2; }
  }
  child.dispose();
  parent.dispose();
  try { Reactive.onDispose(() => {}); }
  catch (error: Error) {
    if (error.code == 'ReactiveScopeInactive' && order == 'acb') { return 42; }
  }
  return -3;
}
)");
}

TEST(ReactiveScopeTest, WatchEffectsCanMountChildrenUnderTheirOwner) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
signal input = 0;
let closed = 0;
let owner: Reactive.scope<void>? = null;
func main(): int {
  owner = Reactive.scope<void>(() => {
    const retained = Reactive.watch(input, (value, _previous) => {
      Reactive.scope<void>(() => {
        Reactive.onDispose(() => { closed = value; });
      });
    });
  });
  Reactive.update(() => { input = 42; });
  return 42;
}
func finish(): int {
  owner?.dispose();
  return closed;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectInteger(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  isolate.heap().Collect();
  test::ExpectInteger(*program.instance, test::kExpectedAnswer, "finish");
}

TEST(ReactiveScopeTest, WatchRegistrationFailsAfterItsEffectDisposesTheOwner) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
signal input = 0;
let owner: Reactive.scope<void>? = null;
let result = -1;
func main(): int {
  owner = Reactive.scope(() => {
    Reactive.watch(input, (_value, _previous) => {
      owner?.dispose();
      try {
        Reactive.watch(input, (_next, _before) => { result = -2; });
      } catch (error: Error) {
        if (error.code == 'ReactiveScopeInactive') { result = 42; }
      }
    });
  });
  Reactive.update(() => { input++; });
  return 42;
}
func verify(): int {
  Reactive.update(() => { input++; });
  return result;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectInteger(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, test::kExpectedAnswer, "verify");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveUntrackTest, IgnoresOuterDependenciesAndKeepsReadonlyAndExceptionBoundaries) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
signal tracked = 0;
signal ignored = 0;
computed nested: int = ignored * 2;
let subscription: WatchSubscription? = null;
let delivered = 0;
func main(): int {
  subscription = Reactive.watch((() => {
    try {
      Reactive.untrack<void>(() => {
        Reactive.update(() => { ignored++; });
      });
    } catch (error: Error) {
      if (error.code != 'ReactiveReadOnly') { throw error; }
    }
    return Reactive.untrack(() => nested) + tracked;
  })(), (value, _before) => { delivered = value; });
  Reactive.update(() => { ignored = 20; });
  return delivered == 0 ? 42 : -1;
}
func change(): int {
  Reactive.update(() => { tracked = 2; });
  return 42;
}
func verify(): int { return delivered; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectInteger(*program.instance);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  test::ExpectInteger(*program.instance, test::kExpectedAnswer, "change");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, test::kExpectedAnswer, "verify");
}

TEST(ReactiveReadTest, ConstructorInputsStayLazyAndForwardTheSameReader) {
  runtime::Isolate isolate;
  const auto compiled = test::CompileSource(R"(
class Text {
  value: Reactive.read<string>;
  render(): string { return this.value; }
}
class Button {
  label: Reactive.read<string>;
  render(): Text { return Text(value: this.label); }
}
func guarded(button: Button?): Reactive.read<string> {
  if (button == null) { return 'Hello'; }
  return button.render().value;
}
let reads = 0;
func describe(value: int): string { reads++; return 'Clicks: ${value}'; }
signal clicks = 1;
const button = Button(label: describe(clicks));
func label(): Reactive.read<string> { return button.label; }
func forwarded(): Reactive.read<string> { return guarded(button); }
func mount(input: Button?): Text {
  let current = input;
  if (current == null) { return Text(value: 'missing'); }
  const view = Text(value: current.label);
  current = null;
  return view;
}
func main(): int {
  const text = mount(button);
  if (reads != 0) { return -1; }
  Reactive.update(() => { clicks = 42; });
  if (text.render() != 'Clicks: 42' || reads != 1) { return -2; }
  print(text.value);
  const constant = Text(value: 'Hello');
  return constant.render() == 'Hello' && reads == 2 ? 42 : -3;
}
)",
                                            isolate);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  const auto original = test::Execute(*compiled.instance, "label");
  const auto forwarded = test::Execute(*compiled.instance, "forwarded");
  ASSERT_TRUE(original.Succeeded()) << original.message;
  ASSERT_TRUE(forwarded.Succeeded()) << forwarded.message;
  EXPECT_EQ(original.value.AsObject(), forwarded.value.AsObject());
  test::ExpectInteger(*compiled.instance);
}

TEST(ReactiveReadTest, SharesCapturedCellsAndUsesExistingWatchAndGenericCalls) {
  test::ExpectRunAnswer(R"(
let subscription: WatchSubscription? = null;
let delivered = 0;
class Model { signal value: int = 0; }
const model = Model();
func infer<T>(input: Reactive.read<T>): Reactive.read<T> { return input; }
func escape(): Reactive.read<int> {
  let offset = 1;
  let base = 0;
  const add = () => { offset += 2; };
  const read = infer(model.value + offset + base);
  add();
  base++;
  return read;
}
func main(): int {
  const read = escape();
  const observed = infer(read);
  const constant = infer(42);
  if (observed != 4 || constant != 42) { return -1; }
  subscription = Reactive.watch(observed, (value, previous) => { delivered = value + previous; });
  Reactive.update(() => { model.value = 34; });
  if (read != 38) { return -2; }
  return read + 4;
}
)");
}

TEST(ReactiveReadTest, ContextualLiteralOptionalPayloadAndExplicitFunctions) {
  test::ExpectRunAnswer(R"(
type Read<T> = Reactive.read<T>;
func take(read: Read<int[]>): int { return read.length; }
func noValue(): Reactive.read<int>? { return null; }
func maybeValue(): Reactive.read<int?> { return null; }
func main(): int {
  const absent = noValue();
  const read = maybeValue();
  const callback = () => 42;
  const nested: Reactive.read<() => int> = callback;
  let optional: Reactive.read<int?>? = null;
  optional = read;
  // 三种写法都检查句柄是否存在，read != null 检查载荷。
  if (absent != null || read != null || optional == null || null == optional ||
      optional is null || take([]) != 0) { return -1; }
  const cb: () => int = nested;
  return cb();
}
)");
}

TEST(ReactiveReadTest, GenericLiteralContextCapturesDeferredReceivers) {
  test::ExpectRunAnswer(R"(
class Model {
  signal value: int = 40;
  make<T>(value: T): Reactive.read<T> { return value; }
}
func first<T>(fallback: T, xs: Reactive.read<T>[]): T {
  return xs.length == 0 ? fallback : xs[0];
}
func make<T>(value: T): Reactive.read<T> { return value; }
func select(flag: bool, read: Reactive.read<int>): Reactive.read<int> {
  return match (flag) { true => read, false => make(42) };
}
func main(): int {
  const model = Model();
  const read: Reactive.read<int> = model.make(model.value);
  const mixed: Reactive.read<int> = match (true) { true => read, false => 0 };
  return first(0, [model.value]) + select(true, mixed) - 38;
}
)");
}

TEST(ReactiveReadTest, RejectsIncompatiblePayloadAndSuspendingReader) {
  test::ExpectRejectedCheck("func wrong(): Reactive.read<int> { return 'text'; }");
  test::ExpectRejectedCheck(R"(
async func wrong(): Future<Reactive.read<int>> { return await Future.value(42); }
)");
  test::ExpectRejectedCheck(R"(
func consume(reader: Reactive.read<int>): int { return reader; }
async func wrong(future: Future<Reactive.read<int>>): Future<Reactive.read<int>> {
  return consume(await future);
}
)");
}

TEST(ReactiveReadTest, RejectsDirectAndNestedWritesToAStructPayload) {
  const auto checked = frontend::CheckTestSource(R"(
struct Inner { value: int; }
struct Outer { inner: Inner; direct: int; }
func write(computedS: Reactive.read<Outer>): void {
  computedS.direct = 1;
  computedS.inner.value = 2;
  computedS.inner.value += 3;
  computedS.inner.value++;
}
)");
  EXPECT_FALSE(checked.Succeeded());
  EXPECT_EQ(std::ranges::count(checked.diagnostics, "cannot modify a field of a temporary struct value",
                              &frontend::Diagnostic::message),
            4) << frontend::DiagnosticsText(checked.diagnostics);
}

TEST(ReactiveReadTest, StructProjectionsCanWriteThroughReferencedObjectsAndArrayPlaces) {
  test::ExpectRunAnswer(R"(
class Counter { value: int; }
struct Outer { child: Counter; }
struct Point { x: int; }
func main(): int {
  const counter = Counter(value: 0);
  const outer: Reactive.read<Outer> = Outer(child: counter);
  const points = [Point(x: 0)];
  const array: Reactive.read<Point[]> = points;
  outer.child.value = 40;
  array[0].x = 1;
  array[0].x++;
  return counter.value + points[0].x;
}
)");
}

TEST(ReactiveReadTest, RestoresOuterNarrowingAndInvalidatesCapturedConditionAliases) {
  test::ExpectRunAnswer(R"(
func run(value: int?): int {
  let current = value;
  const present = current != null;
  if (present) {
    const read: Reactive.read<int> = (current ?? 0) + 1;
    const original: int = current;
    current = null;
    return original + read;
  }
  return -1;
}
func main(): int { return run(41); }
)");
  test::ExpectRejectedCheck(R"(
func run(value: int?): Reactive.read<int> {
  let current = value;
  const present = current != null;
  const read: Reactive.read<int> = present ? current + 1 : 0;
  current = null;
  return read;
}
)");
}

TEST(ReactiveReadTest, InferredBindingsKeepHandlesAndValueContextsReadAtUse) {
  test::ExpectRunAnswer(R"(
class Theme { const effects: int; }
class Model {
  signal theme = Theme(effects: 0);
  signal disabled = false;
  signal label: string? = null;
}
const model = Model();
let mounts = 0;
func useContext(): Reactive.read<Theme> { mounts++; return model.theme; }
func identity<T>(value: T): T { return value; }
func options(theme: Theme, disabled: bool): int {
  return disabled ? theme.effects : -1;
}
func readBound<T extends Reactive.read<int>>(source: T): int { return source; }
func keepBound<T extends Reactive.read<int>>(source: T): T { return source; }
func main(): int {
  const theme = identity(useContext());
  const disabled: Reactive.read<bool> = model.disabled;
  const enabled: Reactive.read<bool> = !disabled;
  const label: Reactive.read<string?> = model.label;
  const initial = theme.effects;
  const snapshot: string? = label;
  Reactive.update(() => {
    model.theme = Theme(effects: 42);
    model.disabled = true;
    model.label = 'ready';
  });
  if (mounts != 1 || initial != 0 || enabled || snapshot != null || label == null) {
    return -1;
  }
  const result: Reactive.read<int> = options(theme, disabled);
  return '${result}' == '42' ? readBound(keepBound(result)) : -2;
}
)");
}

TEST(ReactiveReadTest, CovarianceForwardsTheHandleAndSurvivesATypeCheck) {
  runtime::Isolate isolate;
  const auto compiled = test::CompileSource(R"(
class Base { const value: int; }
class PaintColor extends Base {}
class Box { const read: Reactive.read<PaintColor>; }
const box = Box(read: PaintColor(value: 42));
func precise(): Reactive.read<PaintColor> { return box.read; }
func widen(read: Reactive.read<Base?>): Reactive.read<Base?> { return read; }
func wide(): Reactive.read<Base?> { return widen(precise()); }
func main(): int {
  const erased: dynamic = box;
  const raw = erased.read;
  // 调用使用同一对象的 dynamic 别名，保留运行时类型检查。
  const untyped = raw;
  if (raw is (() => PaintColor) || !(raw is Reactive.read<Base?>)) { return -1; }
  const restored = raw as Reactive.read<Base?>;
  const snapshot: Base? = restored;
  try { untyped(); } catch (error: Error) { return snapshot?.value ?? -2; }
  return -3;
}
)",
                                            isolate);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  const auto precise = test::Execute(*compiled.instance, "precise");
  const auto wide = test::Execute(*compiled.instance, "wide");
  ASSERT_TRUE(precise.Succeeded()) << precise.message;
  ASSERT_TRUE(wide.Succeeded()) << wide.message;
  EXPECT_EQ(precise.value.AsObject(), wide.value.AsObject());
  test::ExpectInteger(*compiled.instance);
}

TEST(ReactiveReadTest, RejectsCallsAndNarrowingARepeatedPayloadRead) {
  test::ExpectRejectedCheck("func bad(min: Reactive.read<int>): int { return min(); }");
  test::ExpectRejectedCheck("func bad(cb: Reactive.read<() => void>): void { cb(); }");
  test::ExpectRejectedCheck(R"(
func bad(): Reactive.read<int> { return () => 42; }
)");
  test::ExpectRejectedCheck(R"(
func bad(label: Reactive.read<string?>): int {
  if (label != null) { return label.length; }
  return 0;
}
)");
}

TEST(ReactiveReadTest, FunctionEntriesRejectAReaderThatTheGetterEntryCanInvoke) {
  runtime::Isolate isolate;
  const auto compiled =
      test::CompileSource("func reader(): Reactive.read<int> { return 42; }", isolate);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  auto& instance = *compiled.instance;
  const auto read = test::Execute(instance, "reader");
  ASSERT_TRUE(read.Succeeded()) << read.message;

  runtime::NativeExecution execution(instance);
  const auto type_error = std::unexpected(ExecutionStatus::TypeError);
  EXPECT_EQ(runtime::ResolveNativeCallable(instance, read.value), type_error);
  EXPECT_EQ(runtime::InvokeNativeCallable(execution, read.value), type_error);
  EXPECT_EQ(runtime::NativeFutureCallbacks(instance).resolve(read.value), type_error);
  const auto payload = runtime::InvokeNativeGetter(execution, read.value);
  ASSERT_TRUE(payload.has_value());
  ASSERT_TRUE(payload->IsInteger());
  EXPECT_EQ(payload->AsInteger(), 42);
}

TEST(ReactiveReadTest, ConstantReadersAtCallSitesReuseTheirInstalledObjects) {
  runtime::Isolate isolate;
  const auto compiled = test::CompileSource(R"(
func input<T>(value: Reactive.read<T>): Reactive.read<T> { return value; }
func minimumReader(): Reactive.read<double> { return input(-0.0); }
func disabledReader(): Reactive.read<bool> { return input(false); }
func foldedReader(): Reactive.read<int> { const value = 6 * 7; return input(value); }
func main(): int {
  if (minimumReader() != 0.0 || disabledReader()) { return -1; }
  return foldedReader();
}
)",
                                            isolate);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  for (const auto* const entry : {"minimumReader", "disabledReader", "foldedReader"}) {
    const auto before = test::Execute(*compiled.instance, entry);
    const auto allocated = isolate.heap().allocated_bytes();
    const auto after = test::Execute(*compiled.instance, entry);
    ASSERT_TRUE(before.Succeeded()) << before.message;
    ASSERT_TRUE(after.Succeeded()) << after.message;
    EXPECT_EQ(before.value.AsObject(), after.value.AsObject());
    EXPECT_EQ(isolate.heap().allocated_bytes(), allocated);
  }
  test::ExpectInteger(*compiled.instance);
}

TEST(ReactiveComputedTest, GlobalGettersKeepDynamicReturnChecksAndSignalListInference) {
  runtime::Isolate isolate;
  const auto compiled = test::CompileSource(R"(
signal input: dynamic = 21;
signal items = [1, 2];
computed value: int = input;
func length(values: Reactive.list<int>): int { return values.length; }
func main(): int {
  const original = value;
  Reactive.update(() => { input = 'invalid'; });
  let rejected = 0;
  try { const ignored = value; } catch (error: Error) { rejected++; }
  return original + length(items) + rejected + 18;
}
)",
                                            isolate);
  ASSERT_TRUE(compiled.Succeeded()) << frontend::DiagnosticsText(compiled.diagnostics);
  ASSERT_EQ(compiled.diagnostics.size(), 1U);
  EXPECT_EQ(compiled.diagnostics.front().code, frontend::DiagnosticCode::ImplicitDynamicConversion);
  test::ExpectInteger(*compiled.instance);
}

TEST(ReactiveComputedTest, EnumReadsKeepTheirOrdinalAndDynamicIdentityAcrossUpdates) {
  test::ExpectRunAnswer(R"(
enum Action { close, confirm }
enum Other { close, confirm }
signal source: Action? = Action.confirm;
computed globalAction: Action? = source;
[Reflect]
class Model { computed action: Action? { return globalAction; } }
func main(): int {
  const model = Model();
  const erased: dynamic = model;
  const field = Reflect.typeInfo<Model>().findField('action');
  if (field == null) return -1;
  computed local: Action = model.action ?? Action.close;
  const read = () => local;
  if (read() != Action.confirm || globalAction != Action.confirm) return -2;
  const boxed = field.getValue(model);
  if (boxed is Other || !(boxed is Action) || (erased.action as Action) != Action.confirm) return -3;
  Reactive.update(() => { source = null; });
  if (model.action != null || erased.action != null || read() != Action.close) return -4;
  Reactive.update(() => { source = Action.close; });
  return globalAction == Action.close && model.action == Action.close && read() == Action.close ? 42 : -5;
}
)");
}

TEST(ReactiveUpdateTest, NestedCallbacksRestoreUpdateDepthAfterCaughtFailure) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
func main(): int {
  let value = 0;
  try {
    Reactive.update(() => {
      value = 20;
      Reactive.update(() => { value += 22; });
      throw Error(message: 'completed writes survive');
    });
  } catch (error: Error) {}
  return value;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded());
  const auto result = test::ExecuteInteger(*instance.instance);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, 42);
  EXPECT_EQ(isolate.reactivity().update_depth(), 0U);
  EXPECT_TRUE(isolate.native_control().CanPublish());
}

TEST(ReactiveSignalTest, LocalWritesRequireUpdateEvenWhenTheValueIsUnchanged) {
  test::ExpectRunAnswer(R"(
func apply(work: () => void): void { work(); }
func main(): int {
  signal count = 1;
  let rejected = 0;
  try { count = 1; } catch (error: Error) {
    if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
  }
  try { count = 100; } catch (error: Error) {
    if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
  }
  if (rejected != 2 || count != 1) { return -1; }
  const advance = () => { count += 40; };
  Reactive.update(() => { apply(advance); count++; });
  return count;
}
)");
}

TEST(ReactiveSignalTest, EscapingClosuresKeepOneSharedStorageIdentity) {
  test::ExpectRunAnswer(R"(
func make(): () => int {
  signal count = 0;
  return () => { Reactive.update(() => { count++; }); return count; };
}
func main(): int {
  const advance = make();
  return advance() + advance() + 39;
}
)");
}

TEST(ReactiveSignalTest, ClassInitializationDoesNotAuthorizeSubsequentConstructorWrites) {
  test::ExpectRunAnswer(R"(
class Counter {
  signal first: int;
  signal defaulted: int = 5;
  signal nullable: int?;
  rejected: int = 0;
  constructor(initial: int) {
    this.first = initial;
    try { this.defaulted = 100; } catch (error: Error) {
      if (error.code == 'ReactiveWriteOutsideUpdate') { this.rejected++; }
    }
    try { this.nullable = 100; } catch (error: Error) {
      if (error.code == 'ReactiveWriteOutsideUpdate') { this.rejected++; }
    }
    Reactive.update(() => { this.first++; this.defaulted++; });
  }
}
func main(): int {
  const counter = Counter(35);
  if (counter.rejected != 2 || counter.nullable != null) { return -1; }
  return counter.first + counter.defaulted;
}
)");
}

TEST(ReactiveSignalTest, FieldConstructorArgumentsChooseInitialValuesOnce) {
  test::ExpectRunAnswer(R"(
let initializations = 0;
func initial(): int { initializations++; return 0; }
class Counter { signal value: int = initial(); }
class Bound { signal value: int = initial(); constructor(this.value); }
func main(): int {
  const generated = Counter(value: 20);
  const bound = Bound(22);
  if (initializations != 0) { return -1; }
  return generated.value + bound.value;
}
)");
}

TEST(ReactiveSignalTest, StructProjectionWritesPublishTheRootValueAndPreserveSnapshots) {
  test::ExpectRunAnswer(R"(
struct Point { x: int; y: int; }
class Holder { signal point: Point = Point(x: 1, y: 2); }
func main(): int {
  const holder = Holder();
  const previous = holder.point;
  try { holder.point.x = 100; } catch (error: Error) {}
  if (holder.point.x != 1) { return -1; }
  Reactive.update(() => { holder.point.x = 20; holder.point.y = 22; });
  if (previous.x != 1 || previous.y != 2) { return -2; }
  return holder.point.x + holder.point.y;
}
)");
}

TEST(ReactiveSignalTest, CollectionPhaseRejectsNestedUpdateAndRestoresItsDepth) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
func main(): int {
  signal count = 0;
  Reactive.update(() => { count = 42; });
  return count;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded());
  {
    const auto collection = runtime::ReactiveReadScope::Collect(isolate.reactivity());
    const auto result = test::Execute(*instance.instance);
    EXPECT_EQ(result.status, ExecutionStatus::ReactiveReadOnly);
    EXPECT_EQ(isolate.reactivity().update_depth(), 0U);
  }
  EXPECT_TRUE(isolate.native_control().CanPublish());
}

TEST(ReactiveSignalTest, BorrowedStructMethodsKeepTheirReactiveRootAcrossProjectionsAndFailures) {
  test::ExpectRunAnswer(R"(
struct Point {
  x: int;
  y: int;
  advance(): void { this.x++; this.y++; }
  fail(): void { this.x++; throw Error(message: 'keep completed write'); }
}
struct Nested { point: Point; }
class Holder { signal value: Nested = Nested(point: Point(x: 1, y: 2)); }
func main(): int {
  const holder = Holder();
  signal local = Point(x: 1, y: 2);
  computed total: int = holder.value.point.x + local.x;
  if (total != 2) { return -1; }
  const snapshot = holder.value;
  let rejected = 0;
  try { holder.value.point.advance(); } catch (error: Error) {
    if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
  }
  try { local.advance(); } catch (error: Error) {
    if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
  }
  if (rejected != 2 || total != 2) { return -2; }
  Reactive.update(() => {
    holder.value.point.advance();
    local.advance();
    try { holder.value.point.fail(); } catch (error: Error) {}
  });
  if (snapshot.point.x != 1 || snapshot.point.y != 2 || total != 5) { return -3; }
  return holder.value.point.x == 3 && local.y == 3 ? 42 : -4;
}
)");
}

TEST(ReactiveSignalTest, DynamicAndReflectedFieldsUseTheSameObservationAndWriteBoundary) {
  test::ExpectRunAnswer(R"(
struct Prefix { x: int; y: int; }
[Reflect]
class Model {
  prefix: Prefix = Prefix(x: 1, y: 2);
  signal value: int = 1;
  computed doubled: int = this.value * 2;
}
func main(): int {
  const model = Model();
  const alias: dynamic = model;
  const field = Reflect.typeInfo<Model>().findField('value');
  const result = Reflect.typeInfo<Model>().findField('doubled');
  if (field == null || result == null) { return -1; }
  const valueField: FieldInfo<Model> = field;
  const resultField: FieldInfo<Model> = result;
  computed dynamicRead: int = (alias.value as int) * 2;
  computed reflectedRead: int = (valueField.getValue(model) as int) * 2;
  if (dynamicRead != 2 || reflectedRead != 2 || alias.doubled != 2) { return -2; }
  for (let index = 0; index < 3; index++) {
    let rejected = 0;
    try { alias.value = 100; } catch (error: Error) {
      if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
    }
    try { valueField.setValue(model, 100); } catch (error: Error) {
      if (error.code == 'ReactiveWriteOutsideUpdate') { rejected++; }
    }
    if (rejected != 2 || valueField.getValue(model) != 1 || resultField.getValue(model) != 2) { return -3; }
  }
  Reactive.update(() => { alias.value = 20; valueField.setValue(model, 21); });
  if (dynamicRead != 42 || reflectedRead != 42 || resultField.getValue(model) != 42) { return -4; }
  return alias.doubled as int;
}
)");
}

TEST(ReactiveSignalTest, SignedZeroInvalidatesCachesWhileRepeatedNaNsDoNot) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
func main(): int {
  signal zero = 0.0;
  signal nan = double.parse('NaN');
  Reactive.update(() => {
    zero = -0.0;
    zero = -0.0;
    nan = double.parse('NaN');
    nan = double.parse('NaN');
  });
  return 42;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded());
  const auto result = test::ExecuteInteger(*instance.instance);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, 42);
  EXPECT_EQ(isolate.reactivity().validation_epoch(), 1U);
  EXPECT_EQ(isolate.reactivity().source_owner_count(), 0U);
}

TEST(ReactiveSignalTest, ExplicitOrdinaryArrayPayloadsKeepTheirUntrackedContentBehavior) {
  test::ExpectRunAnswer(R"(
func main(): int {
  signal raw: int[] = [1];
  raw.push(2);
  const previous = raw;
  try { raw = [100]; } catch (error: Error) {}
  if (raw.length != 2 || raw[0] != 1) { return -1; }
  Reactive.update(() => { raw = [40, 2]; });
  if (previous.length != 2 || previous[0] != 1) { return -2; }
  return raw[0] + raw[1];
}
)");
}

TEST(ReactiveSignalTest, GenericNullableAndPrivateFieldsKeepTheirDeclarationQualifications) {
  test::ExpectRunAnswer(R"(
class Box<T> { signal value: T; constructor(this.value); }
class PrivateCounter {
  signal #value: int = 0;
  increment(): void { this.#value++; }
  get value(): int { return this.#value; }
}
func main(): int {
  const box = Box<int?>(null);
  const counter = PrivateCounter();
  try { box.value = 100; } catch (error: Error) {}
  try { counter.increment(); } catch (error: Error) {}
  if (box.value != null || counter.value != 0) { return -1; }
  Reactive.update(() => { box.value = 41; counter.increment(); });
  return (box.value ?? 0) + counter.value;
}
)");
}

TEST(ReactiveComputedTest, DormantReadsValidateRealDependenciesBeforeReexecutingTheBody) {
  test::ExpectRunAnswer(R"(
func main(): int {
  signal value = 1;
  signal unrelated = 0;
  let evaluations = 0;
  computed doubled: int { evaluations++; return value * 2; }
  if (doubled != 2 || doubled != 2 || evaluations != 1) { return -1; }
  Reactive.update(() => { unrelated++; });
  if (doubled != 2 || evaluations != 1) { return -2; }
  Reactive.update(() => { value = 21; });
  const answer = doubled;
  return answer == 42 && evaluations == 2 ? answer : -3;
}
)");
}

TEST(ReactiveComputedTest, ConditionalDependenciesReplaceTheirPreviousReadSet) {
  test::ExpectRunAnswer(R"(
func main(): int {
  signal chooseFirst = true;
  signal first = 1;
  signal second = 2;
  let evaluations = 0;
  computed selected: int { evaluations++; return chooseFirst ? first : second; }
  if (selected != 1 || evaluations != 1) { return -1; }
  Reactive.update(() => { first = 42; });
  if (selected != 42 || evaluations != 2) { return -2; }
  Reactive.update(() => { chooseFirst = false; });
  if (selected != 2 || evaluations != 3) { return -3; }
  Reactive.update(() => { first = 100; });
  if (selected != 2 || evaluations != 3) { return -4; }
  Reactive.update(() => { second = 42; });
  return selected == 42 && evaluations == 4 ? selected : -5;
}
)");
}

TEST(ReactiveComputedTest, OneSourceWriteRefreshesBothCachedValues) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
func main(): int {
  signal value = 20;
  computed first: int = value + 1;
  computed second: int = first * 2;
  if (second != 42) { return -1; }
  Reactive.update(() => { value = 21; });
  return second - 2;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded());
  test::ExpectAnswer(*instance.instance);
  EXPECT_EQ(isolate.reactivity().statistics().computed_evaluations, 4U);
}

TEST(ReactiveComputedTest, DiamondCachesAndExplicitBatchReadsConsumeIndependentVersions) {
  test::ExpectRunAnswer(R"(
func main(): int {
  signal source = 0;
  let leftCount = 0;
  let rightCount = 0;
  let totalCount = 0;
  computed left: int { leftCount++; return source + 1; }
  computed right: int { rightCount++; return source + 2; }
  computed total: int { totalCount++; return left + right; }
  if (total != 3 || total != 3) { return -1; }
  let valid = true;
  Reactive.update(() => {
    source = 1;
    valid = valid && total == 5;
    source = 0;
    valid = valid && total == 3;
  });
  return valid && leftCount == 3 && rightCount == 3 && totalCount == 3 ? 42 : -2;
}
)");
}

TEST(ReactiveComputedTest, FailuresAreCachedAndRetryAfterReadDependenciesChange) {
  test::ExpectRunAnswer(R"(
func main(): int {
  signal failing = true;
  signal value = 21;
  let evaluations = 0;
  computed answer: int {
    evaluations++;
    const input = value;
    if (failing) { throw Error(message: 'retry on input change'); }
    return input * 2;
  }
  try { print(answer); } catch (error: Error) {}
  try { print(answer); } catch (error: Error) {}
  if (evaluations != 1) { return -1; }
  Reactive.update(() => { value = 22; });
  try { print(answer); } catch (error: Error) {}
  if (evaluations != 2) { return -2; }
  Reactive.update(() => { failing = false; });
  if (answer != 44 || evaluations != 3) { return -3; }
  Reactive.update(() => { value = 21; });
  return answer == 42 && evaluations == 4 ? answer : -4;
}
)");
}

TEST(ReactiveComputedTest, CyclesAreCatchableAndAChangedConditionCanRecover) {
  runtime::Isolate isolate;
  const auto instance = test::CompileSource(R"(
func main(): int {
  signal recover = false;
  let invoke: () => int = () => 0;
  computed answer: int = recover ? 42 : invoke();
  invoke = () => answer;
  let caught = 0;
  try { print(answer); } catch (error: Error) {
    if (error.code == 'ReactiveCycle') { caught++; }
  }
  if (caught != 1) { return -1; }
  Reactive.update(() => { recover = true; });
  return answer;
}
)",
                                            isolate);
  ASSERT_TRUE(instance.Succeeded());
  const auto result = test::ExecuteInteger(*instance.instance);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, 42);
  isolate.heap().Collect();
  EXPECT_EQ(isolate.reactivity().source_owner_count(), 0U);
}

TEST(ReactiveComputedTest, ReadonlyBodiesRejectSignalWritesAndNestedUpdateCalls) {
  test::ExpectRunAnswer(R"(
func main(): int {
  signal value = 0;
  computed direct: int { value = 100; return value; }
  computed nested: int { Reactive.update(() => { value = 100; }); return value; }
  let rejected = 0;
  try { print(direct); } catch (error: Error) {
    if (error.code == 'ReactiveReadOnly') { rejected++; }
  }
  try { print(nested); } catch (error: Error) {
    if (error.code == 'ReactiveReadOnly') { rejected++; }
  }
  return rejected == 2 && value == 0 ? 42 : -1;
}
)");
}

TEST(ReactiveComputedTest, CyclicFailuresSettleAndRecoveryPublishesToEveryDownstream) {
  test::ExpectRunAnswer(R"(
func main(): int {
  signal recover = false;
  signal unrelated = 0;
  let calls = 0;
  let invoke: () => int = () => 0;
  computed first: int { calls++; return recover ? 20 : invoke(); }
  computed second: int = first + 22;
  computed downstream: int = second;
  invoke = () => second;
  try { print(downstream); } catch (error: Error) {}
  Reactive.update(() => { unrelated++; });
  try { print(downstream); } catch (error: Error) {}
  const settled = calls;
  Reactive.update(() => { unrelated++; });
  try { print(downstream); } catch (error: Error) {}
  if (calls != settled) { return -1; }
  Reactive.update(() => { recover = true; });
  if (second != 42) { return -2; }
  return downstream;
}
)");
}

TEST(ReactiveComputedTest, WarmDeepDependencyChainsUseIterativeValidation) {
  test::ExpectRunAnswer(R"(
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
func main(): int {
  const counter = Counter();
  const leaf = Node(child: null, counter: counter);
  let root = leaf;
  if (root.total != 1) { return -1; }
  for (let index = 1; index < 512; index++) {
    root = Node(child: root, counter: counter);
    if (root.total != index + 1) { return -2; }
  }
  signal unrelated = 0;
  Reactive.update(() => { unrelated++; });
  if (root.total != 512 || counter.value != 512) { return -3; }
  Reactive.update(() => { leaf.value = 2; });
  if (root.total != 513 || counter.value != 1024) { return -4; }
  return 42;
}
)");
}

TEST(ReactiveComputedTest, GenericInstanceComputationsKeepConcretePayloadsAndCaptures) {
  test::ExpectRunAnswer(R"(
class Box<T> {
  signal value: T;
  computed result = this.value;
  constructor(this.value);
}
class Outer<T> {
  box: Box<T>;
  computed result = this.box.result;
  constructor(this.box);
}
func main(): int {
  const box = Box<int>(1);
  const outer = Outer<int>(box);
  if (outer.result != 1) { return -1; }
  Reactive.update(() => { box.value = 42; });
  return outer.result;
}
)");
}

TEST(ReactiveComputedTest, InstanceBodiesKeepIndependentCachesAndPhysicalFieldOffsetsAcrossGc) {
  runtime::Isolate isolate;
  const auto instance = test::ReinstantiateSource(R"(
struct Point { x: int; y: int; }
class Model {
  prefix: Point = Point(x: 10, y: 20);
  computed snapshot: Point = Point(x: this.value, y: 2);
  signal value: int = 2;
  evaluations: int = 0;
  computed doubled: int { this.evaluations++; return this.value * 2; }
  computed expression = this.value * 2;
  tail: string = 'retained';
}
let retained: Model? = null;
func main(): int {
  const first = Model(value: 21);
  const second = Model(value: 1);
  retained = first;
  if (first.evaluations != 0) { return -1; }
  if (first.doubled != 42 || first.doubled != 42 || first.evaluations != 1) { return -2; }
  if (second.doubled != 2 || second.evaluations != 1) { return -3; }
  let copy = first.snapshot;
  copy.x = 100;
  if (first.snapshot.x != 21 || first.prefix.y != 20 || first.tail != 'retained') { return -4; }
  Reactive.update(() => { first.value = 20; });
  if (first.doubled != 40 || first.evaluations != 2 || second.evaluations != 1) { return -5; }
  return first.expression + second.doubled;
}
func later(): int {
  const current = retained;
  if (current == null) { return -1; }
  const target: Model = current;
  Reactive.update(() => { target.value = 21; });
  return target.doubled;
}
)",
                                                  isolate);
  ASSERT_TRUE(instance) << instance.error();
  const auto first = test::ExecuteInteger(**instance);
  ASSERT_TRUE(first) << first.error();
  EXPECT_EQ(*first, 42);
  isolate.heap().Collect();
  const auto later = test::Execute(**instance, "later");
  ASSERT_TRUE(later.Succeeded()) << later.message;
  EXPECT_EQ(later.value.AsInteger(), 42);
}

TEST(ReactiveTest, DormantStatisticsSeparateDependencyValidationFromActualEvaluation) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
class Model {
  signal value: int = 42;
  signal unrelated: int = 0;
  computed cached: int = this.value;
}
func main(): int {
  const model = Model();
  if (model.cached != 42) { return -1; }
  for (let index = 0; index < 32; index++) {
    Reactive.update(() => { model.unrelated++; });
    if (model.cached != 42 || model.cached != 42) { return -2; }
  }
  return model.cached;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  isolate.reactivity().ResetStatistics();
  test::ExpectAnswer(*program.instance);
  const auto statistics = isolate.reactivity().statistics();
  EXPECT_EQ(statistics.computed_evaluations, 1U);
  EXPECT_EQ(statistics.dependency_checks, 32U);
  EXPECT_EQ(statistics.watch_callback_attempts, 0U);
  EXPECT_EQ(isolate.reactivity().graph(), nullptr);
}

}  // namespace
}  // namespace vela::compiler
