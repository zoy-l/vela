#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <vela/entry.h>
#include <vela/error.h>
#include <vela/handles.h>
#include <vela/reactivity.h>
#include <vela/types.h>

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "compiler/development/development_session.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/test_support/checkpoint_publication.h"
#include "compiler/test_support/development_test_support.h"
#include "runtime/async/future.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/handle_access.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_stack.h"
#include "runtime/reactivity/context.h"

namespace vela::compiler::jit {
namespace {

constexpr std::int64_t kReplacementOffset = 100;

std::string ReactiveSource(std::int64_t offset, std::string_view extra_field = {}) {
  return "class Model { " + std::string(extra_field) + R"(
  signal value: int = 1;
  signal items: Reactive.list<int> = [1];
  computed doubled: int = this.value * 2;
}
const model = Model();
let subscription: WatchSubscription? = null;
let delivered = 0;
func read(): int { return model.doubled + )" +
         std::to_string(offset) + R"(; }
func changed(current: int, previous: int): void { delivered = current + previous + )" +
         std::to_string(offset) + R"(; }
export func start(): void {
  subscription = Reactive.watch(model.doubled, changed);
}
export func makeRead(): Reactive.read<int> {
  const getter = read;
  return getter();
}
export func list(): Reactive.list<int> { return model.items; }
export func change(): void {
  Reactive.update(() => { model.value = 2; model.items.push(2); });
}
export func notified(): int { return delivered; }
func checkpoint(): void {}
export func batched(): int {
  Reactive.update(() => {
    model.value = 3;
    checkpoint();
    model.value = 4;
    model.items.push(4);
  });
  return model.doubled;
}
)";
}

class ReactiveReloadTest : public testing::TestWithParam<NativeCodeTier> {
 protected:
  void SetUp() override {
    DevelopmentOptions options;
    options.gc_threshold = 1;
    options.compilation.tier = GetParam();
    auto session = DevelopmentSession::Create("main.vela", {}, std::move(options));
    ASSERT_TRUE(session);
    session_ = std::move(*session);
  }
  DevelopmentResult Update(std::string source) {
    const auto revision = session_->snapshot()->revision;
    return test::ApplyUpdate(
        *session_,
        {
            .base_revision = revision,
            .changes = {{.path = "main.vela", .text = std::move(source)}},
            .added_roots = {},
        },
        revision == 0 ? DevelopmentOperation::Load : DevelopmentOperation::HotReload);
  }
  DevelopmentSession& session() { return *session_; }

 private:
  std::unique_ptr<DevelopmentSession> session_;
};

