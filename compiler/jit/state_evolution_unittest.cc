#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "compiler/development/source_session.h"
#include "compiler/jit/compiler.h"
#include "compiler/jit/test_support.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/host_root.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_function.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::compiler::jit {
namespace {

struct JitStateTest : public testing::TestWithParam<NativeCodeTier> {
  void SetUp() override {
    auto compiler = Compiler::Create();
    ASSERT_TRUE(compiler);
    compiler_ = std::move(*compiler);
  }

  std::expected<void, std::string> Update(std::string text) {
    const auto retained = isolate_.native_dispatch().RetainedDeclarations();
    return test::UpdateSource(*compiler_, source_, isolate_, std::move(text), GetParam(), retained);
  }

  runtime::NativeNamedEntry Entry(std::string_view name) {
    return *isolate_.native_dispatch().FindEntry("main.vela", name);
  }

  std::expected<runtime::HostRoot, ExecutionStatus> InvokeRooted(
      std::string_view name,
      std::span<const runtime::Value> arguments = {}) {
    return Entry(name).Invoke(arguments).and_then(
        [this](runtime::Value value) { return runtime::HostRoot::Create(isolate_, value); });
  }

  std::unique_ptr<Compiler> compiler_;
  SourceSession source_{"main.vela"};
  runtime::Isolate isolate_{1};
};

bool IsConstructing(runtime::NativeContext& context) noexcept {
  return context.isolate().native_control().IsInitializing();
}

std::int64_t StopConstruction(runtime::NativeContext& context) noexcept {
  auto& control = context.isolate().native_control();
  EXPECT_TRUE(control.IsInitializing());
  control.RequestStop();
  return 0;
}

std::int64_t FreezeMapHeap(runtime::NativeContext& context) noexcept {
  auto& heap = context.isolate().heap();
  heap.SetAllocationLimit(heap.allocated_bytes());
  return 1;
}

TEST_P(JitStateTest, ParameterDefaultsFollowPublicationsWhileCapturedMethodsKeepTheirVersion) {
  const std::string common =
      "const value = Counter(); const bound: () => int = value.read; "
      "export func current(): int { return value.read(); } "
      "export func captured(): int { return bound(); } ";
  auto update = Update("class Counter { read(value: int = 10): int { return value; } } " + common);
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("captured"), 10));
  update = Update("class Counter { read(value: int = 32): int { return value; } } " + common);
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("current"), 32));
  ASSERT_TRUE(test::ReturnsInteger(Entry("captured"), 10));
}

TEST_P(JitStateTest, OmittedNullFieldsFinishInitializationBeforeTheirDefaultsChange) {
  const std::string common =
      "func make(): Node { return Node(); } "
      "const direct = Node(); const factory = make; const indirect = factory(); "
      "export func initialize(): int { return direct != indirect ? 42 : 0; } "
      "export func read(): int { return direct.note == null && indirect.note == null ? 42 : 0; } ";
  auto update = Update("class Node { note: string?; } " + common);
  ASSERT_TRUE(update) << update.error();
  // 不读取字段就发布新缺省值，验证已有对象的 null 已经完成初始化。
  EXPECT_TRUE(test::ReturnsInteger(Entry("initialize"), 42));
  update = Update("class Node { note: string? = 'changed'; } " + common +
                  "export func fresh(): int { return Node().note == 'changed' ? 42 : 0; }");
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  EXPECT_TRUE(test::ReturnsInteger(Entry("fresh"), 42));
}

TEST_P(JitStateTest, AddedNullableFieldsInitializeRetainedInstancesAndOldFactoriesToNull) {
  const std::string common =
      "func make(): Node { return Node(value: 42); } "
      "const factory = make; const kept = Node(value: 42); ";
  auto update = Update("class Node { value: int; } " + common +
                       "export func read(): int { return kept.value; }");
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  update = Update("class Node { value: int; note: string?; } " + common + R"(
export func read(): int {
  const previous = factory();
  const fresh = Node(value: 42);
  return kept.note == null && previous.note == null && fresh.note == null ? kept.value : 0;
}
)");
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
}

TEST_P(JitStateTest, EmbeddedStructFieldsStayFlatAcrossReorderAdditionAndRemoval) {
  const std::string position = "struct Position { x: int; y: int; name: string; } ";
  const std::string common = R"(
const kept = Holder(first: 1, position: Position(x: 20, y: 22, name: 'kept'.toUpperCase()), last: 2);
export func object(): Holder { return kept; }
export func read(): int {
  kept.position.x += 1;
  kept.position.x -= 1;
  return kept.position.name == 'KEPT' ? kept.position.x + kept.position.y : 0;
}

)";
  auto update =
      Update(position + "class Holder { first: int; position: Position; last: int; } " + common);
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  const auto root = InvokeRooted("object");
  ASSERT_TRUE(root) << ExecutionStatusName(root.error());
  EXPECT_EQ(runtime::Heap::ClassOf(*root->value().AsObject())->field_count(), 5U);
  update = Update(position +
                  "class Holder { last: int; extra: Position?; position: Position; first: int; } " +
                  common + "export func check(): int { return kept.extra == null ? read() : 0; }");
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  EXPECT_TRUE(test::ReturnsInteger(Entry("check"), 42));
  EXPECT_EQ(runtime::Heap::ClassOf(*root->value().AsObject())->field_count(), 9U);
  update =
      Update(position + "class Holder { last: int; position: Position; first: int; } " + common);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
}

TEST_P(JitStateTest, MutableStructMethodsKeepGlobalFieldAndArrayLocationsAcrossReentry) {
  const std::string common = R"(
class Stop {}
struct Counter {
  value: int;
  text: string;
  advance(observe: () => void): void {
    this.text = 'kept'.toUpperCase();
    this.value++;
    observe();
    this.value++;
  }
  fail(): void { this.text = 'thrown'.toUpperCase(); this.value++; throw Stop(); }
}
struct Pair { counter: Counter; other: int; }
class Holder { before: int; pair: Pair; after: int; }
let global = Pair(counter: Counter(value: 1, text: ''), other: 0);
const holder = Holder(before: 1, pair: global, after: 2);
const items = [global];
export func answer(): int {
  if (holder.pair.counter.value != 1 || items[0].counter.value != 1) { return -1; }
  global.counter.advance(() => {
    global = Pair(counter: Counter(value: 20, text: 'replacement'), other: 2);
  });
  holder.pair.counter.advance(() => { holder.pair.other = holder.pair.counter.value; });
  items[0].counter.advance(() => {
    items[0].other = items[0].counter.value;
    for (let i = 0; i < 100; i++) { items.push(global); }
  });
  try { holder.pair.counter.fail(); } catch (error: dynamic) {}
  for (let i = 0; i < 40; i++) { const garbage = 'temporary:${i}'.toUpperCase(); }
  if (global.counter.value != 21) { return -100 - global.counter.value; }
  if (global.other != 2) { return -200 - global.other; }
  if (global.counter.text != 'replacement') { return -300; }
  if (holder.pair.counter.value != 4) { return -400 - holder.pair.counter.value; }
  if (holder.pair.counter.text != 'THROWN') { return -500; }
  if (holder.pair.other != 2) { return -600 - holder.pair.other; }
  if (items[0].counter.value != 3) { return -700 - items[0].counter.value; }
  if (items[0].counter.text != 'KEPT') { return -800; }
  if (items[0].other != 2) { return -900 - items[0].other; }
  if (holder.before != 1 || holder.after != 2) { return -4; }
  return 42;
}
)";
  const auto update = Update(common);
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("answer"), 42));
}

TEST_P(JitStateTest, UnifiedConstructorsBindInheritedFieldsAndForwardParameterPresence) {
  const auto update = Update(R"(
let calls = 0;
func initial(): int { calls++; return 40; }
class FieldBase { value: int = initial(); }
class FieldChild extends FieldBase { bonus: int = 2; constructor {} }
class Forwarded extends FieldBase { bonus: int = 2; constructor(super.value, this.bonus); }
class ValueBase { value: int; constructor(initial: int = initial()) { this.value = initial; } }
class Mixed extends ValueBase { bonus: int = 2; constructor {} }
class Leaf extends Mixed { extra: int = 0; }
export func answer(): int {
  const a = FieldChild(value: 40);
  const b = Forwarded();
  const c = Leaf();
  const d = Leaf(initial: 41, bonus: 1);
  const make: () => Forwarded = Forwarded;
  const e = make();
  const f = JSON.parse<Leaf>('{"initial":40}');
  return calls == 3 && a.value + a.bonus == 42 && b.value + b.bonus == 42 &&
         c.value + c.bonus == 42 && d.value + d.bonus == 42 && e.value + e.bonus == 42
             ? f.value + f.bonus : 0;
}
)");
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("answer"), 42));
}

