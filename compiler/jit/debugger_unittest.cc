#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "base/builtin.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/development/development_session.h"
#include "compiler/ir/ir.h"
#include "compiler/jit/test_support.h"
#include "compiler/native/native_roots.h"
#include "compiler/test_support/checkpoint_publication.h"
#include "runtime/async/future.h"
#include "runtime/heap/host_root.h"
#include "runtime/native/native_debugger.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/strings/string.h"

namespace vela::compiler::jit {
namespace {

constexpr std::int64_t kStructAnswer = 42;
constexpr std::string_view kReloadStructCounter = R"(
struct Counter {
  value: int;
  text: string;
  advance(): void {
    this.value++;
    checkpoint();
    this.text = 'kept'.toUpperCase();
    this.value++;
  }
}
func checkpoint(): void {}
)";
constexpr std::string_view kReloadStructHolder =
    "const holder = Holder(before: 10, counter: Counter(value: 1, text: ''), after: 20);\n";

struct DebugFrameSnapshot final {
  FunctionIdentity identity;
  std::string name;
  std::string source;
};

struct DebugSnapshot final {
  std::vector<DebugFrameSnapshot> frames;
  bool initializing = false;
};

struct JitDebuggerTest : public testing::TestWithParam<NativeCodeTier>,
                         public runtime::NativeDebugger {
  void SetUp() override { Initialize(native::NativeDebugging::Safepoints); }

  void Initialize(native::NativeDebugging debugging) {
    DevelopmentOptions options;
    options.compilation.tier = GetParam();
    options.compilation.debugging = debugging;
    auto created = DevelopmentSession::Create("main.vela", {}, std::move(options));
    ASSERT_TRUE(created);
    session_ = std::move(*created);
    session_->SetDebugger(this);
  }

  [[nodiscard]] std::expected<DevelopmentCandidate, DevelopmentResult> Prepare(
      std::string source) const {
    return session_->Prepare(
        {
            .base_revision = session_->snapshot()->revision,
            .changes = {{.path = "main.vela", .text = std::move(source)}},
            .added_roots = {},
        },
        DevelopmentOperation::HotReload);
  }

  void Load(std::string source) const {
    auto candidate = Prepare(std::move(source));
    ASSERT_TRUE(candidate);
    ASSERT_EQ(session_->Submit(std::move(*candidate)).status,
              DevelopmentStatus::WaitingForSafepoint);
    ASSERT_EQ(session_->Pump().status, DevelopmentStatus::Accepted);
  }

  void ExpectMaterialized(const DevelopmentResult& result, std::uint64_t objects) const {
    EXPECT_EQ(result.status, DevelopmentStatus::Accepted) << result.message;
    EXPECT_EQ(result.timings.publication.materialized_objects,
              GetParam() == NativeCodeTier::Optimized ? objects : 0U);
    session_->isolate().heap().Collect();
    EXPECT_EQ(session_->code_resources().images, 1U);
  }

  void ExpectDeoptimization() const {
    EXPECT_EQ(session_->isolate().native_dispatch().deoptimized_frames() != 0,
              GetParam() == NativeCodeTier::Optimized);
  }

  void StageAtCheckpoint(compiler::test::CheckpointPublication& publication,
                         DevelopmentCandidate candidate) {
    publication.Stage(std::move(candidate));
    paused_ = [&publication](const runtime::NativeDebugContext& context) {
      publication.AtSafepoint(context);
    };
  }

  void PublishDuringCaller(std::string replacement, std::int64_t expected) {
    auto candidate = Prepare(std::move(replacement));
    ASSERT_TRUE(candidate);
    compiler::test::CheckpointPublication publication(*session_);
    StageAtCheckpoint(publication, std::move(*candidate));
    const auto previous = session_->Invoke("main.vela", "caller");
    paused_ = {};
    ASSERT_TRUE(previous);
    EXPECT_EQ(previous->AsInteger(), expected);
    EXPECT_FALSE(publication.HasPending());
    EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
    ExpectDeoptimization();
  }

  void ExpectCurrentCallerAndTwoBatchResources(std::int64_t expected) const {
    const auto current = session_->Invoke("main.vela", "caller");
    ASSERT_TRUE(current);
    EXPECT_EQ(current->AsInteger(), expected);
    session_->isolate().heap().Collect();
    // checkpoint 复用首批代码，更新后的被调函数和 caller 由第二批提供。
    EXPECT_EQ(session_->code_resources().batches, 2U);
    EXPECT_EQ(session_->code_resources().images, 1U);
  }

  void ExpectRepeatedCallPublication(const std::string& before,
                                     const std::string& after,
                                     const std::string& caller) {
    const std::string common =
        "let calls = 0; func checkpoint(): void {} "
        "export func count(): int { return calls; } ";
    ASSERT_NO_FATAL_FAILURE(Load(common + before + caller));
    constexpr std::int64_t kPublishedResult = 12;
    constexpr std::int64_t kCurrentResult = 14;
    ASSERT_NO_FATAL_FAILURE(PublishDuringCaller(common + after + caller, kPublishedResult));
    const auto calls = session_->Invoke("main.vela", "count");
    ASSERT_TRUE(calls);
    EXPECT_EQ(calls->AsInteger(), 4);
    ExpectCurrentCallerAndTwoBatchResources(kCurrentResult);
  }

  void ExpectRejected(const DevelopmentResult& result, DevelopmentStatus status) const {
    EXPECT_EQ(result.status, status) << result.message;
    EXPECT_EQ(session_->snapshot()->revision, 1U);
    EXPECT_EQ(session_->isolate().native_dispatch().deoptimized_frames(), 0U);
    session_->isolate().heap().Collect();
    EXPECT_EQ(session_->code_resources().images, 1U);
  }

  void AtSafepoint(const runtime::NativeDebugContext& context) noexcept override {
    if (paused_) {
      paused_(context);
    }
    session_->isolate().heap().Collect();
    DebugSnapshot snapshot;
    snapshot.initializing = session_->isolate().native_control().IsInitializing();
    for (const auto& frame : context.frames()) {
      snapshot.frames.push_back({
          .identity = frame.identity(),
          .name = std::string(frame.name()),
          .source = std::string(frame.source_text()),
      });
    }
    snapshots_.push_back(std::move(snapshot));
  }

  [[nodiscard]] const DebugSnapshot* Find(std::string_view name, std::uint64_t revision) const {
    const auto found = std::ranges::find_if(snapshots_, [&](const auto& snapshot) {
      const auto& frame = snapshot.frames.front();
      return frame.name == name && frame.identity.revision == revision;
    });
    return found == snapshots_.end() ? nullptr : &*found;
  }

  std::unique_ptr<DevelopmentSession> session_;
  std::function<void(const runtime::NativeDebugContext&)> paused_;
  std::vector<DebugSnapshot> snapshots_;
};

struct JitSourceLineTest : public JitDebuggerTest {
  void SetUp() override { Initialize(native::NativeDebugging::SourceLines); }
};

TEST_P(JitDebuggerTest, StructSnapshotsSurviveCollectionAtEveryInstruction) {
  Initialize(native::NativeDebugging::Instructions);
  Load(R"(
struct NamedValue { text: string; value: int; }
func add(first: dynamic, second: dynamic): int {
  const garbage = 'temporary'.toUpperCase();
  return (first.value as int) + (second.value as int);
}
export func caller(): int {
  let first = NamedValue(text: 'first'.toUpperCase(), value: 20);
  const second = NamedValue(text: 'second'.toUpperCase(), value: 22);
  first.value++;
  return add(first, second) - 1;
}
)");
  const auto result = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(result) << ExecutionStatusName(result.error());
  EXPECT_EQ(result->AsInteger(), 42);
}

TEST_P(JitDebuggerTest, ReloadRestoresStructValuesAndReferenceLeavesWithoutReplay) {
  const std::string common = R"(
struct Position { x: int; y: int; }
struct Body { position: Position; text: string; }
func checkpoint(): void {}
)";
  Load(common + R"(
export func caller(): int {
  let body = Body(position: Position(x: 20, y: 21), text: 'a'.toUpperCase());
  body.position.x++;
  checkpoint();
  return body.position.x + body.position.y + body.text.length - 1;
}
)");
  PublishDuringCaller(common + "export func caller(): int { return 0; }", kStructAnswer);
}

