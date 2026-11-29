"""Standalone reactive state, dynamic struct locations and public host list bindings."""

SOURCE = """
external func collect(): void;
struct Point {
  x: int; y: int;
  advance(): void { this.x++; collect(); this.x++; }
  fail(): void { this.x++; throw Error(message: 'partial'); }
  get next(): int { this.x++; collect(); return this.x; }
}
class Model {
  signal value: int = 1;
  signal items: Reactive.list<int> = [1, 2];
  computed doubled: int = this.value * 2;
}
const model = Model();
let watcher: WatchSubscription? = null;
let delivered = 0;
export func calculate(): int {
  signal points = [Point(x: 36, y: 2)];
  const erased: dynamic = points;
  watcher = Reactive.watch(() => model.doubled, (current, previous) => {
    delivered = current + previous;
  });
  Reactive.update(() => {
    model.value = 20;
    erased[0].advance();
    try { erased[0].fail(); } catch (error: Error) {}
    const next = erased[0].next;
  });
  collect();
  return points[0].x + points[0].y;
}
export func verify(): int { return delivered; }
export func makeRead(): () => Reactive.list<int> { return () => model.items; }
export func list(): Reactive.list<int> { return model.items; }
export func argument(values: Reactive.list<int>): int { return values.length; }
export func change(): void {
  Reactive.update(() => {
    model.items.push(3); model.items.push(99); model.items.pop(); model.items[0] = 40;
  });
}
export func replace(): void { Reactive.update(() => { model.items = [42]; }); }
"""

HOST_TESTS = r'''
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>
#include <vector>
#include <gtest/gtest.h>
#include <vela/entry.h>
#include <vela/host.h>
#include <vela/reactivity.h>
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"

extern "C" const vela::runtime::NativeImage* REACTIVITY_IMAGE() noexcept;

namespace {
void CollectReactive(vela::runtime::NativeContext& context) noexcept {
  context.isolate().heap().Collect();
}

TEST(ReactiveAotTest, DynamicStructWritesAndWatchDeliveryRunWithoutCompilerState) {
  vela::runtime::Isolate isolate(1);
  ASSERT_TRUE(isolate.RegisterNative(
      vela::runtime::NativeFunction::Bind<CollectReactive>("collect")));
  const auto instance = vela::runtime::NativeInstance::Instantiate(isolate, *REACTIVITY_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  const auto calculate = (*instance)->FindFunction("calculate");
  const auto verify = (*instance)->FindFunction("verify");
  ASSERT_TRUE(calculate);
  ASSERT_TRUE(verify);
  const auto result = vela::runtime::ExecuteNativeFunction(**instance, *calculate);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 42);
  EXPECT_EQ(vela::runtime::ExecuteNativeFunction(**instance, *verify).value.AsInteger(), 0);
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  const auto delivered = vela::runtime::ExecuteNativeFunction(**instance, *verify);
  ASSERT_TRUE(delivered.Succeeded()) << delivered.message;
  EXPECT_EQ(delivered.value.AsInteger(), 42);
  const auto list_function = (*instance)->FindFunction("list");
  const auto argument_function = (*instance)->FindFunction("argument");
  ASSERT_TRUE(list_function);
  ASSERT_TRUE(argument_function);
  const auto list = vela::runtime::ExecuteNativeFunction(**instance, *list_function);
  ASSERT_TRUE(list.Succeeded()) << list.message;
  const vela::runtime::RootRange root(isolate.heap(), &list.value, 1, std::nullopt);
  const auto length = vela::runtime::ExecuteNativeFunction(**instance, *argument_function,
                                                          std::span(&list.value, 1));
  ASSERT_TRUE(length.Succeeded()) << length.message;
  EXPECT_EQ(length.value.AsInteger(), 2);
}

TEST(ReactiveAotTest, PublicListBindingReplaysFinalModelsAndRebindsWithGc) {
  vela::runtime::Isolate isolate(1);
  ASSERT_TRUE(isolate.RegisterNative(
      vela::runtime::NativeFunction::Bind<CollectReactive>("collect")));
  const auto instance = vela::runtime::NativeInstance::Instantiate(isolate, *REACTIVITY_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  vela::HandleScope scope(isolate);
  using Read = vela::Function<vela::ReactiveList<std::int64_t>()>;
  const auto factory = vela::Entry<Read()>::Bind(**instance, "makeRead");
  ASSERT_TRUE(factory);
  const auto read = factory->Call(scope);
  ASSERT_TRUE(read);
  std::vector<std::int64_t> model;
  std::uint32_t effects = 0;
  auto binding = vela::ReactiveListBinding<std::int64_t>::Subscribe(scope, *read, {
      .commit = [&](vela::HandleScope& handles,
                    const std::optional<vela::ReactiveListDelivery<std::int64_t>>& delivery)
          -> vela::Result<vela::ReactiveCommit> {
        auto next = model;
        isolate.heap().Collect();
        for (std::size_t index = 0; index < delivery->operation_count(); ++index) {
          const auto operation = delivery->Operation(index);
          if (!operation) { return std::unexpected(operation.error()); }
          if (operation->kind() == vela::ReactiveListOperationKind::ReplaceAll) {
            next.clear();
          } else {
            const auto first = next.begin() + operation->index();
            next.erase(first, first + operation->removed());
          }
          const auto offset = operation->kind() == vela::ReactiveListOperationKind::ReplaceAll
                                  ? 0U : operation->index();
          for (std::uint32_t element = 0; element < operation->length(); ++element) {
            const auto value = operation->Get(handles, element);
            if (!value) { return std::unexpected(value.error()); }
            next.insert(next.begin() + offset + element, *value);
          }
        }
        model = std::move(next);
        return vela::ReactiveCommit::Changed;
      },
      .effect = [&] { ++effects; }, .cleanup = {},
  });
  ASSERT_TRUE(binding);
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{1, 2}));
  const auto change = vela::Entry<void()>::Bind(**instance, "change");
  ASSERT_TRUE(change);
  ASSERT_TRUE(change->Call(scope));
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{40, 2, 3}));
  const auto replace = vela::Entry<void()>::Bind(**instance, "replace");
  ASSERT_TRUE(replace);
  ASSERT_TRUE(replace->Call(scope));
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{42}));
  EXPECT_EQ(effects, 3U);
  binding->Dispose();
  EXPECT_EQ(isolate.scheduler().PumpOne(), vela::runtime::FuturePumpStep::Idle);
}
}  // namespace
'''