TEST_P(JitStateTest, StructConstructorsReturnValuesBeforeAndAfterBodyPublication) {
  const std::string common = R"(
const kept = Position();
export func read(): int { return kept.x + kept.y + kept.z; }
export func fresh(): int { const value = Position(); return value.x + value.y + value.z; }
)";
  auto update = Update(
      "struct Position { x: int = 10; y: int = 20; z: int = 0; "
      "constructor(extra: int = 12) { this.z = extra; } } " +
      common);
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  update = Update(
      "struct Position { x: int = 10; y: int = 20; z: int = 0; "
      "constructor(extra: int = 12) { this.z = extra + 1; } } " +
      common);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  EXPECT_TRUE(test::ReturnsInteger(Entry("fresh"), 43));
}

TEST_P(JitStateTest, DeferredPrivateConstFieldsKeepConstructionProofsAcrossPublications) {
  const std::string shared = R"(
class Base { value: int = 40; }
class Child extends Base {

  const #header: int;

  constructor { this.#header = this.value; }
  read(): int { return this.#header; }
}
const kept = Child(value: 42);
export func stored(): int { return kept.read(); }
export func fresh(): int { return Child(value: 42).read(); }
)";
  auto update = Update(shared);
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("stored"), 42));
  update = Update(shared + "export func revision(): int { return 2; }");
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("stored"), 42));
  EXPECT_TRUE(test::ReturnsInteger(Entry("fresh"), 42));
}

TEST_P(JitStateTest, ChangingFieldMutabilityRequiresReload) {
  const std::string shared =
      "const kept = Counter(value: 42); export func read(): int { return kept.value; }";
  auto update = Update("class Counter { value: int; } " + shared);
  ASSERT_TRUE(update) << update.error();
  update = Update("class Counter { const value: int; } " + shared);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("field mutability changed"), std::string::npos);
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
}

TEST_P(JitStateTest, StructLayoutChangesRequireReloadWithoutChangingRetainedData) {
  const std::string shared =
      "const kept = [Point(x: 40, y: 2)]; "
      "export func read(): int { return kept[0].x == 40 && kept[0].y == 2 ? 42 : 0; } ";
  auto update = Update("struct Point { x: int; y: int; } " + shared);
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  const auto revision = isolate_.native_dispatch().revision();
  for (const auto* declaration : {
           "struct Point { x: int; y: int; z: int = 0; } ",
           "struct Point { y: int; x: int; } ",
           "struct Point { x: int?; y: int; } ",
           "class Point { x: int; y: int; } ",
       }) {
    update = Update(declaration + shared);
    ASSERT_FALSE(update);
    EXPECT_NE(update.error().find("Reload is required"), std::string::npos) << update.error();
    EXPECT_EQ(isolate_.native_dispatch().revision(), revision);
    isolate_.heap().Collect();
    EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  }
}

TEST_P(JitStateTest, StructMethodsReloadWhileArraysKeepTheirCanonicalLayout) {
  const std::string shared =
      "const kept = [Point(x: 40, y: 2)]; "
      "export func read(): int { return kept[0].read(); } "
      "export func make(): Point[] { return [Point(x: 40, y: 2)]; } ";
  auto update =
      Update("struct Point { x: int; y: int; read(): int { return this.x + this.y; } } " + shared);
  ASSERT_TRUE(update) << update.error();
  const auto retained = InvokeRooted("make");
  ASSERT_TRUE(retained) << ExecutionStatusName(retained.error());
  const auto* layout = runtime::Heap::ArrayTypeOf(*retained->value().AsObject());
  const auto* value_layout = layout->value_layout;
  ASSERT_NE(value_layout, nullptr);
  EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 42));
  for (int revision = 0; revision < 3; ++revision) {
    update = Update(
        "struct Point { x: int; y: int; read(): int { return this.x + this.y + 1; } } " + shared);
    ASSERT_TRUE(update) << update.error();
    isolate_.heap().Collect();
    EXPECT_TRUE(test::ReturnsInteger(Entry("read"), 43));
    const auto fresh = Entry("make").Invoke({});
    ASSERT_TRUE(fresh);
    EXPECT_EQ(runtime::Heap::ArrayTypeOf(*fresh->AsObject()), layout);
    EXPECT_EQ(value_layout->value_layout().size(), 2 * sizeof(std::int64_t));
    const auto first = isolate_.heap().GetElement(*retained->value().AsObject(), 0);
    ASSERT_TRUE(first);
    EXPECT_EQ(runtime::Heap::LoadField(*first->AsObject(), 0).AsInteger(), 40);
  }
}

TEST_P(JitStateTest, MapLiteralAllocationAndInsertionFailuresStopWithoutPublishingPartialMaps) {
  ASSERT_TRUE(isolate_.RegisterNative(runtime::NativeFunction::Bind<FreezeMapHeap>("freeze")));
  const auto update = Update(R"(
external func freeze(): int;
let calls = 0;
func key(): int { calls++; return 1; }
func item(): int { calls++; return 42; }
export func allocate(): int { const map = [key(): item()]; return map.size; }
export func insert(): int {
  // 前八项使用内联表，第九项在值表达式求值后首次扩容。
  const map = [0: 0, 2: 2, 3: 3, 4: 4, 5: 5, 6: 6, 7: 7, 8: 8,
    freeze(): item(), key(): item()];
  return map.size;
}
export func count(): int { return calls; }
)");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 0));
  auto& heap = isolate_.heap();
  heap.Collect();
  const auto baseline = heap.allocated_bytes();
  heap.SetAllocationLimit(baseline);
  const auto allocation = Entry("allocate").Invoke({});
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  ASSERT_FALSE(allocation);
  EXPECT_EQ(allocation.error(), ExecutionStatus::OutOfMemory);
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 0));
  const auto insertion = Entry("insert").Invoke({});
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  ASSERT_FALSE(insertion);
  EXPECT_EQ(insertion.error(), ExecutionStatus::OutOfMemory);
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 1));
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), baseline);
}

TEST_P(JitStateTest, MapLiteralContinuationsKeepTheirEntriesAndGlobalsAcrossReload) {
  const std::string common =
      "const ready = Completer<int>(); let calls = 0; "
      "func key(): string { calls++; return 'answer'; } "
      "const global = [key(): 7]; "
      "export func count(): int { return calls; } "
      "export func stored(): int { return global.get('answer') ?? 0; } "
      "export func release(): void { ready.complete(40); } ";
  auto update = Update(common +
                       "export async func start(): Future<int> { "
                       "const map = [key(): await ready.future, 'extra': 2]; "
                       "return (map.get('answer') ?? 0) + (map.get('extra') ?? 0); }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("stored"), 7));
  const auto pending_storage = InvokeRooted("start");
  ASSERT_TRUE(pending_storage) << ExecutionStatusName(pending_storage.error());
  const auto& pending = *pending_storage;
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 2));
  update = Update(common +
                  "export async func start(): Future<int> { "
                  "const map = ['new': 100]; return map.get('new') ?? 0; }");
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(Entry("release").Invoke({}));
  EXPECT_TRUE(test::CompletesWithInteger(isolate_, pending.value(), 42));
  {
    const auto invoked = Entry("start").Invoke({});
    ASSERT_TRUE(invoked) << ExecutionStatusName(invoked.error());
    EXPECT_TRUE(test::CompletesWithInteger(isolate_, *invoked, 100));
  }
  ASSERT_TRUE(test::ReturnsInteger(Entry("stored"), 7));
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 2));
}

TEST_P(JitStateTest, ParentExpansionAndReorderingKeepIdentitySlotsAndOldReaders) {
  const std::string common =
      "export func make(): Child { return Child(); } "
      "const keys = Map<Child, int>(); "
      "export func keep(value: Child): void { keys.set(value, 9); } "
      "export func key(value: Child): int { return keys.get(value) ?? 0; } ";
  auto update = Update(
      "class Base { left: int = 40; } "
      "class Child extends Base { right: int = 2; } " +
      common + "export func read(value: Child): int { return value.left + value.right; }");
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  const auto* address = object.value().AsObject();
  const auto* old_layout = runtime::Heap::ClassOf(*address);
  const auto old_fields = old_layout->field_declarations();
  const auto left = old_layout->FieldIndex(old_fields.front());
  const auto old_reader = Entry("read").Capture();
  ASSERT_TRUE(old_reader);
  const std::array arguments{object.value()};
  ASSERT_TRUE(Entry("keep").Invoke(arguments));
  update = Update(
      "class Base { added: int = 7; left: int = 100; } "
      "class Child extends Base { right: int = 20; } " +
      common +
      "export func read(value: Child): int { return value.left + value.right + value.added; }");
  ASSERT_TRUE(update) << update.error();
  EXPECT_EQ(object.value().AsObject(), address);
  const auto* layout = runtime::Heap::ClassOf(*address);
  EXPECT_EQ(layout->storage(), runtime::ClassStorage::Reloadable);
  EXPECT_EQ(layout->FieldIndex(old_fields.front()), left);
  ASSERT_TRUE(test::ReturnsInteger(old_reader->Invoke(arguments), 42));
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 49, arguments));
  ASSERT_TRUE(test::ReturnsInteger(Entry("key"), 9, arguments));
  isolate_.heap().Collect();
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 49, arguments));
}

