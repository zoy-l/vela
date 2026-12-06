#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <vela/entry.h>
#include <vela/error.h>
#include <vela/handles.h>
#include <vela/reactivity.h>
#include <vela/types.h>

#include "base/execution_status.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/host_data.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/handle_access.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_function.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/value.h"

namespace vela::compiler {
namespace {

using runtime::ReactiveCommit;
using runtime::ReactiveReadBinding;
constexpr std::int64_t kAnswer = 42;

struct ScopedBindingState final {
  std::optional<vela::ReactiveReadBinding<std::int64_t>> binding;
  std::size_t cleanups = 0;
};

void MountScopedBinding(runtime::NativeContext& context,
                        Local<ReactiveRead<std::int64_t>> read) noexcept {
  auto& isolate = context.isolate();
  auto& state = *runtime::HostData::Find<ScopedBindingState>(isolate);
  auto binding = vela::ReactiveReadBinding<std::int64_t>::Subscribe(
      context.handles(), read,
      {
          .commit = [](HandleScope&, std::int64_t) -> Result<ReactiveCommit> {
            ADD_FAILURE() << "disposed binding must not commit";
            return ReactiveCommit::Changed;
          },
          .effect = {},
          .cleanup = [&state] { ++state.cleanups; },
      });
  ASSERT_TRUE(binding);
  EXPECT_FALSE(binding->IsDisposed());
  state.binding.emplace(std::move(*binding));
}

TEST(ReactiveBindingTest, ScriptScopeDisposesBindingsCreatedThroughTheHost) {
  runtime::Isolate isolate;
  ScopedBindingState state;
  const runtime::HostData attached(isolate, state);
  ASSERT_TRUE(isolate.RegisterNative(
      runtime::NativeFunction::Bind<MountScopedBinding>("mountScopedBinding")));
  const auto program = test::CompileSource(R"(
external func mountScopedBinding(read: Reactive.read<int>): void;
func main(): int {
  signal value = 42;
  const owner = Reactive.scope(() => { mountScopedBinding(value); });
  owner.dispose();
  return 42;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  test::ExpectInteger(*program.instance);
  ASSERT_TRUE(state.binding);
  EXPECT_TRUE(state.binding->IsDisposed());
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(state.cleanups, 1U);
}

Result<ReactiveCommit> ApplyIntegerDelivery(
    HandleScope& scope,
    const std::optional<vela::ReactiveListDelivery<std::int64_t>>& delivery,
    std::vector<std::int64_t>& model) {
  if (!delivery) {
    model.clear();
    return ReactiveCommit::Changed;
  }
  auto next = model;
  for (std::size_t index = 0; index < delivery->operation_count(); ++index) {
    const auto operation = delivery->Operation(index);
    if (!operation) {
      return std::unexpected(operation.error());
    }
    if (operation->kind() == runtime::ReactiveListOperationKind::ReplaceAll) {
      next.clear();
    } else {
      const auto begin = next.begin() + static_cast<std::ptrdiff_t>(operation->index());
      next.erase(begin, begin + static_cast<std::ptrdiff_t>(operation->removed()));
    }
    const auto offset = operation->kind() == runtime::ReactiveListOperationKind::ReplaceAll
                            ? 0U
                            : operation->index();
    for (std::uint32_t element = 0; element < operation->length(); ++element) {
      const auto value = operation->Get(scope, element);
      if (!value) {
        return std::unexpected(value.error());
      }
      next.insert(next.begin() + static_cast<std::ptrdiff_t>(offset) + element, *value);
    }
  }
  model = std::move(next);
  return ReactiveCommit::Changed;
}

TEST(ReactiveBindingTest, DefersInitialReadAndCommitsBeforeWatchEffects) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
class Model { signal value: int = 0; }
const model = Model();
let reads = 0;
let watcher: WatchSubscription? = null;
func main(): Reactive.read<int> {
  watcher = Reactive.watch(model.value, (current, previous) => {
    if (current == 1) { Reactive.update(() => { model.value = 2; }); }
  });
  Reactive.update(() => { model.value = 1; });
  return (() => { reads++; return model.value; })();
}
func live(): int { return model.value; }
func readCount(): int { return reads; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto read = test::Execute(*program.instance);
  ASSERT_TRUE(read.Succeeded()) << read.message;
  std::vector<std::string> events;
  std::int64_t model = -1;
  auto binding = ReactiveReadBinding::Subscribe(
      isolate, read.value,
      {
          .commit = [&](runtime::NativeExecution&,
                        runtime::Value value) -> std::expected<ReactiveCommit, ExecutionStatus> {
            EXPECT_EQ(isolate.reactivity().phase(), runtime::ReactivePhase::BindingCommit);
            const auto update = runtime::ReactiveUpdateScope::Enter(isolate.reactivity());
            EXPECT_FALSE(update);
            EXPECT_EQ(update.error(), ExecutionStatus::ReactiveReadOnly);
            model = value.AsInteger();
            events.push_back("commit:" + std::to_string(model));
            return ReactiveCommit::Changed;
          },
          .effect =
              [&] {
                const auto live = test::Execute(*program.instance, "live");
                ASSERT_TRUE(live.Succeeded()) << live.message;
                events.push_back("effect:" + std::to_string(model) + ":" +
                                 std::to_string(live.value.AsInteger()));
              },
          .cleanup = {},
      });
  ASSERT_TRUE(binding);
  test::ExpectInteger(*program.instance, 0, "readCount");
  EXPECT_TRUE(events.empty());
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(events, (std::vector<std::string>{"commit:1", "effect:1:2", "commit:2", "effect:2:2"}));
  test::ExpectInteger(*program.instance, 2, "readCount");
}

TEST(ReactiveBindingTest, CommitFailureRetainsSuccessfulPeerProgressAndPendingEffects) {
  runtime::Isolate isolate;
  std::uint32_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const runtime::Future&, runtime::Value) { ++errors; });
  const auto program = test::CompileSource(R"(
class Model { signal value: int = 42; }
const model = Model();
func main(): Reactive.read<int> { return model.value; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto read = test::Execute(*program.instance);
  ASSERT_TRUE(read.Succeeded()) << read.message;
  std::uint32_t first_commits = 0;
  std::uint32_t second_commits = 0;
  std::uint32_t effects = 0;
  bool failing = true;
  auto first = ReactiveReadBinding::Subscribe(
      isolate, read.value,
      {
          .commit = [&](runtime::NativeExecution&,
                        runtime::Value) -> std::expected<ReactiveCommit, ExecutionStatus> {
            ++first_commits;
            return ReactiveCommit::Changed;
          },
          .effect = [&] { ++effects; },
          .cleanup = {},
      });
  ASSERT_TRUE(first);
  auto second = ReactiveReadBinding::Subscribe(
      isolate, read.value,
      {
          .commit = [&](runtime::NativeExecution&,
                        runtime::Value) -> std::expected<ReactiveCommit, ExecutionStatus> {
            ++second_commits;
            if (failing) {
              return std::unexpected(ExecutionStatus::OutOfMemory);
            }
            return ReactiveCommit::Changed;
          },
          .effect = [&] { ++effects; },
          .cleanup = {},
      });
  ASSERT_TRUE(second);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(first_commits, 1U);
  EXPECT_EQ(second_commits, 1U);
  EXPECT_EQ(effects, 0U);
  EXPECT_EQ(errors, 1U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(first_commits, 1U);
  EXPECT_EQ(second_commits, 2U);
  EXPECT_EQ(errors, 1U);
  failing = false;
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(first_commits, 1U);
  EXPECT_EQ(second_commits, 3U);
  EXPECT_EQ(effects, 2U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
}

TEST(ReactiveBindingTest, SelfDisposalDuringCommitDefersCleanupAndKeepsExecutionRooted) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
func main(): Reactive.read<int> { signal value = 42; return value; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto read = test::Execute(*program.instance);
  ASSERT_TRUE(read.Succeeded()) << read.message;
  std::optional<ReactiveReadBinding> binding;
  std::uint32_t effects = 0;
  std::uint32_t cleanups = 0;
  auto registered = ReactiveReadBinding::Subscribe(
      isolate, read.value,
      {
          .commit = [&](runtime::NativeExecution&,
                        runtime::Value value) -> std::expected<ReactiveCommit, ExecutionStatus> {
            EXPECT_EQ(value.AsInteger(), 42);
            binding->Dispose();
            EXPECT_EQ(cleanups, 0U);
            isolate.heap().Collect();
            return ReactiveCommit::Changed;
          },
          .effect = [&] { ++effects; },
          .cleanup =
              [&] {
                EXPECT_EQ(isolate.reactivity().phase(), runtime::ReactivePhase::Execution);
                ++cleanups;
              },
      });
  ASSERT_TRUE(registered);
  binding.emplace(std::move(*registered));
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_TRUE(binding->IsDisposed());
  EXPECT_EQ(effects, 0U);
  EXPECT_EQ(cleanups, 1U);
  EXPECT_EQ(isolate.reactivity().graph()->observer_count(), 0U);
}

TEST(ReactiveBindingTest, PublicCommitFailuresKeepTheirPayloadAndDiagnosticUntilEffectDelivery) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
export func main(): Reactive.read<int> { signal value = 42; return value; }
export func fail(): int { throw Error(message: 'binding payload'); }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  HandleScope scope(isolate);
  const auto factory = Entry<ReactiveRead<std::int64_t>()>::Bind(*program.instance, "main");
  const auto failure = Entry<std::int64_t()>::Bind(*program.instance, "fail");
  ASSERT_TRUE(factory);
  ASSERT_TRUE(failure);
  const auto read = factory->Call(scope);
  ASSERT_TRUE(read);
  runtime::Value expected;
  const runtime::RootRange root(isolate.heap(), &expected, 1, std::nullopt);
  std::string expected_message;
  std::size_t expected_frames = 0;
  std::uint32_t errors = 0;
  std::uint32_t effects = 0;
  bool failing = true;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const runtime::Future& future, runtime::Value value) {
        EXPECT_EQ(isolate.reactivity().phase(), runtime::ReactivePhase::Execution);
        EXPECT_EQ(value.AsObject(), expected.AsObject());
        const auto diagnostic = future.error_diagnostic();
        ASSERT_TRUE(diagnostic);
        EXPECT_EQ(diagnostic->message, expected_message);
        EXPECT_EQ(diagnostic->stack_trace.size(), expected_frames);
        ++errors;
        isolate.heap().Collect();
      });
  auto binding = vela::ReactiveReadBinding<std::int64_t>::Subscribe(
      scope, *read,
      {
          .commit = [&](HandleScope& handles, std::int64_t value) -> Result<ReactiveCommit> {
            EXPECT_EQ(value, 42);
            if (!failing) {
              return ReactiveCommit::Changed;
            }
            auto result = failure->Call(handles);
            EXPECT_FALSE(result);
            if (result) {
              return std::unexpected(Error::FromStatus(ExecutionStatus::NativeFailure));
            }
            auto& error = result.error();
            expected = vela::internal::HandleAccess::ReadErrorPayload(error).value();
            isolate.heap().WriteRootBarrier(std::span(&expected, 1));
            expected_message = error.message;
            expected_frames = error.stack_trace.size();
            isolate.heap().Collect();
            return std::unexpected(std::move(error));
          },
          .effect = [&] { ++effects; },
          .cleanup = {},
      });
  ASSERT_TRUE(binding);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 1U);
  EXPECT_EQ(effects, 0U);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  failing = false;
  ASSERT_TRUE(binding->Rebind(scope, *read));
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(errors, 1U);
  EXPECT_EQ(effects, 1U);
}

TEST(ReactiveBindingTest, NestedMountsFinishBeforeAnyEffectsAndDisposeCancelsQueuedMounts) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
func main(): Reactive.read<int> { signal value = 42; return value; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto read = test::Execute(*program.instance);
  ASSERT_TRUE(read.Succeeded()) << read.message;
  std::optional<ReactiveReadBinding> child;
  std::vector<std::string> events;
  auto parent = ReactiveReadBinding::Subscribe(
      isolate, read.value,
      {
          .commit = [&](runtime::NativeExecution&,
                        runtime::Value) -> std::expected<ReactiveCommit, ExecutionStatus> {
            events.emplace_back("parent commit");
            auto mounted = ReactiveReadBinding::Subscribe(
                isolate, read.value,
                {
                    .commit = [&](runtime::NativeExecution&, runtime::Value)
                        -> std::expected<ReactiveCommit, ExecutionStatus> {
                      events.emplace_back("child commit");
                      return ReactiveCommit::Changed;
                    },
                    .effect = [&] { events.emplace_back("child effect"); },
                    .cleanup = {},
                });
            if (!mounted) {
              return std::unexpected(mounted.error());
            }
            child.emplace(std::move(*mounted));
            return ReactiveCommit::Changed;
          },
          .effect = [&] { events.emplace_back("parent effect"); },
          .cleanup = {},
      });
  ASSERT_TRUE(parent);
  auto cancelled = ReactiveReadBinding::Subscribe(
      isolate, read.value,
      {
          .commit = [&](runtime::NativeExecution&,
                        runtime::Value) -> std::expected<ReactiveCommit, ExecutionStatus> {
            ADD_FAILURE() << "disposed registration must not commit";
            return ReactiveCommit::Changed;
          },
          .effect = {},
          .cleanup = {},
      });
  ASSERT_TRUE(cancelled);
  cancelled->Dispose();
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(events, (std::vector<std::string>{"parent commit", "child commit", "parent effect",
                                              "child effect"}));
}

TEST(ReactiveBindingTest, PublicReadBindingExplicitlyRebindsAndInvalidatesUnchangedDependencies) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
class Model { signal first: int = 1; signal second: int = 20; }
const model = Model();
let reads = 0;
let offset = 0;
export func main(): Reactive.read<int> { return (() => { reads++; return model.first + offset; })(); }
export func alternate(): Reactive.read<int> { return (() => { reads++; return model.second + offset; })(); }
func untracked(): int { offset = 2; return 42; }
func oldChange(): int { Reactive.update(() => { model.first = 10; }); return 42; }
func newChange(): int { Reactive.update(() => { model.second = 40; }); return 42; }
func readCount(): int { return reads; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  HandleScope scope(isolate);
  using Read = ReactiveRead<std::int64_t>;
  const auto entry = Entry<Read()>::Bind(*program.instance, "main");
  ASSERT_TRUE(entry);
  const auto read = entry->Call(scope);
  ASSERT_TRUE(read);
  std::vector<std::int64_t> values;
  auto binding = vela::ReactiveReadBinding<std::int64_t>::Subscribe(
      scope, *read,
      {
          .commit = [&](HandleScope&, std::int64_t value) -> Result<ReactiveCommit> {
            values.push_back(value);
            return ReactiveCommit::Changed;
          },
          .effect = {},
          .cleanup = {},
      });
  ASSERT_TRUE(binding);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "untracked");
  const auto epoch = isolate.reactivity().validation_epoch();
  ASSERT_TRUE(binding->Rebind(scope, *read));
  EXPECT_EQ(isolate.reactivity().validation_epoch(), epoch + 1);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  const auto alternate = Entry<Read()>::Bind(*program.instance, "alternate");
  ASSERT_TRUE(alternate);
  const auto replacement = alternate->Call(scope);
  ASSERT_TRUE(replacement);
  ASSERT_TRUE(binding->Rebind(scope, *replacement));
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  test::ExpectInteger(*program.instance, kAnswer, "oldChange");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  test::ExpectInteger(*program.instance, kAnswer, "newChange");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(values, (std::vector<std::int64_t>{1, 3, 22, 42}));
  test::ExpectInteger(*program.instance, 4, "readCount");
}

TEST(ReactiveBindingTest,
     PublicListBindingConsumesBatchesRetriesTheFailedCursorAndRebindsIdentity) {
  runtime::Isolate isolate(1);
  std::uint32_t errors = 0;
  isolate.scheduler().SetUnhandledErrorHandler(
      [&](const runtime::Future&, runtime::Value) { ++errors; });
  const auto program = test::CompileSource(R"(
class Model { signal items: Reactive.list<int> = [1, 2]; }
const model = Model();
let previous: Reactive.list<int>? = null;
export func main(): Reactive.read<Reactive.list<int>> { return model.items; }
func change(): int {
  Reactive.update(() => { model.items.push(3); });
  Reactive.update(() => { model.items[0] = 4; });
  return 42;
}
func replace(): int {
  previous = model.items;
  Reactive.update(() => { model.items = [40, 42]; });
  return 42;
}
func oldChange(): int {
  Reactive.update(() => {
    const old = previous;
    if (old != null) { old.push(99); }
  });
  return 42;
}
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  HandleScope scope(isolate);
  using Read = ReactiveRead<vela::ReactiveList<std::int64_t>>;
  const auto entry = Entry<Read()>::Bind(*program.instance, "main");
  ASSERT_TRUE(entry);
  const auto read = entry->Call(scope);
  ASSERT_TRUE(read);
  std::vector<std::int64_t> model;
  std::uint32_t deliveries = 0;
  std::uint32_t initial = 0;
  std::uint32_t effects = 0;
  bool failing = true;
  std::uint64_t failed_version = 0;
  auto binding = vela::ReactiveListBinding<std::int64_t>::Subscribe(
      scope, *read,
      {
          .commit = [&](HandleScope& handles,
                        const std::optional<vela::ReactiveListDelivery<std::int64_t>>& delivery)
              -> Result<ReactiveCommit> {
            EXPECT_EQ(isolate.reactivity().phase(), runtime::ReactivePhase::BindingCommit);
            if (deliveries == 2 && failing) {
              failed_version = delivery->start_version();
              return std::unexpected(Error::FromStatus(ExecutionStatus::OutOfMemory));
            }
            if (deliveries == 2) {
              EXPECT_EQ(delivery->start_version(), failed_version);
            }
            const auto applied = ApplyIntegerDelivery(handles, delivery, model);
            if (applied) {
              ++deliveries;
              initial += delivery->IsInitial() ? 1 : 0;
            }
            return applied;
          },
          .effect = [&] { ++effects; },
          .cleanup = {},
      });
  ASSERT_TRUE(binding);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{1, 2}));
  test::ExpectInteger(*program.instance, kAnswer, "change");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{1, 2, 3}));
  EXPECT_EQ(deliveries, 2U);
  EXPECT_EQ(effects, 1U);
  EXPECT_EQ(errors, 1U);
  isolate.heap().Collect();
  failing = false;
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{4, 2, 3}));
  EXPECT_EQ(deliveries, 3U);
  EXPECT_EQ(effects, 2U);
  test::ExpectInteger(*program.instance, kAnswer, "replace");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{40, 42}));
  EXPECT_EQ(deliveries, 4U);
  EXPECT_EQ(initial, 2U);
  test::ExpectInteger(*program.instance, kAnswer, "oldChange");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Idle);
  EXPECT_EQ(effects, 3U);
}