TEST_P(ReactiveReloadTest, PreservesSourceListAndCallbackIdentitiesUntilExplicitReadRebinding) {
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(ReactiveSource(0))));
  auto& owner = session().isolate();
  ASSERT_TRUE(session().Invoke("main.vela", "start"));
  HandleScope scope(owner);
  using Read = ReactiveRead<std::int64_t>;
  const auto factory = Entry<Read()>::Bind(owner.native_dispatch(), "main.vela", "makeRead");
  ASSERT_TRUE(factory);
  const auto read = factory->Call(scope);
  ASSERT_TRUE(read);
  const auto get_list =
      Entry<vela::ReactiveList<std::int64_t>()>::Bind(owner.native_dispatch(), "main.vela", "list");
  ASSERT_TRUE(get_list);
  const auto original_list = get_list->Call(scope);
  ASSERT_TRUE(original_list);
  auto pull = vela::ReactiveListSubscription<std::int64_t>::Subscribe(scope, *original_list);
  ASSERT_TRUE(pull);
  const auto initial = pull->Next();
  ASSERT_TRUE(initial);
  ASSERT_TRUE(*initial);
  const auto version = (**initial).end_version();
  ASSERT_TRUE(pull->Acknowledge(version));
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
  EXPECT_EQ(owner.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  ASSERT_NO_FATAL_FAILURE(
      test::ExpectAccepted(Update(ReactiveSource(kReplacementOffset, "prefix: int = 7;"))));
  owner.heap().Collect();
  const auto current_list = get_list->Call(scope);
  ASSERT_TRUE(current_list);
  EXPECT_EQ(internal::HandleAccess::Read(*original_list).AsObject(),
            internal::HandleAccess::Read(*current_list).AsObject());
  ASSERT_TRUE(session().Invoke("main.vela", "change"));
  EXPECT_EQ(owner.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(values, (std::vector<std::int64_t>{2, 4}));
  const auto notified = session().Invoke("main.vela", "notified");
  ASSERT_TRUE(notified);
  EXPECT_EQ(notified->AsInteger(), 6);
  const auto delta = pull->Next();
  ASSERT_TRUE(delta);
  ASSERT_TRUE(*delta);
  EXPECT_FALSE((**delta).IsInitial());
  EXPECT_EQ((**delta).start_version(), version);
  EXPECT_EQ((**delta).end_version(), version + 1);
  ASSERT_TRUE(pull->Acknowledge((**delta).end_version()));
  const auto replacement = factory->Call(scope);
  ASSERT_TRUE(replacement);
  ASSERT_TRUE(binding->Rebind(scope, *replacement));
  EXPECT_EQ(owner.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  EXPECT_EQ(values, (std::vector<std::int64_t>{2, 4, 104}));
}

TEST_P(ReactiveReloadTest, ExistingComputedClosuresKeepTheirVersionAndNewInstancesUseTheNewBody) {
  const auto source = [](std::string_view factor) {
    return "class Model { signal value: int = 2; computed result: int = this.value * " +
           std::string(factor) +
           "; } const model = Model(); "
           "export func keep(): int { return model.value; } "
           "export func existing(): int { return model.result; } "
           "export func fresh(): int { return Model().result; } "
           "export func change(): void { Reactive.update(() => { model.value = 3; }); }";
  };
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(source("2"))));
  ASSERT_TRUE(session().Invoke("main.vela", "keep"));
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(source("3"))));
  const auto existing = session().Invoke("main.vela", "existing");
  ASSERT_TRUE(existing);
  EXPECT_EQ(existing->AsInteger(), 4);
  const auto fresh = session().Invoke("main.vela", "fresh");
  ASSERT_TRUE(fresh);
  EXPECT_EQ(fresh->AsInteger(), 6);
  ASSERT_TRUE(session().Invoke("main.vela", "change"));
  const auto changed = session().Invoke("main.vela", "existing");
  ASSERT_TRUE(changed);
  EXPECT_EQ(changed->AsInteger(), 6);
}

TEST_P(ReactiveReloadTest, ListWatchRetainsItsPayloadLayoutsAndCapturedCallbackAcrossPublication) {
  const auto source = [](std::string_view prefix, std::string_view offset) {
    return std::string(prefix) + R"(
signal rows = [20];
let subscription: WatchSubscription? = null;
let initial: ListBatch<int>? = null;
let delivered = 0;
let calls = 0;
func changed(batch: ListBatch<int>): void {
  calls++;
  if (batch.isInitial) { initial = batch; }
  else { delivered = batch.operation(0).get(0) + )" +
           std::string(offset) + R"(; }
}
export func start(): void { subscription = Reactive.watch(rows, changed); }
export func change(): void { Reactive.update(() => { rows.push(22); }); }
export func verify(): int {
  const saved = initial;
  if (saved == null) { return -1; }
  return calls == 2 && saved.operation(0).get(0) == 20 ? delivered + 20 : -2;
}
)";
  };
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(source("", "0"))));
  auto& owner = session().isolate();
  ASSERT_TRUE(session().Invoke("main.vela", "start"));
  EXPECT_EQ(owner.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  ASSERT_NO_FATAL_FAILURE(
      test::ExpectAccepted(Update(source("class Prefix { value: int = 7; }", "100"))));
  owner.heap().Collect();
  ASSERT_TRUE(session().Invoke("main.vela", "change"));
  EXPECT_EQ(owner.scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  const auto verified = session().Invoke("main.vela", "verify");
  ASSERT_TRUE(verified);
  EXPECT_EQ(verified->AsInteger(), 42);
}

TEST_P(ReactiveReloadTest, RejectsReactiveQualificationPayloadAndContainerChanges) {
  const auto source = [](std::string_view field) {
    return "export class State { " + std::string(field) +
           " } const state = State(); export func keep(): dynamic { return state; }";
  };
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(source("signal value: int = 1;"))));
  ASSERT_TRUE(session().Invoke("main.vela", "keep"));
  for (const auto* field :
       {"value: int = 1;", "computed value: int = 1;", "signal value: bool = true;"}) {
    SCOPED_TRACE(field);
    const auto result = Update(source(field));
    EXPECT_EQ(result.status, DevelopmentStatus::RequiresReload) << result.message;
    EXPECT_EQ(session().snapshot()->revision, 1U);
  }
}