TEST_P(JitStateTest, ClassCallsFollowAddedAndRemovedOverridesWhileMethodValuesKeepVersions) {
  const std::string base =
      "class Base { read(): int { return 40; } "
      "forward(): int { return this.read(); } } ";
  const std::string entries =
      "export func make(): Base { return Child(); } "
      "export func call(value: Base): int { return value.forward(); } "
      "export func bind(value: Base): () => int { return value.read; } "
      "export func invoke(callback: () => int): int { return callback(); } ";
  auto update = Update(base + "class Child extends Base {} " + entries);
  ASSERT_TRUE(update) << update.error();
  const auto receiver = InvokeRooted("make");
  ASSERT_TRUE(receiver) << ExecutionStatusName(receiver.error());
  const std::array arguments{receiver->value()};
  const auto old_call = Entry("call").Capture();
  ASSERT_TRUE(old_call);
  const auto old_bound = InvokeRooted("bind", arguments);
  ASSERT_TRUE(old_bound) << ExecutionStatusName(old_bound.error());
  update =
      Update(base + "class Child extends Base { override read(): int { return 42; } } " + entries);
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(old_call->Invoke(arguments), 42));
  ASSERT_TRUE(test::ReturnsInteger(Entry("call"), 42, arguments));
  const std::array old_callback{old_bound->value()};
  ASSERT_TRUE(test::ReturnsInteger(Entry("invoke"), 40, old_callback));
  const auto new_bound = InvokeRooted("bind", arguments);
  ASSERT_TRUE(new_bound) << ExecutionStatusName(new_bound.error());
  update = Update(base + "class Child extends Base {} " + entries);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(test::ReturnsInteger(old_call->Invoke(arguments), 40));
  const std::array new_callback{new_bound->value()};
  ASSERT_TRUE(test::ReturnsInteger(Entry("invoke"), 42, new_callback));
}

TEST_P(JitStateTest, GuardedVirtualLoopsFollowEditedBodiesAndNewOverrides) {
  const std::string entries =
      "const object = Counter(); const child = Child(); "
      "export func direct(): int { let sum = 0; "
      "for (let i = 0; i < 4; i++) { sum += object.step(i); } return sum; } "
      "export func derived(): int { let sum = 0; "
      "for (let i = 0; i < 4; i++) { sum += child.step(i); } return sum; } ";
  const std::string initial =
      "class Counter { value: int = 0; "
      "step(value: int): int { this.value = value; return this.value + 1; } } ";
  auto update = Update(initial + "class Child extends Counter {} " + entries);
  ASSERT_TRUE(update) << update.error();
  const auto old_direct = Entry("direct").Capture();
  const auto old_derived = Entry("derived").Capture();
  ASSERT_TRUE(old_direct);
  ASSERT_TRUE(old_derived);
  ASSERT_TRUE(test::ReturnsInteger(old_direct->Invoke({}), 10));
  ASSERT_TRUE(test::ReturnsInteger(old_derived->Invoke({}), 10));
  const std::string changed =
      "class Counter { value: int = 0; "
      "step(value: int): int { this.value = value; return this.value + 2; } } ";
  update = Update(changed +
                  "class Child extends Counter { override step(value: int): int { "
                  "this.value = value; return this.value + 3; } } " +
                  entries);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(test::ReturnsInteger(old_direct->Invoke({}), 14));
  ASSERT_TRUE(test::ReturnsInteger(Entry("direct"), 14));
  ASSERT_TRUE(test::ReturnsInteger(old_derived->Invoke({}), 18));
  ASSERT_TRUE(test::ReturnsInteger(Entry("derived"), 18));
  update = Update(changed + "class Child extends Counter {} " + entries);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(test::ReturnsInteger(old_derived->Invoke({}), 14));
  ASSERT_TRUE(test::ReturnsInteger(Entry("derived"), 14));
}

TEST_P(JitStateTest, GuardedVirtualLoopsPreserveDefaultsAcrossPublication) {
  const std::string entries =
      "const object = Counter(); export func direct(): int { let sum = 0; "
      "for (let i = 0; i < 4; i++) { sum += object.step(value: i); "
      "sum += object.step(); } return sum; } ";
  auto update = Update(
      "class Counter { value: int = 0; "
      "step(value: int = 1): int { this.value = value; return this.value; } } " +
      entries);
  ASSERT_TRUE(update) << update.error();
  const auto retained = Entry("direct").Capture();
  ASSERT_TRUE(retained);
  ASSERT_TRUE(test::ReturnsInteger(retained->Invoke({}), 10));
  update = Update(
      "class Counter { value: int = 0; "
      "step(value: int = 2): int { this.value = value; return this.value + 1; } } " +
      entries);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(test::ReturnsInteger(retained->Invoke({}), 22));
  ASSERT_TRUE(test::ReturnsInteger(Entry("direct"), 22));
}

TEST_P(JitStateTest, GuardedVirtualLoopsInitializeNewFieldsWithoutReplayingWrites) {
  const std::string prefix =
      "let defaults = 0; func next(): int { defaults++; return 7; } "
      "class Counter { value: int = 0; ";
  const std::string entries =
      "} const receiver = Counter(); export func run(includeAdded: bool): int { let sum = 0; "
      "for (let i = 0; i < 4; i++) { sum += receiver.read(includeAdded); } return sum; } "
      "export func state(): int { return receiver.value * 10 + defaults; } ";
  auto update = Update(
      prefix + "read(includeAdded: bool): int { this.value++; return this.value; } " + entries);
  ASSERT_TRUE(update) << update.error();
  const std::array cold{runtime::Value::Boolean(false)};
  ASSERT_TRUE(test::ReturnsInteger(Entry("run"), 10, cold));
  update = Update(prefix +
                  "added: int = next(); read(includeAdded: bool): int { this.value++; "
                  "return includeAdded ? this.value + this.added : this.value; } " +
                  entries);
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("run"), 26, cold));
  ASSERT_TRUE(test::ReturnsInteger(Entry("state"), 80));
  const std::array hot{runtime::Value::Boolean(true)};
  ASSERT_TRUE(test::ReturnsInteger(Entry("run"), 70, hot));
  ASSERT_TRUE(test::ReturnsInteger(Entry("state"), 121));
  EXPECT_EQ(isolate_.native_control().state().initializations, 0U);
}

TEST_P(JitStateTest, RetainedClassSelectorsRestoreGenericOverrideSpecializations) {
  const std::string entries =
      "export func make(): Base<int> { return Child<int>(); } "
      "export func call(value: Base<int>): int { "
      "const bound: (string) => int = value.read; return value.read<int>(0) + bound(''); } ";
  auto update = Update(
      "class Base<T> { read<U>(value: U): int { return 0; } } "
      "class Child<T> extends Base<T> { override read<V>(value: V): int { return 21; } } " +
      entries);
  ASSERT_TRUE(update) << update.error();
  const auto receiver = InvokeRooted("make");
  ASSERT_TRUE(receiver) << ExecutionStatusName(receiver.error());
  const std::array arguments{receiver->value()};
  const auto old_call = Entry("call").Capture();
  ASSERT_TRUE(old_call);
  ASSERT_TRUE(test::ReturnsInteger(old_call->Invoke(arguments), 42));
  update = Update(
      "class Base<A> { read<B>(value: B): int { return 0; } } "
      "class Child<C> extends Base<C> { override read<D>(value: D): int { return 22; } } "
      "export func make(): Base<int> { return Child<int>(); }");
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(test::ReturnsInteger(old_call->Invoke(arguments), 44));
}

TEST_P(JitStateTest, SuspendedVirtualMethodsKeepTheirSelectedImplementationVersion) {
  const std::string prefix =
      "const gate = Completer<int>(); "
      "class Base { async read(): Future<int> { await gate.future; return 0; } } ";
  const std::string entries =
      "export func start(): Future<int> { const value: Base = Child(); return value.read(); } "
      "export func release(): void { gate.complete(0); } ";
  auto update = Update(prefix +
                       "class Child extends Base { override async read(): Future<int> { "
                       "await gate.future; return 40; } } " +
                       entries);
  ASSERT_TRUE(update) << update.error();
  const auto pending = InvokeRooted("start");
  ASSERT_TRUE(pending) << ExecutionStatusName(pending.error());
  update = Update(prefix +
                  "class Child extends Base { override async read(): Future<int> { "
                  "await gate.future; return 42; } } " +
                  entries);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(Entry("release").Invoke({}));
  EXPECT_TRUE(test::CompletesWithInteger(isolate_, pending->value(), 40));
  {
    const auto invoked = Entry("start").Invoke({});
    ASSERT_TRUE(invoked) << ExecutionStatusName(invoked.error());
    EXPECT_TRUE(test::CompletesWithInteger(isolate_, *invoked, 42));
  }
}