TEST_P(JitDebuggerTest, StructMethodsKeepNewReferenceLeavesRootedAtEveryInstruction) {
  Initialize(native::NativeDebugging::Instructions);
  Load(R"(
struct Counter {
  value: int;
  text: string;
  advance(observe: () => void): void {
    this.text = 'kept'.toUpperCase();
    this.value++;
    observe();
    this.value++;
  }
}

struct Pair { counter: Counter; other: int; }
export func caller(): int {
  let local = Counter(value: 1, text: '');
  local.advance(() => {});
  let pair = Pair(counter: local, other: 0);
  pair.counter.advance(() => { pair.other = pair.counter.value; });
  const items: Pair?[] = [pair];
  items[0]?.counter?.advance(() => {
    for (let i = 0; i < 8; i++) { items.push(null); }
  });
  const first = items[0] as Pair;
  if (local.value != 3 || pair.counter.value != 5 || first.counter.value != 7) { return -1; }
  return first.counter.text == 'KEPT' && pair.other == 4 ? 42 : -2;
}
)");
  const auto result = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(result) << ExecutionStatusName(result.error());
  EXPECT_EQ(result->AsInteger(), 42);
}

TEST_P(JitDebuggerTest, InlinedStructMethodPublicationPreservesActiveWritesAndUpdatesNextCall) {
  const std::string caller =
      "export func caller(): int { const values = [Counter(value: 0)]; "
      "for (let i = 0; i < 4; i++) { values[0].advance(); } return values[0].value; }";
  Load("struct Counter { value: int; advance(): void { this.value += 1; } } " + caller);
  auto candidate =
      Prepare("struct Counter { value: int; advance(): void { this.value += 2; } } " + caller);
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.top_frame().name().ends_with(".advance") && publication.HasPending()) {
      publication.PublishPending();
    }
  };
  const auto result = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(result) << ExecutionStatusName(result.error());
  EXPECT_EQ(result->AsInteger(), 7);
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  const auto current = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(current);
  EXPECT_EQ(current->AsInteger(), 8);
  ExpectDeoptimization();
}

TEST_P(JitDebuggerTest, ReloadInsideStructFieldMethodResolvesMigratedStorage) {
  const std::string common = std::string(kReloadStructCounter) + std::string(kReloadStructHolder) +
                             R"(export func caller(): int {
  holder.counter.advance();
  return holder.counter.text == 'KEPT' ? holder.before + holder.after + holder.counter.value + 9 : -1;
}
)";
  Load("class Holder { before: int; counter: Counter; after: int; }" + common);
  PublishDuringCaller("class Holder { after: int; counter: Counter; before: int; }" + common,
                      kStructAnswer);
}

TEST_P(JitDebuggerTest, ReloadInsideStructMethodPreservesCallerLocationsAndMigratedFields) {
  const std::string value(kReloadStructCounter);
  const std::string entries =
      "\n" + std::string(kReloadStructHolder) + R"(export func caller(): int {
  if (holder.counter.value != 1) { return -3; }
  let local = Counter(value: 10, text: '');
  local.advance();
  holder.counter.advance();
  if (local.value != 12 || local.text != 'KEPT') { return -1; }
  if (holder.counter.value != 3 || holder.counter.text != 'KEPT') { return -2; }
  return holder.before + holder.after + local.value;
}
)";
  Load(value + "class Holder { before: int; counter: Counter; after: int; }" + entries);
  auto replacement = entries;
  constexpr std::string_view original_return = "return holder.before + holder.after + local.value;";
  const auto result = replacement.find(original_return);
  ASSERT_NE(result, std::string::npos);
  replacement.replace(result, original_return.size(),
                      "return holder.before + holder.after + local.value + 1;");
  PublishDuringCaller(
      value + "class Holder { after: int; counter: Counter; before: int; }" + replacement,
      kStructAnswer);
}