TEST_P(ReactiveReloadTest, ModuleReactiveBindingsRetainTheirStateAndSubscriptionAcrossPublication) {
  const std::string initial_total = "computed total: int = value + 1;";
  const std::string revised_total = "computed total: int = value + 100;";
  const std::string quota = "computed quota: int = 7;";
  const std::string accessors = R"(
let subscription: WatchSubscription? = null;
let delivered = 0;
export func start(): void {
  subscription = Reactive.watch(total, (current, previous) => { delivered = current; });
}
export func advance(): void { Reactive.update(() => { value++; }); }
export func notified(): int { return delivered; }
)";
  ASSERT_NO_FATAL_FAILURE(
      test::ExpectAccepted(Update("signal value: int = 41;" + initial_total + quota + accessors)));
  ASSERT_TRUE(session().Invoke("main.vela", "start"));
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(
      Update("let padding = 0; signal value: int = 99;" + revised_total + quota + accessors)));
  session().isolate().heap().Collect();
  ASSERT_TRUE(session().Invoke("main.vela", "advance"));
  EXPECT_EQ(session().isolate().scheduler().PumpOne(), runtime::FuturePumpStep::Executed);
  const auto delivered = session().Invoke("main.vela", "notified");
  ASSERT_TRUE(delivered);
  EXPECT_EQ(delivered->AsInteger(), 43);

  const auto qualification = Update("let value: int = 41;" + revised_total + quota + accessors);
  const auto signal_diagnostics = frontend::DiagnosticsText(qualification.diagnostics);
  EXPECT_EQ(qualification.status, DevelopmentStatus::RequiresReload) << signal_diagnostics;
  EXPECT_TRUE(signal_diagnostics.contains("value: global reactivity changed"));
  const auto qualification_of_total =
      Update("let padding = 0; signal value: int = 99; const total: int = 42;" + quota + accessors);
  const auto computed_diagnostics = frontend::DiagnosticsText(qualification_of_total.diagnostics);
  EXPECT_EQ(qualification_of_total.status, DevelopmentStatus::RequiresReload)
      << computed_diagnostics;
  EXPECT_TRUE(computed_diagnostics.contains("total: global reactivity changed"));
  const auto payload =
      Update("let padding = 0; signal value: int = 99; computed quota: double = 7.0;" +
             revised_total + accessors);
  EXPECT_EQ(payload.status, DevelopmentStatus::RequiresReload)
      << payload.message << frontend::DiagnosticsText(payload.diagnostics);
}

TEST_P(ReactiveReloadTest, RejectsListArrayReplacement) {
  const auto source = [](std::string_view container) {
    return "export class State { signal items: " + std::string(container) +
           " = [1]; } const state = State(); export func keep(): dynamic { return state; }";
  };
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(source("Reactive.list<int>"))));
  ASSERT_TRUE(session().Invoke("main.vela", "keep"));
  const auto replaced = Update(source("int[]"));
  EXPECT_EQ(replaced.status, DevelopmentStatus::RequiresReload) << replaced.message;
}

TEST_P(ReactiveReloadTest, RejectsChangedStructPayloadLayouts) {
  const std::string suffix =
      " class State { signal point: Point; } const state = State(point: Point(x: 1)); "
      "export func keep(): dynamic { return state; }";
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update("struct Point { x: int; }" + suffix)));
  ASSERT_TRUE(session().Invoke("main.vela", "keep"));
  const std::string replacement = "struct Point { x: int; y: int = 0; }" + suffix;
  const auto result = Update(replacement);
  EXPECT_EQ(result.status, DevelopmentStatus::RequiresReload) << result.message;
}

TEST_P(ReactiveReloadTest, HoldsPublicationUntilTheOutermostReactiveBatchIsSealed) {
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(ReactiveSource(0))));
  auto candidate = session().Prepare(
      {
          .base_revision = session().snapshot()->revision,
          .changes =
              {
                  {
                      .path = "main.vela",
                      .text = ReactiveSource(kReplacementOffset, "prefix: int = 7;"),
                  },
              },
          .added_roots = {},
      },
      DevelopmentOperation::HotReload);
  ASSERT_TRUE(candidate);
  test::CheckpointPublication publication(session());
  publication.Stage(std::move(*candidate));
  session().SetDebugger(&publication);
  const auto result = session().Invoke("main.vela", "batched");
  session().SetDebugger(nullptr);
  ASSERT_TRUE(result);
  EXPECT_EQ(result->AsInteger(), 8);
  EXPECT_FALSE(publication.HasPending());
  EXPECT_EQ(publication.result().status, DevelopmentStatus::WaitingForSafepoint);
  EXPECT_EQ(session().Pump().status, DevelopmentStatus::Accepted);
  EXPECT_EQ(session().snapshot()->revision, 2U);
  EXPECT_EQ(session().isolate().reactivity().update_depth(), 0U);
}