TEST_P(JitStateTest, NewFieldsAreLazyPerObjectAndFirstWritesSkipTheirDefaults) {
  const std::string common =
      "let calls = 0; func initial(): int { calls++; return 7; } "
      "export func count(): int { return calls; } "
      "export func make(): Box { return Box(); } ";
  auto update = Update("class Box { value: int = 40; } " + common);
  ASSERT_TRUE(update) << update.error();
  const auto first_storage = InvokeRooted("make");
  ASSERT_TRUE(first_storage) << ExecutionStatusName(first_storage.error());
  const auto& first = *first_storage;
  const auto second_storage = InvokeRooted("make");
  ASSERT_TRUE(second_storage) << ExecutionStatusName(second_storage.error());
  const auto& second = *second_storage;
  update = Update(
      "class Box { value: int = 100; extra: int = initial(); items: int[] = []; } " + common +
      "export func read(value: Box): int { return value.value + value.extra; } "
      "export func write(value: Box): void { value.extra = 2; } "
      "export func push(value: Box): int { value.items.push(1); return value.items.length; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 0));
  const std::array first_argument{first.value()};
  const std::array second_argument{second.value()};
  ASSERT_TRUE(Entry("write").Invoke(first_argument));
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 42, first_argument));
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 0));
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 47, second_argument));
  ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 1));
  ASSERT_TRUE(test::ReturnsInteger(Entry("push"), 1, first_argument));
  ASSERT_TRUE(test::ReturnsInteger(Entry("push"), 2, first_argument));
  ASSERT_TRUE(test::ReturnsInteger(Entry("push"), 1, second_argument));
}

TEST_P(JitStateTest, CyclicNewFieldInitializationCanRetryWithTheLatestInitializer) {
  const std::string common =
      "let saved: Box? = null; "
      "export func make(): Box { return Box(); } "
      "export func keep(value: Box): void { saved = value; } ";
  auto update = Update("class Box { value: int = 40; } " + common);
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  const std::array argument{object.value()};
  ASSERT_TRUE(Entry("keep").Invoke(argument));
  const std::string fields = "class Box { value: int = 40; extra: int = initial(); } ";
  const std::string reader = "export func read(value: Box): int { return value.extra; } ";
  update = Update(fields + common + reader +
                  "func initial(): int { const value = saved; if (value != null) { return "
                  "value.extra; } return 0; }");
  ASSERT_TRUE(update) << update.error();
  const auto failed = Entry("read").Invoke(argument);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ExecutionStatus::CyclicInitialization);
  update = Update(fields + common + reader + "func initial(): int { return 8; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 8, argument));
}

TEST_P(JitStateTest, RequiredNewFieldsRejectAtomicallyWhenAnInstanceIsReachable) {
  const std::string common = "export func make(): Box { return Box(value: 40); } ";
  auto update = Update("class Box { value: int; } " + common);
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  const auto* layout = runtime::Heap::ClassOf(*object.value().AsObject());
  update = Update(
      "class Box { value: int; required: int; } "
      "export func make(): Box { return Box(value: 40, required: 2); }");
  ASSERT_FALSE(update);
  EXPECT_EQ(isolate_.native_dispatch().revision(), 1U);
  EXPECT_EQ(source_.snapshot()->revision, 1U);
  EXPECT_EQ(runtime::Heap::ClassOf(*object.value().AsObject()), layout);
  const auto object_field_0 = runtime::Heap::GetField(*object.value().AsObject(), 0);
  if (!object_field_0) {
    FAIL() << "Expected object_field_0 to have a value";
  }
  EXPECT_EQ(object_field_0->AsInteger(), 40);
}

TEST_P(JitStateTest, OldFactoriesUseStableExplicitArgumentsAndTheCurrentConstructorDefaults) {
  auto update = Update(
      "class Box { first: int = 1; second: int = 2; } "
      "export func make(): Box { return Box(first: 40); }");
  ASSERT_TRUE(update) << update.error();
  const auto old_factory = Entry("make").Capture();
  ASSERT_TRUE(old_factory);
  update = Update(
      "class Box { second: int = 20; third: int = 3; first: int = 10; } "
      "export func make(): Box { return Box(first: 80); } "
      "export func read(value: Box): int { return value.first * 100 + value.second * 10 + "
      "value.third; }");
  ASSERT_TRUE(update) << update.error();
  const auto previous_storage_value = old_factory->Invoke({});
  ASSERT_TRUE(previous_storage_value) << ExecutionStatusName(previous_storage_value.error());
  const auto previous_storage = runtime::HostRoot::Create(isolate_, *previous_storage_value);
  ASSERT_TRUE(previous_storage);
  const auto& previous = *previous_storage;
  const auto current_storage = InvokeRooted("make");
  ASSERT_TRUE(current_storage) << ExecutionStatusName(current_storage.error());
  const auto& current = *current_storage;
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 4203, std::array{previous.value()}));
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 8203, std::array{current.value()}));
}

TEST_P(JitStateTest, DeletedFieldsAreRejectedOnlyWhileAReachableOldClosureDependsOnThem) {
  auto update = Update(
      "class Box { stored: int = 42; } "
      "export func make(): Box { return Box(); } "
      "export func reader(value: Box): () => int { return (): int => value.stored; }");
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  std::optional<runtime::HostRoot> closure;
  auto captured = InvokeRooted("reader", std::array{object.value()});
  ASSERT_TRUE(captured) << ExecutionStatusName(captured.error());
  closure = std::move(*captured);
  const auto* original = runtime::Heap::ClassOf(*object.value().AsObject());
  const auto removed_field = original->field_declarations().front();
  const std::string changed =
      "class Box {} "
      "export func make(): Box { return Box(); } "
      "export func reader(value: Box): () => int { return (): int => 0; }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("retained function"), std::string::npos);
  EXPECT_NE(update.error().find("deleted field"), std::string::npos);
  EXPECT_EQ(runtime::Heap::ClassOf(*object.value().AsObject()), original);
  closure.reset();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
  EXPECT_FALSE(runtime::Heap::ClassOf(*object.value().AsObject())->FieldIndex(removed_field));
  const auto object_field_0 = runtime::Heap::GetField(*object.value().AsObject(), 0);
  if (!object_field_0) {
    FAIL() << "Expected object_field_0 to have a value";
  }
  EXPECT_TRUE(object_field_0->IsNull());
}

TEST_P(JitStateTest, NestedOldLambdasAreCheckedBeforeTheOldFactoryCreatesThem) {
  auto update = Update(
      "class Box { stored: int = 42; } const box = Box(); "
      "export func factory(): () => int { return (): int => box.stored; }");
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> factory = *Entry("factory").Capture();
  const std::string changed =
      "class Box {} const box = Box(); "
      "export func factory(): () => int { return (): int => 0; }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted field"), std::string::npos);
  EXPECT_EQ(isolate_.native_dispatch().revision(), 1U);
  factory.reset();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
}

TEST_P(JitStateTest, OldConstructionPlansRejectNewRequiredFieldsWithoutAnyLiveInstances) {
  auto update = Update(
      "class Box { value: int = 1; } "
      "export func make(): Box { return Box(); }");
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> factory = *Entry("make").Capture();
  const std::string changed =
      "class Box { value: int = 1; required: int; } "
      "export func make(): Box { return Box(required: 2); }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("now required"), std::string::npos);
  factory.reset();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(Entry("make").Invoke({}));
}

TEST_P(JitStateTest, SuspendedGenericInterfaceMethodsKeepTheirConcreteVersionAfterAlphaRename) {
  const std::string common =
      "const ready = Completer<void>(); "
      "const worker: Delayed = Worker(); "
      "export func release(): void { ready.complete(); } ";
  auto update = Update(
      "interface Delayed { later<T extends int>(value: T): Future<int>; } "
      "class Worker implements Delayed { "
      "async later<T extends int>(value: T): Future<int> { await ready.future; return value + 1; } "
      "} " +
      common + "export func start(): Future<int> { return worker.later(41); }");
  ASSERT_TRUE(update) << update.error();
  const auto pending_storage = InvokeRooted("start");
  ASSERT_TRUE(pending_storage) << ExecutionStatusName(pending_storage.error());
  const auto& pending = *pending_storage;
  update = Update(
      "interface Delayed { later<U extends int>(value: U): Future<int>; } "
      "class Worker implements Delayed { "
      "async later<U extends int>(value: U): Future<int> { await ready.future; return value + 2; } "
      "} " +
      common + "export func start(): Future<int> { return Future.value(100); }");
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  const auto incompatible = Update(
      "interface Delayed { later<U extends double>(value: U): Future<int>; } "
      "class Worker implements Delayed { "
      "async later<U extends double>(value: U): Future<int> { await ready.future; return 0; } } " +
      common + "export func start(): Future<int> { return Future.value(100); }");
  ASSERT_FALSE(incompatible);
  EXPECT_EQ(isolate_.native_dispatch().revision(), 2U);
  ASSERT_TRUE(Entry("release").Invoke({}));
  ASSERT_TRUE(test::CompletesWithInteger(isolate_, pending.value(), 42));
  const auto current = Entry("start").Invoke({});
  ASSERT_TRUE(current);
  ASSERT_TRUE(test::CompletesWithInteger(isolate_, *current, 100));
}

