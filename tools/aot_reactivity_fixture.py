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

class Core {
  signal reverse: bool = false;
  signal failing: bool = false;
  signal a: int = 20;
  signal b: int = 22;
  computed total: int {
    if (this.failing) { throw Error(message: 'before old input'); }
    const first = this.reverse ? this.b : this.a;
    collect();
    return first + (this.reverse ? this.a : this.b);
  }
}
const core = Core();
let coreWatch: WatchSubscription? = null;
export func coreSetup(): int {
  coreWatch = Reactive.watch(() => core.total, (current, previous) => {});
  return core.total;
}
export func coreChange(): int {
  Reactive.update(() => { core.reverse = true; core.a++; core.b--; });
  return core.total;
}
export func coreFail(): int { Reactive.update(() => { core.failing = true; }); return 42; }
export func coreRetry(): int { Reactive.update(() => { core.a++; }); return 42; }
export func coreRecover(): int {
  Reactive.update(() => { core.failing = false; core.a = 20; core.b = 22; });
  return core.total;
}
export func coreDispose(): int {
  const current = coreWatch;
  if (current != null) { current.dispose(); }
  return 42;
}

class DeepState {
  signal value: int = 0;
  signal enabled: bool = true;
  signal failing: bool = false;
}
const deepState = DeepState();
let deepBodies = 0;
class DeepNode {
  const previous: DeepNode?;
  const ordinal: int;
  computed total: int {
    deepBodies++;
    const text = 'kept:${deepState.value}:${this.ordinal}'.toUpperCase();
    const previous = this.previous;
    if (previous == null && deepState.failing) { throw Error(message: 'deep AOT failure'); }
    const total = previous == null ? 0 : previous.total;
    collect();
    if (text != 'kept:${deepState.value}:${this.ordinal}'.toUpperCase()) { return -100000; }
    return total + text.length;
  }
}
let deepRoot = DeepNode(previous: null, ordinal: 0);
class DeepResult { computed value: int { return deepState.enabled ? deepRoot.total : 42; } }
const deepResult = DeepResult();
export func deepSetup(): int {
  deepRoot = DeepNode(previous: null, ordinal: 0);
  // 让缩小后的原生 getter 帧仍跨越一个栈段，验证活跃根和异常跨段恢复。
  for (let index = 1; index < 768; index++) {
    deepRoot = DeepNode(previous: deepRoot, ordinal: index);
  }
  return 42;
}
export func deepWork(): int {
  deepBodies = 0;
  for (let round = 1; round <= 3; round++) {
    Reactive.update(() => { deepState.value = round; });
    if (deepResult.value != 7570) { return -1; }
  }
  return deepBodies == 2304 ? 42 : -2;
}
export func deepObsolete(): int {
  deepBodies = 0;
  Reactive.update(() => { deepState.value = 9; deepState.enabled = false; });
  return deepResult.value == 42 && deepBodies == 0 ? 42 : -1;
}
export func deepFail(): int {
  Reactive.update(() => { deepState.enabled = true; deepState.failing = true; });
  return deepResult.value;
}
export func deepRecover(): int {
  deepBodies = 0;
  Reactive.update(() => { deepState.enabled = true; deepState.failing = false; deepState.value = 0; });
  return deepResult.value == 7570 && deepBodies == 768 ? 42 : -1;
}
"""

HOST_TESTS = r'''
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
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
#include "runtime/native/native_control.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/graph.h"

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
TEST(ReactiveAotTest, OrderedCoreDependenciesFailuresAndLastSubscriberSurviveGc) {
  vela::runtime::Isolate isolate(1);
  ASSERT_TRUE(isolate.RegisterNative(
      vela::runtime::NativeFunction::Bind<CollectReactive>("collect")));
  const auto instance = vela::runtime::NativeInstance::Instantiate(isolate, *REACTIVITY_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  std::uint32_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const vela::runtime::Future&, vela::runtime::Value) { ++errors; });
  using Pump = vela::runtime::FuturePumpStep;
  struct Step {
    std::string_view function;
    Pump pump;
    std::uint32_t errors;
  };
  constexpr std::array steps{
      Step{"coreSetup", Pump::Idle, 0},
      Step{"coreChange", Pump::Executed, 0},
      Step{"coreFail", Pump::Executed, 1},
      Step{"coreRetry", Pump::Executed, 2},
      Step{"coreRecover", Pump::Executed, 2},
      Step{"coreDispose", Pump::Idle, 2},
  };
  for (const auto& step : steps) {
    SCOPED_TRACE(step.function);
    const auto function = (*instance)->FindFunction(step.function);
    ASSERT_TRUE(function);
    const auto result = vela::runtime::ExecuteNativeFunction(**instance, *function);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
    isolate.heap().Collect();
    EXPECT_EQ(isolate.scheduler().PumpOne(), step.pump);
    EXPECT_EQ(errors, step.errors);
  }
  const auto& graph = *isolate.reactivity().graph();
  EXPECT_EQ(graph.observer_count(), 0U);
  EXPECT_EQ(graph.edge_count(), 0U);
}

struct DeepReactiveCall {
  vela::runtime::NativeInstance& instance;
  std::uint32_t function;
  vela::runtime::ExecutionResult result;
};

std::uint8_t InvokeDeepReactive(void* argument) noexcept {
  auto& call = *static_cast<DeepReactiveCall*>(argument);
  call.result = vela::runtime::ExecuteNativeFunction(call.instance, call.function);
  return static_cast<std::uint8_t>(call.result.status);
}

TEST(ReactiveAotTest, DeepSegmentsPreserveGcRootsAndErrorsWithoutEvaluatingObsoleteBranches) {
  using vela::ExecutionStatus;
  vela::runtime::Isolate isolate(1);
  ASSERT_TRUE(isolate.RegisterNative(
      vela::runtime::NativeFunction::Bind<CollectReactive>("collect")));
  const auto instance = vela::runtime::NativeInstance::Instantiate(isolate, *REACTIVITY_IMAGE());
  ASSERT_TRUE(instance) << instance.error().message;
  auto& pool = isolate.native_control().state().stack_pool;
  struct Step { std::string_view name; ExecutionStatus status; };
  const std::array steps{
      Step{"deepSetup", ExecutionStatus::Returned},
      Step{"deepWork", ExecutionStatus::Returned},
      Step{"deepObsolete", ExecutionStatus::Returned},
      Step{"deepFail", ExecutionStatus::Thrown},
      Step{"deepRecover", ExecutionStatus::Returned},
      Step{"deepWork", ExecutionStatus::Returned},
  };
  for (const auto& step : steps) {
    SCOPED_TRACE(step.name);
    const auto function = (*instance)->FindFunction(step.name);
    ASSERT_TRUE(function);
    DeepReactiveCall call{**instance, *function, {}};
    ASSERT_EQ(pool.Invoke(&InvokeDeepReactive, &call), static_cast<std::uint8_t>(step.status));
    ASSERT_EQ(call.result.status, step.status) << call.result.message;
    if (step.status == ExecutionStatus::Returned) {
      EXPECT_EQ(call.result.value.AsInteger(), 42);
    } else {
      EXPECT_GE(call.result.stack_trace.size(), 768U);
    }
    isolate.heap().Collect();
    EXPECT_EQ(*isolate.heap().native_stack_roots_head(), nullptr);
    EXPECT_FALSE(isolate.native_control().HasHostBorrow());
  }
  EXPECT_GE(pool.segment_count(), 2U);
}
}  // namespace
'''