TEST_P(ReactiveReloadTest, ActiveFramesOnSeveralStackSegmentsRecoverAcrossPublicationAndGc) {
  const auto source = [](std::int64_t increment) {
    return R"(
class Token { const depth: int; const text: string; }
const tokens: Token[] = [];
let bodies = 0;
func checkpoint(): void {}
func descend(depth: int): int {
  bodies++;
  const token = Token(depth: depth, text: 'depth:${depth}'.toUpperCase());
  let value = 0;
  if (depth == 0) { checkpoint(); }
  else { value = recursive(depth - 1); }
  tokens.push(token);
  return value + )" +
           std::to_string(increment) + R"(;
}
let recursive = descend;
export func work(): int { recursive = descend; bodies = 0; tokens.clear(); return recursive(800); }
export func verify(): int {
  if (bodies != 801 || tokens.length != 801) { return -1; }
  let sum = 0;
  for (const token in tokens) { sum += token.depth; }
  return sum == 320400 && tokens[0].text == 'DEPTH:0' && tokens[800].text == 'DEPTH:800' ? 42 : -2;
}
)";
  };
  ASSERT_NO_FATAL_FAILURE(test::ExpectAccepted(Update(source(1))));
  auto candidate = session().Prepare(
      {
          .base_revision = session().snapshot()->revision,
          .changes = {{.path = "main.vela", .text = source(2)}},
          .added_roots = {},
      },
      DevelopmentOperation::HotReload);
  ASSERT_TRUE(candidate);
  test::CheckpointPublication publication(session());
  publication.Stage(std::move(*candidate));
  session().SetDebugger(&publication);
  struct Invocation {
    DevelopmentSession* session = nullptr;
    std::int64_t value = 0;
  } invocation{.session = &session()};
  const auto invoke = +[](void* argument) noexcept -> std::uint8_t {
    auto& call = *static_cast<Invocation*>(argument);
    auto& session = *call.session;
    // 额外预留宿主空间，让较小的基线帧也必然在逻辑上限之前跨段。
    std::byte stack_slot{};
    constexpr std::uintptr_t kCallerBudgetBytes = std::size_t{32} * 1024;
    session.isolate().native_control().state().callback_stack_limit =
        std::bit_cast<std::uintptr_t>(&stack_slot) - kCallerBudgetBytes;
    const auto result = session.Invoke("main.vela", "work");
    EXPECT_TRUE(result);
    if (!result) {
      return static_cast<std::uint8_t>(ExecutionStatus::NativeFailure);
    }
    call.value = result->AsInteger();
    return static_cast<std::uint8_t>(ExecutionStatus::Returned);
  };
  auto& owner = session().isolate();
  auto& pool = owner.native_control().state().stack_pool;
  const auto status = pool.Invoke(invoke, &invocation);
  session().SetDebugger(nullptr);
  ASSERT_EQ(status, static_cast<std::uint8_t>(ExecutionStatus::Returned));
  EXPECT_EQ(invocation.value, 801);
  EXPECT_GE(pool.segment_count(), 2U);
  EXPECT_FALSE(publication.HasPending());
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  owner.heap().Collect();
  const auto first = session().Invoke("main.vela", "verify");
  ASSERT_TRUE(first);
  EXPECT_EQ(first->AsInteger(), 42);
  ASSERT_EQ(pool.Invoke(invoke, &invocation), static_cast<std::uint8_t>(ExecutionStatus::Returned));
  EXPECT_EQ(invocation.value, 1602);
  owner.heap().Collect();
  const auto second = session().Invoke("main.vela", "verify");
  ASSERT_TRUE(second);
  EXPECT_EQ(second->AsInteger(), 42);
}

INSTANTIATE_TEST_SUITE_P(NativeTiers,
                         ReactiveReloadTest,
                         testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));

}  // namespace
}  // namespace vela::compiler::jit