TEST_P(JitStateTest, SuspendedOldFramesKeepTheirFieldDependenciesUntilTheyFinish) {
  auto update = Update(
      "class Box { stored: int = 42; } "
      "export func make(): Box { return Box(); } "
      "export async func read(value: Box): Future<int> { await sleep(1); return value.stored; }");
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  const auto pending_storage = InvokeRooted("read", std::array{object.value()});
  ASSERT_TRUE(pending_storage) << ExecutionStatusName(pending_storage.error());
  const auto& pending = *pending_storage;
  const std::string changed =
      "class Box {} "
      "export func make(): Box { return Box(); } "
      "export async func read(value: Box): Future<int> { await sleep(1); return 0; }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted field"), std::string::npos);
  ASSERT_TRUE(test::CompletesWithInteger(isolate_, pending.value(), 42));
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
}

TEST_P(JitStateTest, SuspendedFramesOnlyKeepFieldAccessesReachableFromTheirAwait) {
  const std::string common =
      "const ready = Completer<void>(); "
      "export func make(): Box { return Box(); } "
      "export func release(): void { ready.complete(); } ";
  ASSERT_TRUE(Update("class Box { stored: int = 42; } " + common +
                     "export async func read(value: Box): Future<int> { "
                     "const result = value.stored; await ready.future; return result; }"));
  const auto box_storage = InvokeRooted("make");
  ASSERT_TRUE(box_storage) << ExecutionStatusName(box_storage.error());
  const auto& box = *box_storage;
  const auto pending_storage = InvokeRooted("read", std::array{box.value()});
  ASSERT_TRUE(pending_storage) << ExecutionStatusName(pending_storage.error());
  const auto& pending = *pending_storage;
  auto updated = Update("class Box {} " + common +
                        "export async func read(value: Box): Future<int> { return 0; }");
  ASSERT_TRUE(updated) << updated.error();
  ASSERT_TRUE(Entry("release").Invoke({}));
  ASSERT_TRUE(test::CompletesWithInteger(isolate_, pending.value(), 42));
  isolate_.heap().Collect();
  EXPECT_EQ(compiler_->resource_counts().batches, 1U);
}

TEST_P(JitStateTest, SuspendedDependencyReachabilityIncludesExceptionAndLoopEdges) {
  const std::string common =
      "const ready = Completer<void>(); export func make(): Box { return Box(); } ";
  ASSERT_TRUE(Update("class Box { loop: int = 1; error: int = 42; } " + common +
                     "export async func read(value: Box): Future<int> { "
                     "let result = 0; while (result < 2) { result += value.loop; "
                     "try { await ready.future; } catch (error: Error) { return value.error; } } "
                     "return result; }"));
  const auto box_storage = InvokeRooted("make");
  ASSERT_TRUE(box_storage) << ExecutionStatusName(box_storage.error());
  const auto& box = *box_storage;
  const auto pending_storage = InvokeRooted("read", std::array{box.value()});
  ASSERT_TRUE(pending_storage) << ExecutionStatusName(pending_storage.error());
  for (const auto& fields : {"loop: int = 1;", "error: int = 42;"}) {
    const auto updated = Update("class Box { " + std::string(fields) + " } " + common +
                                "export async func read(value: Box): Future<int> { return 0; }");
    ASSERT_FALSE(updated);
    EXPECT_NE(updated.error().find("deleted field"), std::string::npos);
    EXPECT_EQ(isolate_.native_dispatch().revision(), 1U);
  }
}

TEST_P(JitStateTest, DeletedGlobalsAreCheckedAgainstExplicitVersionHandles) {
  auto update = Update("let stored = 42; export func read(): int { return stored; }");
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> reader = *Entry("read").Capture();
  const std::string changed = "export func read(): int { return 0; }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted global"), std::string::npos);
  ASSERT_TRUE(test::ReturnsInteger(reader->Invoke({}), 42));
  reader.reset();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 0));
}

TEST_P(JitStateTest, CachedGlobalWritesSkipInitializersAndRefreshAcrossPublication) {
  const std::string accessors = R"(
func initialize(): int { calls++; return 7; }
export func write(value: int): void { stored = value; }
export func read(): int { return stored; }
export func count(): int { return calls; }
)";
  auto update = Update("let calls = 0; let stored = initialize(); " + accessors);
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> writer = *Entry("write").Capture();
  const auto write = [&](std::int64_t value) {
    const std::array arguments{runtime::Value::Integer(value)};
    ASSERT_TRUE(writer->Invoke(arguments));
    ASSERT_TRUE(test::ReturnsInteger(Entry("read"), value));
    ASSERT_TRUE(test::ReturnsInteger(Entry("count"), 0));
  };
  constexpr std::int64_t kInitialValue = 40;
  write(kInitialValue);
  write(kInitialValue + 1);
  update = Update("let padding = 99; let stored = initialize(); let calls = 0; " + accessors);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  write(kInitialValue + 2);
  write(kInitialValue + 3);
  update = Update("export func read(): int { return 0; }");
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted global"), std::string::npos);
  write(kInitialValue + 4);
  writer.reset();
  update = Update("export func read(): int { return 0; }");
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  ASSERT_TRUE(test::ReturnsInteger(Entry("read"), 0));
}

TEST_P(JitStateTest, AQueuedPublicationMigratesAtAPreciseSafepointAndOldFramesCallNewCode) {
  const std::string common =
      "class Box { stored: int = 40; } "
      "export func make(): Box { return Box(); } ";
  auto update = Update(common +
                       "func helper(value: Box): int { return value.stored; } "
                       "export func caller(value: Box): int { return helper(value); }");
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  const auto compiled =
      test::CompileUpdate(*compiler_, source_,
                          common +
                              "func helper(value: Box): int { return value.stored + 2; } "
                              "export func caller(value: Box): int { return helper(value) + 100; }",
                          GetParam());
  ASSERT_TRUE(compiled) << compiled.error();
  auto& dispatch = isolate_.native_dispatch();
  auto candidate = dispatch.Prepare(1, compiled->code.image);
  ASSERT_TRUE(candidate);
  bool published = false;
  ASSERT_TRUE(isolate_.native_control().ScheduleSafepoint([&] {
    const auto result = dispatch.Publish(std::move(*candidate));
    ASSERT_TRUE(result) << result.error().message;
    ASSERT_TRUE(source_.Commit(compiled->source));
    published = true;
  }));
  const auto result = Entry("caller").Invoke(std::array{object.value()});
  ASSERT_TRUE(result);
  EXPECT_TRUE(published);
  EXPECT_EQ(result->AsInteger(), 42);
  ASSERT_TRUE(test::ReturnsInteger(Entry("caller"), 142, std::array{object.value()}));
  isolate_.heap().Collect();
  EXPECT_EQ(compiler_->resource_counts().batches, 1U);
}

TEST_P(JitStateTest, TypedJSONEntriesKeepTheirPlansAndFollowConstructorBodyUpdates) {
  const std::string decode = "export func decode(): int { return JSON.parse<Item>('{}').value; } ";
  auto update = Update("class Item { value: int = 40; } " + decode);
  ASSERT_TRUE(update) << update.error();
  const auto captured = Entry("decode").Capture();
  ASSERT_TRUE(captured);
  ASSERT_TRUE(test::ReturnsInteger(captured->Invoke({}), 40));
  update = Update("class Item { value: int = 42; } " + decode);
  ASSERT_TRUE(update) << update.error();
  isolate_.heap().Collect();
  const auto old_entry = captured->Invoke({});
  ASSERT_TRUE(old_entry);
  EXPECT_EQ(old_entry->AsInteger(), 42);
  ASSERT_TRUE(test::ReturnsInteger(Entry("decode"), 42));
}