TEST_P(JitSourceLineTest, ReloadAtAnArithmeticSourceLineRestoresVirtualFieldsWithoutReplay) {
  Load(
      "class Box { value: int; text: string; }\n"
      "export func caller(): int {\n"
      "  const box = Box(value: 38, text: 'a' + 'b');\n"
      "  box.value += 2;\n"
      "  box.value += 1;\n"
      "  return box.value + box.text.length - 1;\n"
      "}\n");
  auto candidate = Prepare(
      "class Box { value: int; text: string; added: int = 2; }\n"
      "export func caller(): int { return 0; }\n");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  const auto& published = publication.result();
  constexpr std::uint32_t kReloadLine = 5;
  paused_ = [&](const runtime::NativeDebugContext& context) {
    const auto& frame = context.top_frame();
    const auto location = frame.location();
    if (frame.name() == "caller" && location.line == kReloadLine) {
      publication.PublishPending();
    }
  };
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << ExecutionStatusName(value.error());
  EXPECT_FALSE(publication.HasPending());
  EXPECT_EQ(value->AsInteger(), 42);
  ExpectMaterialized(published, 1);
}

TEST_P(JitDebuggerTest, PublishingWhilePausedPreservesOldFrameSourcesAndCallsTheLatestCode) {
  const std::string old_source =
      "func read(): int { return 40; } "
      "export func caller(): int { return read() + 2; }";
  Load(old_source);
  const std::string new_source =
      "func read(): int { return 100; } "
      "export func caller(): int { return 0; }";
  auto prepared = Prepare(new_source);
  ASSERT_TRUE(prepared);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*prepared));
  const auto& committed = publication.result();
  paused_ = [&](const runtime::NativeDebugContext&) { publication.PublishPending(); };
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << static_cast<std::uint32_t>(value.error());
  EXPECT_EQ(value->AsInteger(), 102);
  EXPECT_EQ(committed.status, DevelopmentStatus::Accepted);
  const auto* read = Find("read", 2);
  ASSERT_NE(read, nullptr);
  ASSERT_EQ(read->frames.size(), 2U);
  EXPECT_EQ(read->frames.front().source, new_source);
  EXPECT_EQ(read->frames.back().source, old_source);
  EXPECT_EQ(read->frames.back().identity.revision, 1U);
  session_->isolate().heap().Collect();
  EXPECT_EQ(session_->code_resources().images, 1U);
}

TEST_P(JitDebuggerTest, AttachingAfterWarmingReflectionCachesObservesTheCalledMethod) {
  session_->SetDebugger(nullptr);
  Load(R"(
[Reflect]
class Box { value: int = 40; read(value: int): int { return this.value + value; } }
const receiver = Box();
const method = Reflect.typeInfo<Box>().findMethod('read');
const arguments = CallArguments(items: [CallArgument(value: 2)]);
export func caller(): int {
  const target = method;
  if (target == null) { return -1; }
  const result = target.invoke(receiver, arguments);
  if (result is int) { return result; }
  return -2;
}
)");
  for (int iteration = 0; iteration < 2; ++iteration) {
    const auto warm = session_->Invoke("main.vela", "caller");
    ASSERT_TRUE(warm);
    EXPECT_EQ(warm->AsInteger(), 42);
  }
  snapshots_.clear();
  session_->SetDebugger(this);
  const auto result = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(result);
  EXPECT_EQ(result->AsInteger(), 42);
  const auto observed = std::ranges::any_of(snapshots_, [](const auto& snapshot) {
    return snapshot.frames.front().name.ends_with(".read");
  });
  EXPECT_TRUE(observed);
}

TEST_P(JitDebuggerTest, RecursiveFramesRecoverWithoutReplayingCompletedCalls) {
  Load(
      "func descend(depth: int): int { "
      "if (depth == 0) { return 1; } return descend(depth - 1) + 1; } "
      "export func run(): int { return descend(3); }");
  auto candidate = Prepare(
      "func descend(depth: int): int { return 100; } "
      "export func run(): int { return descend(3); }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.frames().size() == 3 && context.top_frame().name() == "descend") {
      publication.PublishPending();
    }
  };
  const auto result = session_->Invoke("main.vela", "run");
  ASSERT_TRUE(result) << ExecutionStatusName(result.error());
  EXPECT_EQ(result->AsInteger(), 102);
  EXPECT_FALSE(publication.HasPending());
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  const auto* updated = Find("descend", 2);
  ASSERT_NE(updated, nullptr);
  ASSERT_EQ(updated->frames.size(), 4U);
  EXPECT_EQ(updated->frames.at(1).identity.revision, 1U);
  EXPECT_EQ(updated->frames.at(2).identity.revision, 1U);
  session_->isolate().heap().Collect();
  EXPECT_EQ(session_->code_resources().images, 1U);
}