TEST(ReactiveBindingTest, PullMountRequestedByAnEffectWaitsForTheCommittedBoundary) {
  runtime::Isolate isolate;
  const auto program = test::CompileSource(R"(
const list: Reactive.list<int> = [42];
func main(): Reactive.read<Reactive.list<int>> { return list; }
func current(): Reactive.list<int> { return list; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto read = test::Execute(*program.instance);
  ASSERT_TRUE(read.Succeeded());
  std::optional<runtime::ReactiveListSubscription> pull;
  auto binding = ReactiveReadBinding::Subscribe(
      isolate, read.value,
      {
          .commit = [](runtime::NativeExecution&, runtime::Value)
              -> std::expected<ReactiveCommit, ExecutionStatus> { return ReactiveCommit::Changed; },
          .effect =
              [&] {
                const auto list = test::Execute(*program.instance, "current");
                ASSERT_TRUE(list.Succeeded());
                auto subscribed =
                    runtime::ReactiveListSubscription::Subscribe(isolate, *list.value.AsObject());
                ASSERT_TRUE(subscribed);
                pull.emplace(std::move(*subscribed));
                const auto initial = pull->Next();
                ASSERT_TRUE(initial);
                EXPECT_FALSE(*initial);
              },
          .cleanup = {},
      });
  ASSERT_TRUE(binding);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  ASSERT_TRUE(pull);
  const auto initial = pull->Next();
  ASSERT_TRUE(initial);
  ASSERT_TRUE(*initial);
  EXPECT_TRUE((**initial).IsInitial());
  EXPECT_EQ((**initial).end_length(), 1U);
}

TEST(ReactiveBindingTest, NullableListInputsClearAndMountThroughThePublicLifecycle) {
  runtime::Isolate isolate(1);
  const auto program = test::CompileSource(R"(
class Model { signal items: Reactive.list<int>? = null; }
const model = Model();
export func main(): Reactive.read<Reactive.list<int>?> { return model.items; }
func mount(): int { Reactive.update(() => { model.items = [42]; }); return 42; }
func clear(): int { Reactive.update(() => { model.items = null; }); return 42; }
)",
                                           isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  HandleScope scope(isolate);
  using Read = ReactiveRead<Nullable<vela::ReactiveList<std::int64_t>>>;
  const auto entry = Entry<Read()>::Bind(*program.instance, "main");
  ASSERT_TRUE(entry);
  const auto read = entry->Call(scope);
  ASSERT_TRUE(read);
  std::vector<std::int64_t> model;
  std::uint32_t commits = 0;
  auto binding = vela::ReactiveListBinding<std::int64_t>::Subscribe(
      scope, *read,
      {
          .commit = [&](HandleScope& handles,
                        const std::optional<vela::ReactiveListDelivery<std::int64_t>>& delivery)
              -> Result<ReactiveCommit> {
            ++commits;
            return ApplyIntegerDelivery(handles, delivery, model);
          },
          .effect = {},
          .cleanup = {},
      });
  ASSERT_TRUE(binding);
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(commits, 1U);
  EXPECT_TRUE(model.empty());
  test::ExpectInteger(*program.instance, kAnswer, "mount");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(model, (std::vector<std::int64_t>{kAnswer}));
  test::ExpectInteger(*program.instance, kAnswer, "clear");
  EXPECT_EQ(isolate.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_TRUE(model.empty());
  EXPECT_EQ(commits, 3U);
  binding->Dispose();
  EXPECT_EQ(isolate.reactivity().graph()->edge_count(), 0U);
}

TEST(ReactiveBindingTest, RegistrationRollsBackAllFallibleAllocations) {
  constexpr std::uint64_t kMaximumAllocations = 64;
  bool completed = false;
  for (std::uint64_t limit = 0; limit < kMaximumAllocations; ++limit) {
    runtime::Isolate isolate(1);
    const auto program = test::CompileSource(R"(
func main(): Reactive.read<int> { signal value = 42; return value; }
)",
                                             isolate);
    ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
    const auto read = test::Execute(*program.instance);
    ASSERT_TRUE(read.Succeeded());
    auto& heap = isolate.heap();
    const runtime::RootRange root(heap, &read.value, 1, std::nullopt);
    heap.SetAllocationCountLimit(limit);
    auto binding = ReactiveReadBinding::Subscribe(
        isolate, read.value,
        {
            .commit = [](runtime::NativeExecution&,
                         runtime::Value) -> std::expected<ReactiveCommit, ExecutionStatus> {
              return ReactiveCommit::Changed;
            },
            .effect = {},
            .cleanup = {},
        });
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    if (binding) {
      binding->Dispose();
      completed = true;
    } else {
      EXPECT_EQ(binding.error(), ExecutionStatus::OutOfMemory);
    }
    heap.Collect();
    if (const auto* graph = isolate.reactivity().graph()) {
      EXPECT_EQ(graph->observer_count(), 0U);
      EXPECT_EQ(graph->edge_count(), 0U);
    }
    if (completed) {
      break;
    }
  }
  EXPECT_TRUE(completed);
}

TEST(ReactiveBindingTest, CancelledHostHandlesStillBlockDestructiveReloadUntilRelease) {
  runtime::Isolate isolate;
  auto program = test::CompileSource(R"(
func main(): Reactive.read<int> { signal value = 42; return value; }
)",
                                     isolate);
  ASSERT_TRUE(program.Succeeded()) << frontend::DiagnosticsText(program.diagnostics);
  const auto read = test::Execute(*program.instance);
  ASSERT_TRUE(read.Succeeded());
  std::optional<ReactiveReadBinding> binding;
  {
    runtime::FutureRunScope run(isolate.scheduler());
    auto subscribed = ReactiveReadBinding::Subscribe(
        isolate, read.value,
        {
            .commit = [](runtime::NativeExecution&,
                         runtime::Value) -> std::expected<ReactiveCommit, ExecutionStatus> {
              ADD_FAILURE() << "closed owner must not commit";
              return ReactiveCommit::Changed;
            },
            .effect = {},
            .cleanup = {},
        });
    ASSERT_TRUE(subscribed);
    binding.emplace(std::move(*subscribed));
    run.Close();
  }
  EXPECT_TRUE(binding->IsDisposed());
  program.instance.reset();
  EXPECT_FALSE(isolate.ReloadBlockers().empty());
  EXPECT_FALSE(isolate.TryStop());
  binding->Dispose();
  EXPECT_TRUE(isolate.ReloadBlockers().empty());
  EXPECT_TRUE(isolate.TryStop());
}

TEST(ReactiveBindingTest, PublicUpdateScopeBlocksDestructionUntilTheMovedScopeExits) {
  runtime::Isolate isolate;
  {
    HandleScope handles(isolate);
    auto update = vela::ReactiveUpdateScope::Enter(handles);
    ASSERT_TRUE(update);
    EXPECT_FALSE(isolate.TryStop());
    auto moved = std::move(*update);
    EXPECT_FALSE(isolate.TryStop());
    EXPECT_EQ(isolate.reactivity().update_depth(), 1U);
  }
  EXPECT_EQ(isolate.reactivity().update_depth(), 0U);
  EXPECT_TRUE(isolate.TryStop());
}

}  // namespace
}  // namespace vela::compiler