TEST_P(JitStateTest, ConstructionArgumentsRunBeforeTheInitializationBarrierAndBodiesRunInsideIt) {
  ASSERT_TRUE(
      isolate_.RegisterNative(runtime::NativeFunction::Bind<&IsConstructing>("constructing")));
  static_cast<void>(isolate_.FreezeBindings());
  const auto update = Update(
      "external func constructing(): bool; "
      "class Box {  #value: int;   "
      "constructor(value: int) { this.#value = value + (constructing() ? 2 : 0); } "
      "read(): int { return this.#value; } } "
      "export func main(): int { return Box(constructing() ? 0 : 40).read(); }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("main"), 42));
  EXPECT_TRUE(isolate_.native_control().CanPublish());
}

TEST_P(JitStateTest, FailedConstructionReleasesItsBarrierBeforeEnteringTheCatchHandler) {
  auto update = Update(
      "class Box { value: int = initial(); } "
      "func initial(): int { const zero = 0; return 1 / zero; } "
      "export func main(): int { try { Box(); } catch (error: Error) { return 42; } return 0; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("main"), 42));
  EXPECT_TRUE(isolate_.native_control().CanPublish());
  update = Update(
      "class Box { value: int = initial(); } "
      "func initial(): int { return 7; } "
      "export func main(): int { return Box().value; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("main"), 7));
}

TEST_P(JitStateTest, AwaitingConstructorArgumentsDoesNotSuspendAnInitializationBarrier) {
  const auto update = Update(
      "class Box { value: int; } "
      "export async func main(): Future<int> { "
      "const value = Box(value: await Future.delayed(1, (): int => 42)); return value.value; }");
  ASSERT_TRUE(update) << update.error();
  const auto result_storage = InvokeRooted("main");
  ASSERT_TRUE(result_storage) << ExecutionStatusName(result_storage.error());
  const auto& result = *result_storage;
  EXPECT_FALSE(isolate_.native_control().IsInitializing());
  ASSERT_TRUE(test::CompletesWithInteger(isolate_, result.value(), 42));
  EXPECT_FALSE(isolate_.native_control().IsInitializing());
}

TEST_P(JitStateTest, StoppedConstructionReleasesItsBarrierOnTheCleanupPath) {
  ASSERT_TRUE(isolate_.RegisterNative(
      runtime::NativeFunction::Bind<&StopConstruction>("stopConstruction")));
  const auto update = Update(R"(
external func stopConstruction(): int;
class Box { value: int = stopConstruction(); }
export func main(): int { return Box().value; }
)");
  ASSERT_TRUE(update) << update.error();
  const auto result = Entry("main").Invoke({});
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ExecutionStatus::ExecutionStopped);
  EXPECT_FALSE(isolate_.native_control().IsInitializing());
}

TEST_P(JitStateTest, FieldBlockPreparationFailureLeavesEveryObjectAndTheCandidateUnchanged) {
  const std::string common = "export func make(): Box { return Box(); } ";
  auto update = Update("class Box { value: int = 40; } " + common);
  ASSERT_TRUE(update) << update.error();
  const auto first_storage = InvokeRooted("make");
  ASSERT_TRUE(first_storage) << ExecutionStatusName(first_storage.error());
  const auto& first = *first_storage;
  const auto second_storage = InvokeRooted("make");
  ASSERT_TRUE(second_storage) << ExecutionStatusName(second_storage.error());
  const auto& second = *second_storage;
  const auto compiled = test::CompileUpdate(
      *compiler_, source_, "class Box { value: int = 100; extra: int = 2; } " + common, GetParam());
  ASSERT_TRUE(compiled) << compiled.error();
  auto& dispatch = isolate_.native_dispatch();
  auto candidate = dispatch.Prepare(1, compiled->code.image);
  ASSERT_TRUE(candidate);
  auto& heap = isolate_.heap();
  heap.FinishCollection();
  heap.Collect();
  const auto* original = runtime::Heap::ClassOf(*first.value().AsObject());
  auto* nominal = isolate_.CreateNominalType({});
  auto* probe = isolate_.CreateClassLayout(
      2, {},
      {
          .callable = {},
          .interfaces = {},
          .nominal = nominal,
          .storage = runtime::ClassStorage::Reloadable,
          .field_declarations = {original->field_declarations().front(), {}},
          .value_slots = {},
      });
  const auto bytes = heap.allocated_bytes();
  std::size_t block_bytes = 0;
  {
    const auto migration = heap.PrepareInstanceMigration(*first.value().AsObject(), *probe);
    ASSERT_TRUE(migration);
    block_bytes = heap.allocated_bytes() - bytes;
  }
  heap.SetAllocationLimit(bytes + block_bytes);
  const auto failed = dispatch.Publish(std::move(*candidate));
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error().status, runtime::NativePublicationStatus::InstantiationFailed);
  EXPECT_EQ(dispatch.revision(), 1U);
  EXPECT_EQ(runtime::Heap::ClassOf(*first.value().AsObject()), original);
  EXPECT_EQ(runtime::Heap::ClassOf(*second.value().AsObject()), original);
  const auto first_field_0 = runtime::Heap::GetField(*first.value().AsObject(), 0);
  if (!first_field_0) {
    FAIL() << "Expected first_field_0 to have a value";
  }
  EXPECT_EQ(first_field_0->AsInteger(), 40);
  const auto second_field_0 = runtime::Heap::GetField(*second.value().AsObject(), 0);
  if (!second_field_0) {
    FAIL() << "Expected second_field_0 to have a value";
  }
  EXPECT_EQ(second_field_0->AsInteger(), 40);
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  ASSERT_TRUE(dispatch.Publish(std::move(*candidate)));
  ASSERT_TRUE(source_.Commit(compiled->source));
  EXPECT_EQ(dispatch.revision(), 2U);
}

TEST_P(JitStateTest, EnumKeysAndDynamicEqualityUseNominalIdentityAcrossLayoutVersions) {
  const std::string common =
      "enum Shade { light, dark } "
      "const saved = Map<dynamic, int>(); "
      "export func save(): void { saved.set(Shade.dark, 40); } "
      "export func read(): int { return saved.get(Shade.dark) ?? 0; } ";
  auto update = Update(common + "export func main(): int { return read(); }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(Entry("save").Invoke({}));
  update = Update(common + "export func main(): int { return read() + 2; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("main"), 42));
}

TEST_P(JitStateTest, PublicToPrivateFieldRenamesRequireReleasingRetainedReaders) {
  auto update = Update(
      "class Box { stored: int = 42; "
      "reader(): () => int { return (): int => this.stored; } "
      "read(): int { return this.stored; } } "
      "export func make(): Box { return Box(); } "
      "export func read(value: Box): int { return value.stored; } "
      "export func callback(value: Box): () => int { return value.reader(); } "
      "export func invoke(value: () => int): int { return value(); }");
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  auto callback_storage = InvokeRooted("callback", std::array{object.value()});
  ASSERT_TRUE(callback_storage) << ExecutionStatusName(callback_storage.error());
  const auto& callback = *callback_storage;
  std::optional<runtime::NativeVersionEntry> reader = *Entry("read").Capture();
  const std::string changed =
      "class Box {  #stored: int = 100;   "
      "reader(): () => int { return (): int => this.#stored; } "
      "read(): int { return this.#stored; } } "
      "export func make(): Box { return Box(); } "
      "export func read(value: Box): int { return value.read(); } "
      "export func callback(value: Box): () => int { return value.reader(); } "
      "export func invoke(value: () => int): int { return value(); }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted field"), std::string::npos);
  reader.reset();
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted field"), std::string::npos);
  ASSERT_TRUE(test::ReturnsInteger(Entry("invoke"), 42, std::array{callback.value()}));
  callback_storage->Reset();
  isolate_.heap().Collect();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
  const auto private_callback = InvokeRooted("callback", std::array{object.value()});
  ASSERT_TRUE(private_callback) << ExecutionStatusName(private_callback.error());
  update = Update(changed + "export func revision(): int { return 3; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("invoke"), 100, std::array{private_callback->value()}));
}

TEST_P(JitStateTest, RetainedCallsRejectInstanceToStaticBindingChanges) {
  auto update = Update(
      "class Box { read(): int { return 42; } } "
      "export func call(value: Box): int { return value.read(); }");
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> caller = *Entry("call").Capture();
  const std::string changed =
      "class Box { static read(): int { return 42; } } "
      "export func call(value: Box): int { return Box.read(); }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("binding kind"), std::string::npos);
  caller.reset();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
}

TEST_P(JitStateTest, AddingAnOverrideUpdatesRetainedCallsWithADerivedStaticReceiver) {
  const std::string common = "class Base { read(): int { return 42; } } ";
  auto update = Update(common +
                       "class Child extends Base {} "
                       "export func make(): Child { return Child(); } "
                       "export func call(value: Child): int { return value.read(); }");
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> caller = *Entry("call").Capture();
  const auto receiver = InvokeRooted("make");
  ASSERT_TRUE(receiver) << ExecutionStatusName(receiver.error());
  const std::array arguments{receiver->value()};
  const std::string changed = common +
                              "class Child extends Base { override read(): int { return 100; } } "
                              "export func call(value: Child): int { return value.read(); }";
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(caller->Invoke(arguments), 100));
}

TEST_P(JitStateTest, SuperDependenciesUseTheLexicalParentIncludingItsInheritedMethods) {
  const std::string common = "class Grand { read(): int { return 40; } } ";
  const std::string child =
      "class Child extends Base { override read(): int { return super.read() + 2; } } "
      "export func make(): Child { return Child(); } "
      "export func callback(value: Child): () => int { return value.read; } "
      "export func invoke(value: () => int): int { return value(); }";
  auto update = Update(common + "class Base extends Grand {} " + child);
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  std::optional<runtime::HostRoot> callback;
  auto captured = InvokeRooted("callback", std::array{object.value()});
  ASSERT_TRUE(captured) << ExecutionStatusName(captured.error());
  callback = std::move(*captured);
  const std::string changed =
      common + "class Base extends Grand { override read(): int { return 100; } } " + child;
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("another declaration"), std::string::npos);
  callback.reset();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
  const auto current_storage = InvokeRooted("callback", std::array{object.value()});
  ASSERT_TRUE(current_storage) << ExecutionStatusName(current_storage.error());
  const auto& current = *current_storage;
  ASSERT_TRUE(test::ReturnsInteger(Entry("invoke"), 102, std::array{current.value()}));
}