TEST_P(JitDebuggerTest, TypedJSONSessionsKeepPlansAndPartialValuesAcrossPublication) {
  const std::string common = "func checkpoint(): void {} ";
  Load(common +
       "class Item { value: int = 20; constructor { checkpoint(); } } "
       "export func decode(): int { const items = JSON.parse<Item[]>('[{},{}]'); "
       "return items[0].value + items[1].value; }");
  auto candidate = Prepare(common +
                           "class Item { value: int = 22; constructor { checkpoint(); } } "
                           "export func decode(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto result = session_->Invoke("main.vela", "decode");
  ASSERT_TRUE(result) << ExecutionStatusName(result.error());
  EXPECT_EQ(result->AsInteger(), 42);
  EXPECT_FALSE(publication.HasPending());
  EXPECT_EQ(session_->snapshot()->revision, 2U);
  EXPECT_EQ(session_->Invoke("main.vela", "decode")->AsInteger(), 0);
  session_->isolate().heap().Collect();
  EXPECT_EQ(session_->code_resources().images, 1U);
}

TEST_P(JitDebuggerTest, RecoveredCallersKeepScalarValuesComputedBeforeTheEnteredCall) {
  Load(
      "let calls = 0; "
      "func descend(depth: int): int { calls += 1; if (depth == 0) { return 1; } "
      "const scale = depth + 2; const offset = depth * 7; "
      "return descend(depth - 1) * scale + offset; } "
      "export func run(): int { return descend(3); } "
      "export func count(): int { return calls; }");
  auto candidate = Prepare(
      "let calls = 0; func descend(depth: int): int { calls += 100; return 1000; } "
      "export func run(): int { return 0; } export func count(): int { return calls; }");
  ASSERT_TRUE(candidate);
  // run 与 descend(3..0) 均在栈上时发布；三层调用方各自保留调用前的 scale 与 offset。
  constexpr std::size_t kDeepestFrames = 5;
  constexpr std::int64_t kOldResult = 291;
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.frames().size() == kDeepestFrames && context.top_frame().name() == "descend") {
      publication.PublishPending();
    }
  };
  const auto result = session_->Invoke("main.vela", "run");
  ASSERT_TRUE(result) << ExecutionStatusName(result.error());
  EXPECT_EQ(result->AsInteger(), kOldResult);
  EXPECT_FALSE(publication.HasPending());
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  const auto calls = session_->Invoke("main.vela", "count");
  ASSERT_TRUE(calls);
  EXPECT_EQ(calls->AsInteger(), 4);
  ExpectDeoptimization();
}

TEST_P(JitDebuggerTest, InitializationCanPauseButPublicationWaitsUntilItsStateIsComplete) {
  Load(
      "let value = initial(); func initial(): int { return 42; } "
      "export func read(): int { return value; }");
  auto prepared = Prepare(
      "let value = initial(); func initial(): int { return 100; } "
      "export func read(): int { return value + 1; }");
  ASSERT_TRUE(prepared);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*prepared));
  const auto& while_initializing = publication.result();
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.frames().front().name() == "initial") {
      publication.PublishPending();
    }
  };
  const auto old = session_->Invoke("main.vela", "read");
  ASSERT_TRUE(old);
  EXPECT_EQ(old->AsInteger(), 42);
  EXPECT_EQ(while_initializing.status, DevelopmentStatus::WaitingForSafepoint);
  EXPECT_EQ(while_initializing.revision, 1U);
  const auto* initial = Find("initial", 1);
  ASSERT_NE(initial, nullptr);
  EXPECT_TRUE(initial->initializing);
  const auto current = session_->Invoke("main.vela", "read");
  ASSERT_TRUE(current);
  EXPECT_EQ(current->AsInteger(), 43);
}

TEST_P(JitDebuggerTest, ArrayGrowthReloadsStorageAndResumesAfterTheCompletedAppend) {
  const std::string common =
      "export func make(): int[] { return []; } "
      "export func run(values: int[]): int { return values.push(2) + read(); } ";
  Load(common + "func read(): int { return 40; }");
  const auto created = session_->Invoke("main.vela", "make");
  ASSERT_TRUE(created);
  const auto array_storage = runtime::HostRoot::Create(session_->isolate(), *created);
  ASSERT_TRUE(array_storage);
  const auto& array = *array_storage;
  const auto capacity = runtime::Heap::ArrayCapacity(*array.value().AsObject());
  ASSERT_TRUE(capacity);
  for (std::uint32_t index = 0; index < *capacity; ++index) {
    ASSERT_TRUE(session_->isolate().heap().PushArray(*array.value().AsObject(),
                                                     runtime::Value::Integer(0)));
  }
  const auto& functions = session_->snapshot()->program->functions;
  const auto function = std::ranges::find(functions, "run", &ir::Function::name);
  ASSERT_NE(function, functions.end());
  const auto& code = function->instructions;
  const auto push = std::ranges::find_if(code, [](const auto& instruction) {
    return instruction.opcode == Opcode::BuiltinCall &&
           instruction.index == static_cast<std::uint32_t>(Builtin::ArrayPush);
  });
  ASSERT_NE(push, code.end());
  const auto position = static_cast<std::uint32_t>(push - code.begin());
  auto candidate = Prepare(common + "func read(): int { return 41; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  bool grew = false;
  paused_ = [&](const runtime::NativeDebugContext& context) {
    const auto& frame = context.top_frame();
    if (frame.name() != "run") {
      return;
    }
    if (frame.instruction() == position && !grew) {
      grew = true;
      EXPECT_TRUE(session_->isolate().heap().PushArray(*array.value().AsObject(),
                                                       runtime::Value::Integer(40)));
    } else if (frame.instruction() == position + 1) {
      publication.PublishPending();
    }
  };
  const std::array arguments{array.value()};
  const auto result = session_->Invoke("main.vela", "run", arguments);
  ASSERT_TRUE(result);
  EXPECT_TRUE(grew);
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  EXPECT_EQ(result->AsInteger(), *capacity + 43);
  const auto length = runtime::Heap::ArrayLength(*array.value().AsObject());
  ASSERT_TRUE(length);
  ASSERT_EQ(*length, *capacity + 2);
  EXPECT_EQ(
      session_->isolate().heap().GetElement(*array.value().AsObject(), *capacity)->AsInteger(), 40);
  EXPECT_EQ(
      session_->isolate().heap().GetElement(*array.value().AsObject(), *capacity + 1)->AsInteger(),
      2);
}

TEST_P(JitDebuggerTest, PausedInitializerConsumesControlCommandsBeforeItCanPublish) {
  Load(
      "let value = initial(); func initial(): int { return 42; } "
      "export func read(): int { return value; }");
  bool consumed = false;
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.frames().front().name() != "initial") {
      return;
    }
    ASSERT_TRUE(session_->safepoint_endpoint().Post([&] { consumed = true; }));
    (void)session_->Pump();
    EXPECT_TRUE(consumed);
  };
  const auto result = session_->Invoke("main.vela", "read");
  ASSERT_TRUE(result);
  EXPECT_EQ(result->AsInteger(), 42);
  EXPECT_TRUE(consumed);
}