TEST_P(JitStateTest, RetainedOldCallersUseCurrentGenericBodiesWithoutNewSourceReferences) {
  auto update = Update(
      "func value<T>(input: T): int { return 40; } "
      "export func read(): int { return value<int>(0) + 2; }");
  ASSERT_TRUE(update) << update.error();
  const auto reader = Entry("read").Capture();
  ASSERT_TRUE(reader);
  update = Update(
      "func value<T>(input: T): int { return 100; } "
      "export func read(): int { return 0; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(reader->Invoke({}), 102));
}

TEST_P(JitStateTest, RestoresBothStaticWatchSpecializationsForRetainedCallers) {
  auto update = Update(R"(
signal rows = [20];
export func observe(): int {
  const list: (Reactive.read<Reactive.list<int>>, (ListBatch<int>) => void) => WatchSubscription =
      Reactive.watch<int>;
  const value: (Reactive.read<int>, (int, int) => void) => WatchSubscription = Reactive.watch<int>;
  list(rows, batch => {});
  value(22, (current, previous) => {});
  return 42;
}
)");
  ASSERT_TRUE(update) << update.error();
  const auto observer = Entry("observe").Capture();
  ASSERT_TRUE(observer);
  update = Update(R"(
signal rows = [20];
export func observe(): int { Reactive.update(() => {}); return 0; }
)");
  ASSERT_TRUE(update) << update.error();
  EXPECT_TRUE(test::ReturnsInteger(observer->Invoke({}), 42));
}

TEST_P(JitStateTest, LiveGenericObjectsAndEmptyTypedContainersRetainCurrentLayouts) {
  const std::string initial =
      "class Box<T> { value: int = 40; read(): int { return this.value; } } ";
  auto update = Update(initial +
                       "export func make(): Box<int> { return Box<int>(); } "
                       "export func empty(): Box<string>[] { return []; }");
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto& object = *object_storage;
  const auto array_storage = InvokeRooted("empty");
  ASSERT_TRUE(array_storage) << ExecutionStatusName(array_storage.error());
  const auto& array = *array_storage;
  const auto* nominal = &runtime::Heap::ClassOf(*object.value().AsObject())->nominal_type();
  const auto* element = runtime::Heap::ArrayTypeOf(*array.value().AsObject())->element.nominal;
  ASSERT_NE(element, nullptr);
  update = Update(
      "class Box<T> { value: int = 100; added: int = 2; read(): int { return this.value + "
      "this.added; } } "
      "export func read(): int { return 0; }");
  ASSERT_TRUE(update) << update.error();
  EXPECT_EQ(runtime::Heap::ClassOf(*object.value().AsObject()),
            &isolate_.native_dispatch().CurrentLayout(*nominal));
  EXPECT_EQ(isolate_.native_dispatch().CurrentLayout(*element).field_count(), 2U);
}

TEST_P(JitStateTest, AGenericDependencyCreatedAfterCompilationRequiresRepreparingTheCandidate) {
  auto update = Update(
      "func value<T>(input: T): int { return 40; } "
      "export func old(): () => int { return () => value<int>(0); }");
  ASSERT_TRUE(update) << update.error();
  const auto compiled = test::CompileUpdate(*compiler_, source_,
                                            "func value<T>(input: T): int { return 42; } "
                                            "export func old(): () => int { return () => 0; }",
                                            GetParam());
  ASSERT_TRUE(compiled) << compiled.error();
  auto& dispatch = isolate_.native_dispatch();
  auto candidate = dispatch.Prepare(1, compiled->code.image);
  ASSERT_TRUE(candidate);
  const auto callback_storage = InvokeRooted("old");
  ASSERT_TRUE(callback_storage) << ExecutionStatusName(callback_storage.error());
  const auto published = dispatch.Publish(std::move(*candidate));
  ASSERT_FALSE(published);
  EXPECT_EQ(published.error().status, runtime::NativePublicationStatus::NeedsCompilation);
  EXPECT_EQ(dispatch.revision(), 1U);
  EXPECT_EQ(source_.snapshot()->revision, 1U);
  update = Update(*compiled->source.snapshot().sources.at("main.vela"));
  ASSERT_TRUE(update) << update.error();
}

TEST_P(JitStateTest, RepeatedPublicationReclaimsVersionLayoutsAndPreservesEnumAllocationLayouts) {
  const std::string source =
      "enum Mode { first, second } "
      "class Box { value: int = 42; } "
      "export func make(): Box { return Box(); } "
      "export func mode(): Mode { return Mode.second; } "
      "export func callback(): () => int { let value = 42; return () => value++; }";
  auto update = Update(source);
  ASSERT_TRUE(update) << update.error();
  const auto object_storage = InvokeRooted("make");
  ASSERT_TRUE(object_storage) << ExecutionStatusName(object_storage.error());
  const auto enumeration = Entry("mode").Invoke({});
  ASSERT_TRUE(enumeration);
  const auto* enum_layout = runtime::Heap::ClassOf(*enumeration->AsObject());
  const auto initial = isolate_.layout_counts();
  constexpr std::uint32_t kMetadataReloads = 12;
  for (std::uint32_t iteration = 0; iteration < kMetadataReloads; ++iteration) {
    update = Update(source);
    ASSERT_TRUE(update) << update.error();
    isolate_.heap().Collect();
    EXPECT_EQ(isolate_.layout_counts(), initial);
    EXPECT_EQ(compiler_->resource_counts().batches, 1U);
    const auto current = Entry("mode").Invoke({});
    ASSERT_TRUE(current);
    EXPECT_EQ(runtime::Heap::ClassOf(*current->AsObject()), enum_layout);
  }
}

TEST_P(JitStateTest, AnOldWrapperKeepsItsOwnLayoutWhileCapturingANewerFunctionEnvironment) {
  const std::string source =
      "func answer(): int { return 40; } "
      "export func factory(): () => int { return answer; } "
      "export func invoke(value: () => int): int { return value(); }";
  auto update = Update(source);
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> factory = *Entry("factory").Capture();
  update = Update(
      "func answer(): int { return 42; } "
      "export func factory(): () => int { return answer; } "
      "export func invoke(value: () => int): int { return value(); }");
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::HostRoot> callback;
  const auto factory_value = factory->Invoke({});
  ASSERT_TRUE(factory_value);
  auto captured = runtime::HostRoot::Create(isolate_, *factory_value);
  ASSERT_TRUE(captured);
  callback = std::move(*captured);
  factory.reset();
  isolate_.heap().Collect();
  EXPECT_EQ(compiler_->resource_counts().batches, 2U);
  const auto result = Entry("invoke").Invoke(std::array{callback->value()});
  ASSERT_TRUE(result);
  EXPECT_EQ(result->AsInteger(), 42);
  const auto retained = isolate_.layout_counts();
  callback.reset();
  isolate_.heap().Collect();
  EXPECT_EQ(compiler_->resource_counts().batches, 1U);
  EXPECT_LT(isolate_.layout_counts().classes, retained.classes);
  EXPECT_LT(isolate_.layout_counts().code_identities, retained.code_identities);
}

TEST_P(JitStateTest, FailedConstantPreparationReleasesObjectsBeforeRollingBackTheirLayouts) {
  auto update = Update(
      "class Box { value: int = 42; } "
      "export func answer(): int { return Box().value; }");
  ASSERT_TRUE(update) << update.error();
  const auto compiled = test::CompileUpdate(*compiler_, source_,
                                            "class Box { value: int = 100; } "
                                            "export func answer(): int { return Box().value; } "
                                            "export func text(): string { return '" +
                                                std::string(4096, 'x') + "'; }",
                                            GetParam());
  ASSERT_TRUE(compiled) << compiled.error();
  isolate_.heap().Collect();
  const auto layouts = isolate_.layout_counts();
  const auto bytes = isolate_.heap().allocated_bytes();
  for (const auto allowance : std::array<std::size_t, 4>{0, 64, 128, 256}) {
    isolate_.heap().SetAllocationLimit(bytes + allowance);
    const auto candidate = isolate_.native_dispatch().Prepare(1, compiled->code.image);
    ASSERT_FALSE(candidate);
    EXPECT_EQ(candidate.error().status, runtime::NativePublicationStatus::InstantiationFailed);
    isolate_.heap().SetAllocationLimit(std::numeric_limits<std::size_t>::max());
    isolate_.heap().Collect();
    EXPECT_EQ(isolate_.layout_counts(), layouts);
    EXPECT_EQ(isolate_.heap().allocated_bytes(), bytes);
    EXPECT_EQ(isolate_.native_dispatch().revision(), 1U);
    ASSERT_TRUE(test::ReturnsInteger(Entry("answer"), 42));
    isolate_.heap().Collect();
  }
}

TEST_P(JitStateTest, PublicToPrivateStaticRenamesKeepDistinctSlotsAndLexicalAccess) {
  const std::string methods =
      "static callback(): () => int { return () => Box.value; } } "
      "export func factory(): () => int { return Box.callback(); } "
      "export func invoke(value: () => int): int { return value(); } ";
  auto update = Update("class Box { static value: int = 42; " + methods +
                       "export func read(): int { return Box.value; }");
  ASSERT_TRUE(update) << update.error();
  std::optional<runtime::NativeVersionEntry> external = *Entry("read").Capture();
  ASSERT_TRUE(test::ReturnsInteger(external->Invoke({}), 42));
  auto internal_storage = InvokeRooted("factory");
  ASSERT_TRUE(internal_storage) << ExecutionStatusName(internal_storage.error());
  const auto& internal = *internal_storage;
  const std::string changed =
      "class Box { static #value: int = 100; "
      "static callback(): () => int { return () => Box.#value; } } "
      "export func factory(): () => int { return Box.callback(); } "
      "export func invoke(value: () => int): int { return value(); } "
      "export func read(): int { return 0; }";
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted global"), std::string::npos);
  external.reset();
  update = Update(changed);
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("deleted global"), std::string::npos);
  const auto value = Entry("invoke").Invoke(std::array{internal.value()});
  ASSERT_TRUE(value);
  EXPECT_EQ(value->AsInteger(), 42);
  internal_storage->Reset();
  isolate_.heap().Collect();
  update = Update(changed);
  ASSERT_TRUE(update) << update.error();
  const auto private_callback = InvokeRooted("factory");
  ASSERT_TRUE(private_callback) << ExecutionStatusName(private_callback.error());
  update = Update(changed + "export func revision(): int { return 3; }");
  ASSERT_TRUE(update) << update.error();
  ASSERT_TRUE(test::ReturnsInteger(Entry("invoke"), 100, std::array{private_callback->value()}));
}

TEST_P(JitStateTest, FieldStorageChangesRequireReloadWithoutRetainedAccessorsOrLiveInstances) {
  auto update = Update("class Box { value: int = 42; }");
  ASSERT_TRUE(update) << update.error();
  update = Update("class Box { static value: int = 42; }");
  ASSERT_FALSE(update);
  EXPECT_NE(update.error().find("instance/static storage"), std::string::npos);
  EXPECT_EQ(isolate_.native_dispatch().revision(), 1U);
}

TEST_P(JitStateTest, DiscardedCandidatesReleaseNewNominalsEnumsAndInternedSchemas) {
  ASSERT_TRUE(Update("export func answer(): int { return 42; }"));
  isolate_.heap().Collect();
  const auto initial = isolate_.layout_counts();
  const auto compiled = test::CompileUpdate(
      *compiler_, source_,
      "interface Readable { read(): int; } "
      "enum Mode { first, second } "
      "class Added implements Readable { "
      "value: int = 42; read(): int { return this.value; } } "
      "export func answer(): int { return 42; } "
      "export func values(): Added[] { return []; } "
      "export func lookup(): Map<string, Added> { return Map<string, Added>(); } "
      "export func future(value: Added): Future<Added> { return Future.value(value); } "
      "export func mode(): Mode { return Mode.second; }",
      GetParam());
  ASSERT_TRUE(compiled) << compiled.error();
  constexpr std::uint32_t kDiscardedCandidates = 6;
  for (std::uint32_t iteration = 0; iteration < kDiscardedCandidates; ++iteration) {
    {
      const auto candidate = isolate_.native_dispatch().Prepare(1, compiled->code.image);
      ASSERT_TRUE(candidate);
      isolate_.heap().Collect();
      EXPECT_GT(isolate_.layout_counts().nominal_types, initial.nominal_types);
    }
    isolate_.heap().Collect();
    EXPECT_EQ(isolate_.layout_counts(), initial);
    ASSERT_TRUE(test::ReturnsInteger(Entry("answer"), 42));
  }
  // 自动 GC 常在实例化事务内完成；事务退出后也必须兑现延迟的元数据清扫。
  constexpr std::uint32_t kAutomaticGcAttempts = 64;
  constexpr std::uint32_t kObservationWindow = 16;
  constexpr std::size_t kTransientNominalLimit = 8;
  auto minimum_retained = std::numeric_limits<std::size_t>::max();
  for (std::uint32_t iteration = 0; iteration < kAutomaticGcAttempts; ++iteration) {
    {
      const auto candidate = isolate_.native_dispatch().Prepare(1, compiled->code.image);
      ASSERT_TRUE(candidate);
    }
    minimum_retained = std::min(minimum_retained, isolate_.layout_counts().nominal_types);
    if ((iteration + 1) % kObservationWindow == 0) {
      // 检查每段连续分配中的回收进展，而不是依赖最后一次分配恰好落在清扫后。
      EXPECT_LE(minimum_retained, initial.nominal_types + kTransientNominalLimit);
      minimum_retained = std::numeric_limits<std::size_t>::max();
    }
  }
  isolate_.heap().Collect();
  EXPECT_EQ(isolate_.layout_counts(), initial);
  auto accepted = isolate_.native_dispatch().Prepare(1, compiled->code.image);
  ASSERT_TRUE(accepted);
  ASSERT_TRUE(isolate_.native_dispatch().Publish(std::move(*accepted)));
  const auto enumeration = Entry("mode").Invoke({});
  ASSERT_TRUE(enumeration);
  EXPECT_TRUE(runtime::Heap::ClassOf(*enumeration->AsObject())->IsEnum());
}

TEST_P(JitStateTest, HostRequestedInternedSchemasKeepTheirDependenciesAfterNativeCodeRetires) {
  ASSERT_TRUE(
      Update("class Box { value: int = 42; } "
             "export func make(): Box { return Box(); } "
             "export func values(): Box[] { return []; }"));
  const auto value = Entry("make").Invoke({});
  ASSERT_TRUE(value);
  const auto type = runtime::Heap::TypeOf(*value);
  const auto declaration = type.nominal->declaration();
  const auto* layout = isolate_.CreateArrayLayout({.element = type});
  isolate_.native_dispatch().Close();
  isolate_.heap().Collect();
  EXPECT_EQ(compiler_->resource_counts().batches, 0U);
  EXPECT_EQ(layout->element.nominal->declaration(), declaration);
  const auto array_storage = runtime::HostRoot::Create(
      isolate_, runtime::Value::Object(isolate_.heap().AllocateArray(*layout, 0)));
  ASSERT_TRUE(array_storage);
  const auto& array = *array_storage;
  isolate_.heap().Collect();
  EXPECT_EQ(runtime::Heap::ArrayTypeOf(*array.value().AsObject()), layout);
}

TEST_P(JitStateTest, EmptyTypedContainersAndFutureSignaturesKeepMetadataWithoutRetainingCode) {
  const auto initial = isolate_.layout_counts();
  ASSERT_TRUE(
      Update("interface Readable { read(): int; } "
             "class Box implements Readable { read(): int { return 42; } } "
             "export func values(): Box[] { return []; } "
             "export func lookup(): Map<string, Box> { return Map<string, Box>(); } "
             "export func future(): Future<Box?> { const value: Box? = null; "
             "return Future.value(value); }"));
  {
    const auto array_storage = InvokeRooted("values");
    ASSERT_TRUE(array_storage) << ExecutionStatusName(array_storage.error());
    const auto& array = *array_storage;
    const auto map_storage = InvokeRooted("lookup");
    ASSERT_TRUE(map_storage) << ExecutionStatusName(map_storage.error());
    const auto& map = *map_storage;
    const auto future_storage = InvokeRooted("future");
    ASSERT_TRUE(future_storage) << ExecutionStatusName(future_storage.error());
    const auto& future = *future_storage;
    const auto* nominal = runtime::Heap::ArrayTypeOf(*array.value().AsObject())->element.nominal;
    const auto declaration = nominal->declaration();
    isolate_.native_dispatch().Close();
    isolate_.heap().Collect();
    EXPECT_EQ(compiler_->resource_counts().batches, 0U);
    EXPECT_EQ(nominal->declaration(), declaration);
    EXPECT_EQ(nominal->interfaces().size(), 1U);
    const auto* map_type = runtime::Heap::CollectionTypeOf(*map.value().AsObject());
    ASSERT_NE(map_type, nullptr);
    const auto& map_values = map_type->values;
    if (!map_values) {
      FAIL() << "Map value type was not retained";
    }
    EXPECT_EQ(map_values->element.nominal, nominal);
    const auto* future_type = runtime::Heap::TypeOf(future.value()).signature;
    ASSERT_NE(future_type, nullptr);
    const auto& future_result = future_type->result;
    if (!future_result) {
      FAIL() << "Future result type was not retained";
    }
    EXPECT_EQ(future_result->nominal, nominal);
  }
  isolate_.heap().Collect();
  EXPECT_EQ(isolate_.layout_counts(), initial);
}

INSTANTIATE_TEST_SUITE_P(Tiers,
                         JitStateTest,
                         testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));

}  // namespace
}  // namespace vela::compiler::jit