TEST_P(JitDebuggerTest, DeletingAPastFieldAccessKeepsAnActiveCallersRootedLocalValue) {
  Load(
      "class Box { value: string = 'retained local'; } "
      "func checkpoint(): void {} "
      "export func make(): Box { return Box(); } "
      "export func read(box: Box): string { const value = box.value; checkpoint(); return value; "
      "}");
  const auto made = session_->Invoke("main.vela", "make");
  ASSERT_TRUE(made);
  const auto box_storage = runtime::HostRoot::Create(session_->isolate(), *made);
  ASSERT_TRUE(box_storage);
  const auto& box = *box_storage;
  auto candidate = Prepare(
      "class Box {} func checkpoint(): void {} "
      "export func make(): Box { return Box(); } "
      "export func read(box: Box): string { return 'new'; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto& published = publication.result();
  const auto old = session_->Invoke("main.vela", "read", std::array{box.value()});
  ASSERT_TRUE(old);
  EXPECT_EQ(published.status, DevelopmentStatus::Accepted);
  EXPECT_EQ(old->AsString()->value(), "retained local");
  const auto current = session_->Invoke("main.vela", "read", std::array{box.value()});
  ASSERT_TRUE(current);
  EXPECT_EQ(current->AsString()->value(), "new");
}

TEST_P(JitDebuggerTest, AnAlreadyResolvedMethodCallDoesNotRetainItsOldLookupBinding) {
  Load(
      "func checkpoint(): void {} "
      "class Box { read(): int { checkpoint(); return 42; } } "
      "export func make(): Box { return Box(); } "
      "export func invoke(box: Box): int { return box.read(); }");
  const auto made = session_->Invoke("main.vela", "make");
  ASSERT_TRUE(made);
  const auto box_storage = runtime::HostRoot::Create(session_->isolate(), *made);
  ASSERT_TRUE(box_storage);
  const auto& box = *box_storage;
  auto candidate = Prepare(
      "func checkpoint(): void {} "
      "class Box { static read(): int { return 100; } } "
      "export func make(): Box { return Box(); } "
      "export func invoke(box: Box): int { return Box.read(); }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto& published = publication.result();
  const auto old = session_->Invoke("main.vela", "invoke", std::array{box.value()});
  ASSERT_TRUE(old);
  EXPECT_EQ(published.status, DevelopmentStatus::Accepted);
  EXPECT_EQ(old->AsInteger(), 42);
  const auto current = session_->Invoke("main.vela", "invoke", std::array{box.value()});
  ASSERT_TRUE(current);
  EXPECT_EQ(current->AsInteger(), 100);
}

TEST_P(JitDebuggerTest, DeoptimizationDoesNotRepeatAnEnteredCallOrRunTheNewCallerBody) {
  Load(
      "let calls = 0; func checkpoint(): void {} "
      "func leaf(): int { calls += 1; checkpoint(); return 40; } "
      "func read(): int { return 1; } "
      "export func caller(): int { const value = leaf(); return value + read(); } "
      "export func count(): int { return calls; }");
  auto candidate = Prepare(
      "let calls = 0; func checkpoint(): void {} func leaf(): int { calls += 100; return 100; } "
      "func read(): int { return 2; } export func caller(): int { return 0; } "
      "export func count(): int { return calls; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value);
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  EXPECT_EQ(value->AsInteger(), 42);
  const auto calls = session_->Invoke("main.vela", "count");
  ASSERT_TRUE(calls);
  EXPECT_EQ(calls->AsInteger(), 1);
  ExpectDeoptimization();
}

TEST_P(JitDebuggerTest, RepeatedPureCallsUseNewBodiesAfterActiveFramePublication) {
  const std::string caller =
      "export func caller(): int { let sum = 0; "
      "for (let i = 0; i < 4; i++) { "
      "sum += step(i); calls++; if (i == 1) { checkpoint(); } } return sum; }";
  ASSERT_NO_FATAL_FAILURE(
      ExpectRepeatedCallPublication("func step(value: int): int { return value + 1; } ",
                                    "func step(value: int): int { return value + 2; } ", caller));
}

TEST_P(JitDebuggerTest, GuardedReadonlyCallsRecoverAcrossPublicationWithLiveArrayRoots) {
  const std::string common = "func checkpoint(): void {} ";
  const std::string caller =
      "export func caller(): int { const values = [7]; let sum = 0; "
      "for (let row = 0; row < 4; row++) { sum += read(values, 1, row); "
      "if (row == 1) { checkpoint(); } } return sum; }";
  const std::string reader =
      "func read(values: int[], count: int, row: int): int { let sum = 0; "
      "for (let i = 0; i < count; i++) { sum += values[i]; } return sum + row + ";
  Load(common + reader + "1; } " + caller);
  // 安全点回调会强制 GC；非零数组元素必须在发布和恢复后仍参与结果。
  constexpr std::int64_t kPublishedResult = 40;
  constexpr std::int64_t kCurrentResult = 42;
  PublishDuringCaller(common + reader + "2; } " + caller, kPublishedResult);
  ExpectCurrentCallerAndTwoBatchResources(kCurrentResult);
}

TEST_P(JitDebuggerTest, RepeatedScalarFieldMethodsUsePublishedBodiesWithoutReplayingWrites) {
  const std::string caller =
      "const object = Counter(); export func caller(): int { let sum = 0; "
      "for (let i = 0; i < 4; i++) { sum += object.step(i); calls++; "
      "if (i == 1) { checkpoint(); } } return sum; }";
  ASSERT_NO_FATAL_FAILURE(ExpectRepeatedCallPublication(
      "class Counter { value: int = 0; "
      "step(value: int): int { this.value = value; return this.value + 1; } } ",
      "class Counter { value: int = 0; "
      "step(value: int): int { this.value = value; return this.value + 2; } } ",
      caller));
}

TEST_P(JitDebuggerTest, MapLiteralDeoptimizationKeepsTheMapAndPendingKeyWithoutReplay) {
  const std::string common =
      "let calls = 0; func checkpoint(): void {} "
      "func key(): string { calls++; return 'answer'; } "
      "export func count(): int { return calls; } ";
  Load(common +
       "func item(): int { calls++; checkpoint(); return 40; } "
       "export func caller(): int { const map = [key(): item(), 'extra': 2]; "
       "return (map.get('answer') ?? 0) + (map.get('extra') ?? 0); }");
  auto candidate = Prepare(common +
                           "func item(): int { calls += 100; return 100; } "
                           "export func caller(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value);
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  EXPECT_EQ(value->AsInteger(), 42);
  EXPECT_EQ(session_->Invoke("main.vela", "count")->AsInteger(), 2);
  ExpectDeoptimization();
}

TEST_P(JitDebuggerTest, DeoptimizationPreservesThePendingExceptionAtTheOutermostRecovery) {
  Load(
      "class Failure { value: int; } func checkpoint(): void {} "
      "func leaf(): int { checkpoint(); throw Failure(value: 40); } "
      "func read(): int { return 1; } export func caller(): int { try { return leaf(); } "
      "catch (error: Failure) { return error.value + read(); } }");
  auto candidate = Prepare(
      "class Failure { value: int; } func checkpoint(): void {} "
      "func leaf(): int { return 100; } func read(): int { return 2; } "
      "export func caller(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << static_cast<std::uint32_t>(value.error());
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  EXPECT_EQ(value->AsInteger(), 42);
}

TEST_P(JitDebuggerTest, GenericInterfaceMethodFramesKeepConcreteTypesDuringDeoptimization) {
  Load(
      "let calls = 0; func checkpoint(): void {} "
      "interface Reader<T> { read<U extends int>(value: U): int; } "
      "class Worker<T> implements Reader<T> { stored: T; value: int; "
      "read<U extends int>(value: U): int { calls += 1; checkpoint(); "
      "return this.value + value; } } "
      "func read(): int { return 1; } "
      "export func factory(): (int) => int { "
      "const reader: Reader<string> = Worker<string>(stored: 'root', value: 39); "
      "return reader.read; } "
      "export func caller(operation: (int) => int): int { return operation(1) + read(); } "
      "export func count(): int { return calls; }");
  const auto created = session_->Invoke("main.vela", "factory");
  ASSERT_TRUE(created);
  const auto operation_storage = runtime::HostRoot::Create(session_->isolate(), *created);
  ASSERT_TRUE(operation_storage);
  const auto& operation = *operation_storage;
  auto candidate = Prepare(
      "let calls = 0; func checkpoint(): void {} "
      "interface Reader<E> { read<V extends int>(value: V): int; } "
      "class Worker<E> implements Reader<E> { stored: E; value: int; "
      "read<V extends int>(value: V): int { calls += 100; return 100; } } "
      "func read(): int { return 2; } "
      "export func factory(): (int) => int { return (value: int): int => 0; } "
      "export func caller(operation: (int) => int): int { return 0; } "
      "export func count(): int { return calls; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto value = session_->Invoke("main.vela", "caller", std::array{operation.value()});
  ASSERT_TRUE(value) << ExecutionStatusName(value.error());
  // 活跃泛型帧可补充存留依赖并触发重新准备；检查后续安全点完成后的会话状态。
  EXPECT_FALSE(publication.HasPending());
  EXPECT_EQ(session_->result().status, DevelopmentStatus::Accepted) << session_->result().message;
  EXPECT_EQ(session_->snapshot()->revision, 2U);
  EXPECT_EQ(value->AsInteger(), 42);
  const auto calls = session_->Invoke("main.vela", "count");
  ASSERT_TRUE(calls);
  EXPECT_EQ(calls->AsInteger(), 1);
  ExpectDeoptimization();
}

TEST_P(JitDebuggerTest, ResumedAsyncFrameCanDeoptimizeAndSuspendAgainInItsOriginalVersion) {
  Load(
      "func checkpoint(): void {} func read(): int { return 1; } "
      "async func task(): Future<int> { const saved = 40; await sleep(1); checkpoint(); "
      "await sleep(1); return saved + read(); } "
      "export func start(): Future<int> { return task(); }");
  auto candidate = Prepare(
      "func checkpoint(): void {} func read(): int { return 2; } "
      "async func task(): Future<int> { return 100; } "
      "export func start(): Future<int> { return task(); }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  {
    const auto value = session_->Invoke("main.vela", "start");
    ASSERT_TRUE(value);
    ASSERT_TRUE(test::CompletesWithInteger(session_->isolate(), *value, 42));
  }
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  session_->isolate().heap().Collect();
  EXPECT_EQ(session_->code_resources().images, 1U);
}

TEST_P(JitDebuggerTest, SuspendedContinuationAndCapturedEntrySelectTheirOriginalBaseline) {
  Load(
      "func read(): int { return 1; } "
      "export async func task(): Future<int> { const text = ['4', '0'].join(''); "
      "await sleep(1); return int.parse(text) + read(); }");
  auto entry = session_->isolate().native_dispatch().FindEntry("main.vela", "task");
  ASSERT_TRUE(entry);
  {
    auto captured = entry->Capture();
    ASSERT_TRUE(captured);
    const auto started = captured->Invoke({});
    ASSERT_TRUE(started);
    const auto root_storage = runtime::HostRoot::Create(session_->isolate(), *started);
    ASSERT_TRUE(root_storage);
    const auto& root = *root_storage;
    Load("func read(): int { return 2; } export async func task(): Future<int> { return 100; }");
    ASSERT_TRUE(test::CompletesWithInteger(session_->isolate(), root.value(), 42));
    const auto restarted = captured->Invoke({});
    ASSERT_TRUE(restarted);
    const auto restarted_root_storage = runtime::HostRoot::Create(session_->isolate(), *restarted);
    ASSERT_TRUE(restarted_root_storage);
    const auto& restarted_root = *restarted_root_storage;
    auto* old_future = runtime::Heap::GetFuture(*restarted_root.value().AsObject());
    ASSERT_NE(old_future, nullptr);
    ASSERT_EQ(session_->isolate().scheduler().PumpUntil(*old_future,
                                                        runtime::FuturePumpMode::WaitForHost),
              runtime::FuturePumpResult::Completed);
    ASSERT_EQ(old_future->state(), runtime::FutureState::Succeeded);
    EXPECT_EQ(old_future->result().value.AsInteger(), 42);
    const auto latest = entry->Invoke({});
    ASSERT_TRUE(latest);
    auto* current_future = runtime::Heap::GetFuture(*latest->AsObject());
    ASSERT_NE(current_future, nullptr);
    ASSERT_EQ(current_future->state(), runtime::FutureState::Succeeded);
    EXPECT_EQ(current_future->result().value.AsInteger(), 100);
  }
  session_->isolate().heap().Collect();
  EXPECT_EQ(session_->code_resources().images, 1U);
}

TEST_P(JitDebuggerTest, FusedScalarAwaitKeepsSavedReferencesAndItsVersionAfterReload) {
  Initialize(native::NativeDebugging::Instructions);
  Load(
      "func read(): int { return 1; } "
      "export async func task(): Future<int> { const saved = ['4', '0'].join(''); "
      "await Future.value(0); await Future.value(0); return int.parse(saved) + read(); }");
  const auto started = session_->Invoke("main.vela", "task");
  ASSERT_TRUE(started);
  const auto root_storage = runtime::HostRoot::Create(session_->isolate(), *started);
  ASSERT_TRUE(root_storage);
  const auto& root = *root_storage;
  Load("func read(): int { return 2; } export async func task(): Future<int> { return 100; }");
  session_->isolate().heap().Collect();
  ASSERT_TRUE(test::CompletesWithInteger(session_->isolate(), root.value(), 42));
  EXPECT_EQ(session_->isolate().scheduler().suspended_frame_count(), 0U);
  const auto latest = session_->Invoke("main.vela", "task");
  ASSERT_TRUE(latest);
  ASSERT_TRUE(test::CompletesWithInteger(session_->isolate(), *latest, 100));
}

TEST_P(JitDebuggerTest, LargeFramesRestoreFromStorageReservedBeforePublication) {
  constexpr std::int64_t kLocals = 128;
  std::string source =
      "func checkpoint(): void {} func read(): int { return 1; } "
      "export func caller(input: int): int { ";
  std::string sum;
  for (std::int64_t index = 0; index < kLocals; ++index) {
    const auto name = "local" + std::to_string(index);
    source += "const " + name + " = input + " + std::to_string(index) + "; ";
    sum += (sum.empty() ? "" : " + ") + name;
  }
  Load(source + "checkpoint(); return " + sum + " + read(); }");
  auto candidate = Prepare(
      "func checkpoint(): void {} func read(): int { return 2; } "
      "export func caller(input: int): int { return 100; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.top_frame().name() == compiler::test::kCheckpointFunction &&
        publication.HasPending()) {
      publication.PublishPending();
      for (const auto& frame : context.frames()) {
        EXPECT_EQ(frame.tier(), NativeCodeTier::Baseline);
      }
    }
  };
  const auto value =
      session_->Invoke("main.vela", "caller", std::array{runtime::Value::Integer(40)});
  ASSERT_TRUE(value) << static_cast<std::uint32_t>(value.error());
  EXPECT_EQ(publication.result().status, DevelopmentStatus::Accepted);
  EXPECT_EQ(value->AsInteger(), (kLocals * 40) + (kLocals * (kLocals - 1) / 2) + 2);
}

TEST_P(JitDebuggerTest, RejectedPublicationLeavesOptimizationAndLogicalFramesUnchanged) {
  Load(
      "class Box { value: int = 42; } func stay(): void {} "
      "func checkpoint(): void { stay(); } "
      "export func make(): Box { return Box(); } "
      "export func caller(box: Box): int { checkpoint(); return box.value; }");
  const auto made = session_->Invoke("main.vela", "make");
  ASSERT_TRUE(made);
  const auto root_storage = runtime::HostRoot::Create(session_->isolate(), *made);
  ASSERT_TRUE(root_storage);
  const auto& root = *root_storage;
  auto candidate = Prepare(
      "class Box {} func stay(): void {} func checkpoint(): void { stay(); } "
      "export func make(): Box { return Box(); } "
      "export func caller(box: Box): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.top_frame().name() == compiler::test::kCheckpointFunction &&
        publication.HasPending()) {
      publication.PublishPending();
      EXPECT_EQ(context.top_frame().tier(), GetParam());
    }
  };
  const auto value = session_->Invoke("main.vela", "caller", std::array{root.value()});
  ASSERT_TRUE(value);
  EXPECT_EQ(value->AsInteger(), 42);
  ExpectRejected(publication.result(), DevelopmentStatus::RequiresReload);
}

TEST_P(JitDebuggerTest, VirtualFieldsAreMaterializedBeforeMigrationAndResumeTheOriginalCaller) {
  const std::string common =
      "let calls = 0; let defaults = 0; func initial(): int { defaults++; return 2; } "
      "func checkpoint(): void {} export func count(): int { return calls; } "
      "export func initialized(): int { return defaults; } ";
  Load(common +
       "class Box { value: int; text: string; read(): int { return this.value + this.text.length; "
       "} } "
       "export func caller(): int { calls++; const box = Box(value: 38, text: 'o' + 'k'); "
       "checkpoint(); return box.read(); }");
  auto candidate = Prepare(common +
                           "class Box { value: int; text: string; added: int = initial(); "
                           "read(): int { return this.value + this.text.length + this.added; } } "
                           "export func caller(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto& published = publication.result();
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << ExecutionStatusName(value.error());
  EXPECT_EQ(value->AsInteger(), 42);
  EXPECT_EQ(session_->Invoke("main.vela", "count")->AsInteger(), 1);
  EXPECT_EQ(session_->Invoke("main.vela", "initialized")->AsInteger(), 1);
  EXPECT_EQ(session_->Invoke("main.vela", "caller")->AsInteger(), 0);
  ExpectMaterialized(published, 1);
}

TEST_P(JitDebuggerTest, VirtualInstancesParticipateInRequiredFieldConflictChecks) {
  Load(
      "func checkpoint(): void {} class Box { value: int; read(): int { return this.value; } } "
      "export func caller(): int { const box = Box(value: 42); checkpoint(); return box.read(); }");
  auto candidate = Prepare(
      "func checkpoint(): void {} class Box { value: int; required: int; "
      "read(): int { return this.value; } } export func caller(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto& published = publication.result();
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << ExecutionStatusName(value.error());
  EXPECT_EQ(value->AsInteger(), 42);
  ExpectRejected(published, DevelopmentStatus::RequiresReload);
}

TEST_P(JitDebuggerTest, MaterializationExpandsEmbeddedStructLeavesBeforeMigration) {
  const std::string common =
      "struct Position { x: int; y: int; text: string; } func checkpoint(): void {} ";
  Load(
      common +
      "class Box { position: Position; read(): int { return this.position.x + this.position.y; } } "
      "export func caller(): int { const box = Box(position: Position(x: 20, y: 20, "
      "text: 'o' + 'k')); checkpoint(); return box.position.text == 'ok' ? box.read() : 0; }");
  auto candidate =
      Prepare(common +
              "class Box { position: Position; added: int = 2; "
              "read(): int { return this.position.x + this.position.y + this.added; } } "
              "export func caller(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << ExecutionStatusName(value.error());
  EXPECT_EQ(value->AsInteger(), 42);
  ExpectMaterialized(publication.result(), 1);
}

TEST_P(JitDebuggerTest, MaterializationPreservesSharedChildrenAndCyclesAcrossReload) {
  Load(
      "func checkpoint(): void {} class Link { value: int; next: Link?; other: Link?; "
      "read(): int { return this.value; } } export func caller(): int { "
      "const first = Link(value: 20, next: null, other: null); "
      "const second = Link(value: 20, next: first, other: first); "
      "first.next = second; first.other = second; checkpoint(); "
      "const next = first.next as Link; return next.next == first && first.other == next "
      "? first.read() + next.value : 0; }");
  auto candidate = Prepare(
      "func checkpoint(): void {} class Link { value: int; next: Link?; other: Link?; "
      "added: int = 2; read(): int { return this.value + this.added; } } "
      "export func caller(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  StageAtCheckpoint(publication, std::move(*candidate));
  const auto& published = publication.result();
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << ExecutionStatusName(value.error());
  EXPECT_EQ(value->AsInteger(), 42);
  ExpectMaterialized(published, 2);
}

TEST_P(JitDebuggerTest, FailedMaterializationPreparationLeavesTheOldVirtualFrameRunnable) {
  Load(
      "func checkpoint(): void {} class Box { value: int; } "
      "export func caller(): int { const box = Box(value: 42); checkpoint(); return box.value; }");
  auto candidate = Prepare(
      "func checkpoint(): void {} class Box { value: int; added: int = 2; } "
      "export func caller(): int { return 0; }");
  ASSERT_TRUE(candidate);
  compiler::test::CheckpointPublication publication(*session_);
  publication.Stage(std::move(*candidate));
  const auto& published = publication.result();
  paused_ = [&](const runtime::NativeDebugContext& context) {
    if (context.top_frame().name() == compiler::test::kCheckpointFunction &&
        publication.HasPending()) {
      auto& heap = session_->isolate().heap();
      heap.Collect();
      heap.SetAllocationLimit(heap.allocated_bytes());
      publication.PublishPending();
      heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
    }
  };
  const auto value = session_->Invoke("main.vela", "caller");
  ASSERT_TRUE(value) << ExecutionStatusName(value.error());
  EXPECT_EQ(value->AsInteger(), 42);
  ExpectRejected(published, DevelopmentStatus::InstantiationFailed);
}

INSTANTIATE_TEST_SUITE_P(Tiers,
                         JitDebuggerTest,
                         testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));
INSTANTIATE_TEST_SUITE_P(Tiers,
                         JitSourceLineTest,
                         testing::Values(NativeCodeTier::Baseline, NativeCodeTier::Optimized));

}  // namespace
}  // namespace vela::compiler::jit
