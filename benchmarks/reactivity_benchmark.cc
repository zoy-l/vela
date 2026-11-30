#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

#include <benchmark/benchmark.h>

#include "base/native_program_mode.h"
#include "benchmarks/source.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_execution.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"

namespace vela::benchmarks {
namespace {

constexpr std::int64_t kBatchWrites = 1024;
constexpr std::int64_t kArraySize = 4096;
constexpr std::int64_t kAnswer = 42;
constexpr std::uint32_t kWarmCycles = 2;
constexpr std::int64_t kSmallFanout = 16;
constexpr std::int64_t kLargeFanout = 256;
constexpr std::int64_t kSmallStruct = 2;
constexpr std::int64_t kMediumStruct = 8;
constexpr std::int64_t kLargeStruct = 32;
constexpr std::int64_t kShortChain = 8;
constexpr std::int64_t kLongChain = 64;
constexpr std::int64_t kDeepChain = 512;

enum class Storage : std::uint8_t { Ordinary, Reactive };
enum class UpdateMode : std::uint8_t { Batch, Individual };
enum class Delivery : std::uint8_t { None, Effects };
enum class Traversal : std::uint8_t { Index, ForIn };
enum class DormantWork : std::uint8_t { Read, UnrelatedWrite, Activate };
enum class StructStorage : std::uint8_t { Signal, List };
enum class ObserverTopology : std::uint8_t { Independent, Shared };
enum class DependencyOrder : std::uint8_t { Stable, Reversed };

bool IsAnswer(const runtime::ExecutionResult& result, std::int64_t expected) {
  return result.Succeeded() && result.value.IsInteger() && result.value.AsInteger() == expected;
}

struct ScriptWork final {
  std::int64_t expected;
  std::int64_t items;
  bool expect_clean_cache = false;
  bool expect_empty_graph = false;
};

std::expected<void, std::string> PrepareScriptIteration(runtime::NativeInstance& instance,
                                                        std::optional<std::uint32_t> prepare) {
  if (prepare && !IsAnswer(runtime::ExecuteNativeFunction(instance, *prepare), kAnswer)) {
    return std::unexpected("reactive workload preparation failed");
  }
  return {};
}

void ReportScriptStatistics(benchmark::State& state,
                            runtime::NativeInstance& instance,
                            runtime::Isolate& isolate,
                            std::size_t baseline,
                            ScriptWork work) {
  auto& heap = isolate.heap();
  const auto iterations = static_cast<double>(state.iterations());
  const auto allocations = heap.allocation_statistics();
  const auto statistics = isolate.reactivity().statistics();
  if (work.expect_clean_cache &&
      (statistics.dependency_checks != 0 || statistics.computed_evaluations != 0)) {
    state.SkipWithError("unrelated writes revalidated or evaluated an active cache");
    return;
  }
  state.counters["allocations_per_batch"] = static_cast<double>(allocations.count) / iterations;
  state.counters["allocated_bytes_per_batch"] = static_cast<double>(allocations.bytes) / iterations;
  state.counters["heap_peak_bytes"] = static_cast<double>(allocations.peak_live_bytes - baseline);
  state.counters["node_evaluations_per_batch"] =
      static_cast<double>(statistics.computed_evaluations) / iterations;
  if (const auto evaluations = instance.FindFunction("evaluations")) {
    const auto count = runtime::ExecuteNativeFunction(instance, *evaluations);
    if (!count.Succeeded() || !count.value.IsInteger()) {
      state.SkipWithError("cannot inspect the user computation counter");
      return;
    }
    state.counters["user_computed_evaluations_per_batch"] =
        static_cast<double>(count.value.AsInteger());
  }
  state.counters["dependency_checks"] =
      static_cast<double>(statistics.dependency_checks) / iterations;
  state.counters["watch_callbacks"] =
      static_cast<double>(statistics.watch_callback_attempts) / iterations;
  state.counters["native_stack_segments"] =
      static_cast<double>(isolate.native_control().state().stack_pool.segment_count());
  const auto* graph = isolate.reactivity().graph();
  const auto observers = graph == nullptr ? 0U : graph->observer_count();
  const auto edges = graph == nullptr ? 0U : graph->edge_count();
  if (work.expect_empty_graph && (observers != 0 || edges != 0)) {
    state.SkipWithError("disposed subscriptions retained reverse graph nodes or edges");
    return;
  }
  state.counters["active_nodes"] = static_cast<double>(observers);
  state.counters["reverse_edges"] = static_cast<double>(edges);
  heap.Collect();
  state.counters["retained_delta_bytes"] =
      static_cast<double>(heap.allocated_bytes()) - static_cast<double>(baseline);
  state.SetItemsProcessed(state.iterations() * work.items);
}

void RunScript(benchmark::State& state,
               std::string_view source,
               ScriptWork work,
               Delivery delivery = Delivery::None) {
  runtime::Isolate isolate;
  const auto instance = CompileBenchmarkSource(state, source, isolate, NativeCodeTier::Optimized);
  if (!instance) {
    return;
  }
  const auto main = instance->FindFunction("main");
  if (!main) {
    state.SkipWithError("reactive benchmark main is missing");
    return;
  }
  const auto verify = instance->FindFunction("verify");
  const auto prepare = instance->FindFunction("prepare");
  const auto run = [&] -> std::expected<void, std::string> {
    auto result = runtime::ExecuteNativeFunction(*instance, *main);
    if (!IsAnswer(result, work.expected)) {
      return std::unexpected("reactive workload checksum failed: " + result.message);
    }
    if (delivery == Delivery::Effects &&
        isolate.scheduler().PumpOne() != runtime::FuturePumpStep::Executed) {
      return std::unexpected("reactive workload did not deliver its pending wave");
    }
    benchmark::DoNotOptimize(result.value);
    return {};
  };
  for (std::uint32_t warm = 0; warm < kWarmCycles; ++warm) {
    const auto prepared = PrepareScriptIteration(*instance, prepare);
    if (!prepared) {
      state.SkipWithError(prepared.error());
      return;
    }
    const auto result = run();
    if (!result) {
      state.SkipWithError(result.error());
      return;
    }
  }
  auto& heap = isolate.heap();
  heap.Collect();
  const auto baseline = heap.allocated_bytes();
  heap.ResetAllocationStatistics();
  isolate.reactivity().ResetStatistics();
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    if (prepare) {
      state.PauseTiming();
      const auto prepared = PrepareScriptIteration(*instance, prepare);
      state.ResumeTiming();
      if (!prepared) {
        state.SkipWithError(prepared.error());
        return;
      }
    }
    const auto result = run();
    if (!result) {
      state.SkipWithError(result.error());
      return;
    }
    if (verify) {
      state.PauseTiming();
      const auto checked = runtime::ExecuteNativeFunction(*instance, *verify);
      state.ResumeTiming();
      if (!IsAnswer(checked, kAnswer)) {
        state.SkipWithError("reactive evaluation/callback counters failed");
        return;
      }
    }
  }
  ReportScriptStatistics(state, *instance, isolate, baseline, work);
}

void Scalar(benchmark::State& state, Storage storage, UpdateMode mode) {
  const bool reactive = storage == Storage::Reactive;
  std::string body = "for (let i = 0; i < " + std::to_string(kBatchWrites) + "; i++) { ";
  body += reactive && mode == UpdateMode::Individual ? "Reactive.update(() => { model.value++; });"
                                                     : "model.value++;";
  body += " }";
  if (reactive && mode == UpdateMode::Batch) {
    body = "Reactive.update(() => { " + body + " });";
  }
  const std::string source =
      "class Model { " + std::string(reactive ? "signal " : "") +
      "value: int = 0; } const model = Model(); func main(): int { const before = model.value; " +
      body + " return model.value - before; }";
  RunScript(state, source, {.expected = kBatchWrites, .items = kBatchWrites});
}

void ArrayRead(benchmark::State& state, Storage storage, Traversal traversal) {
  const std::string type = storage == Storage::Reactive ? "Reactive.list<int>" : "int[]";
  const auto size = std::to_string(kArraySize);
  const std::string source =
      "const values: " + type + " = make(); func make(): " + type + " { const output: " + type +
      " = []; Reactive.update(() => { output.reserve(" + size + "); for (let i = 0; i < " + size +
      "; i++) { output.push(i); } }); return output; } "
      "func main(): int { let sum = 0; " +
      (traversal == Traversal::Index
           ? "for (let i = 0; i < values.length; i++) { sum += values[i]; }"
           : "for (const value in values) { sum += value; }") +
      " return sum; }";
  RunScript(state, source, {.expected = kArraySize * (kArraySize - 1) / 2, .items = kArraySize});
}

void StructWrite(benchmark::State& state, StructStorage storage) {
  const auto fields = state.range(0);
  std::string source = "struct Payload { ";
  std::string arguments;
  for (std::int64_t field = 0; field < fields; ++field) {
    const auto name = "value" + std::to_string(field);
    source += name + ": int; ";
    if (field != 0) {
      arguments += ", ";
    }
    arguments += name + ": 0";
  }
  const std::string target =
      storage == StructStorage::Signal ? "model.value.value0" : "model[0].value0";
  source += storage == StructStorage::Signal
                ? "} class Model { signal value: Payload = Payload(" + arguments +
                      "); } const model = Model(); "
                : "} const model: Reactive.list<Payload> = [Payload(" + arguments + ")]; ";
  source += "func main(): int { const before = " + target +
            "; "
            "Reactive.update(() => { for (let i = 0; i < " +
            std::to_string(kBatchWrites) + "; i++) { " + target + "++; } }); return " + target +
            " - before; }";
  RunScript(state, source, {.expected = kBatchWrites, .items = kBatchWrites});
}

void Fanout(benchmark::State& state) {
  const auto fanout = std::to_string(state.range(0));
  const std::string source = R"(
let bodies = 0;
let callbacks = 0;
class Model {
  signal value: int = 0;
  computed doubled: int { bodies++; return this.value * 2; }
}
const model = Model();
const subscriptions: WatchSubscription[] = [];
func setup(): void {
  for (let index = 0; index < )" +
                             fanout + R"(; index++) {
    subscriptions.push(Reactive.watch(() => model.doubled, (current, previous) => {
      if (current > previous) { callbacks++; }
    }));
  }
}
func main(): int {
  if (subscriptions.length == 0) { setup(); }
  bodies = 0; callbacks = 0;
  const before = model.value;
  Reactive.update(() => {
    for (let index = 0; index < )" +
                             std::to_string(kBatchWrites) + R"(; index++) { model.value++; }
  });
  return model.value - before;
}
export func verify(): int { return bodies == 1 && callbacks == )" +
                             fanout +
                             " ? 42 : -1; } export func evaluations(): int { return bodies; }";
  RunScript(state, source, {.expected = kBatchWrites, .items = kBatchWrites}, Delivery::Effects);
}

void Dormant(benchmark::State& state, DormantWork work) {
  const auto depth = state.range(0);
  std::string source =
      "let bodies = 0; class Model { signal value: int = 42; signal unrelated: int = 0; ";
  for (std::int64_t index = 0; index < depth; ++index) {
    const auto input = index == 0 ? "this.value" : "this.derived" + std::to_string(index - 1);
    source +=
        "computed derived" + std::to_string(index) + ": int { bodies++; return " + input + "; } ";
  }
  const auto result = "model.derived" + std::to_string(depth - 1);
  source += "} const model = Model(); func main(): int { bodies = 0; ";
  auto expected = kAnswer * kBatchWrites;
  auto items = kBatchWrites;
  if (work == DormantWork::Activate) {
    source += "const subscription = Reactive.watch(() => " + result +
              ", (current, previous) => { print(current + previous); }); subscription.dispose(); "
              "return " +
              result + "; }";
    expected = kAnswer;
    items = depth;
  } else {
    source += "let sum = 0; for (let index = 0; index < " + std::to_string(kBatchWrites) +
              "; index++) { ";
    if (work == DormantWork::UnrelatedWrite) {
      source += "Reactive.update(() => { model.unrelated++; }); ";
    }
    source += "sum += " + result + "; } return sum; }";
  }
  source +=
      "export func verify(): int { return bodies == 0 ? 42 : -1; } "
      "export func evaluations(): int { return bodies; }";
  RunScript(state, source, {.expected = expected, .items = items});
}

enum class ActiveChainWork : std::uint8_t { BatchWrites, UnrelatedWrites };

void ActiveChain(benchmark::State& state, ActiveChainWork work) {
  const auto depth = state.range(0);
  std::string source =
      "let bodies = 0; let callbacks = 0; "
      "class Model { signal value: int = 42; signal unrelated: int = 0; ";
  for (std::int64_t index = 0; index < depth; ++index) {
    const auto input = index == 0 ? "this.value" : "this.derived" + std::to_string(index - 1);
    source +=
        "computed derived" + std::to_string(index) + ": int { bodies++; return " + input + "; } ";
  }
  const auto result = "model.derived" + std::to_string(depth - 1);
  source +=
      "} const model = Model(); let subscription: WatchSubscription? = null; "
      "func main(): int { if (subscription == null) { "
      "subscription = Reactive.watch(() => " +
      result + ", (current, previous) => { callbacks++; }); } bodies = 0; callbacks = 0; ";
  if (work == ActiveChainWork::BatchWrites) {
    source +=
        "const before = model.value; Reactive.update(() => { "
        "for (let index = 0; index < " +
        std::to_string(kBatchWrites) +
        "; index++) { model.value++; } }); return model.value - before; } "
        "export func verify(): int { return bodies == " +
        std::to_string(depth) + " && callbacks == 1 ? 42 : -1; }";
  } else {
    source += "let sum = 0; Reactive.update(() => { for (let index = 0; index < " +
              std::to_string(kBatchWrites) + "; index++) { model.unrelated++; sum += " + result +
              "; } }); return sum; } "
              "export func verify(): int { return bodies == 0 && callbacks == 0 ? 42 : -1; }";
  }
  source += " export func evaluations(): int { return bodies; }";
  RunScript(
      state, source,
      {
          .expected = work == ActiveChainWork::BatchWrites ? kBatchWrites : kAnswer * kBatchWrites,
          .items = kBatchWrites,
          .expect_clean_cache = work == ActiveChainWork::UnrelatedWrites,
      },
      work == ActiveChainWork::BatchWrites ? Delivery::Effects : Delivery::None);
}

void DisposeMany(benchmark::State& state, ObserverTopology topology) {
  const auto count = state.range(0);
  const std::string model = topology == ObserverTopology::Shared
                                ? "class Shared { signal value: int = 1; computed total = "
                                  "this.value + 1; } const shared = Shared(); "
                                  "class Model { const shared: Shared; computed value = "
                                  "this.shared.total + 1; } "
                                : "class Model { signal value: int = 1; } const model = Model(); ";
  const auto source =
      model +
      "const subscriptions: WatchSubscription[] = []; "
      "export func prepare(): int { for (let index = 0; index < " +
      std::to_string(count) + "; index++) { " +
      (topology == ObserverTopology::Shared ? "const model = Model(shared: shared); " : "") +
      "subscriptions.push(Reactive.watch(() => model.value, "
      "(current, previous) => {})); } return 42; } "
      "func main(): int { for (const subscription in subscriptions) { subscription.dispose(); } "
      "subscriptions.clear(); return 42; } "
      "export func verify(): int { return subscriptions.length == 0 ? 42 : -1; }";
  state.SetLabel("setup excluded from timing; allocation counters include setup");
  RunScript(state, source, {.expected = kAnswer, .items = count, .expect_empty_graph = true});
}

void OrderedInputs(benchmark::State& state, DependencyOrder order) {
  const auto width = state.range(0);
  std::string source = "class Model { signal reverse: bool = false; ";
  std::string ascending;
  std::string descending;
  for (std::int64_t index = 0; index < width; ++index) {
    source += "signal s" + std::to_string(index) + ": int = 0; ";
    if (index != 0) {
      ascending += " + ";
      descending += " + ";
    }
    ascending += "this.s" + std::to_string(index);
    descending += "this.s" + std::to_string(width - index - 1);
  }
  source += "computed total = this.reverse ? " + descending + " : " + ascending +
            "; } const model = Model(); let subscription: WatchSubscription? = null; "
            "let callbacks = 0; export func prepare(): int { if (subscription == null) { "
            "subscription = Reactive.watch(() => model.total, (current, previous) => { "
            "if (current - previous == " +
            std::to_string(kBatchWrites) +
            ") { callbacks++; } }); } callbacks = 0; return 42; } "
            "func main(): int { let sum = 0; const before = model.total; Reactive.update(() => { "
            "for (let index = 0; index < " +
            std::to_string(kBatchWrites) + "; index++) { model.s0++; ";
  if (order == DependencyOrder::Reversed) {
    source += "model.reverse = index % 2 == 0; ";
  }
  source +=
      "sum += model.total - before; } }); return sum; } "
      "export func verify(): int { return callbacks == 1 ? 42 : -1; }";
  RunScript(state, source,
            {.expected = kBatchWrites * (kBatchWrites + 1) / 2, .items = kBatchWrites},
            Delivery::Effects);
}

void ObsoleteBranch(benchmark::State& state) {
  const auto depth = state.range(0);
  std::string source =
      "let bodies = 0; let calls = 0; class Model { "
      "signal input: int = 0; signal enabled: bool = true; ";
  for (std::int64_t index = 0; index < depth; ++index) {
    const auto input = index == 0 ? "this.input" : "this.c" + std::to_string(index - 1);
    source +=
        "computed c" + std::to_string(index) + ": int { bodies++; return " + input + " + 1; } ";
  }
  source +=
      "computed result = this.enabled ? this.c" + std::to_string(depth - 1) +
      " : 42; } const model = Model(); let subscription: WatchSubscription? = null; "
      "export func prepare(): int { const previous = subscription; "
      "if (previous != null) { previous.dispose(); } Reactive.update(() => { model.input = 0; "
      "model.enabled = true; }); subscription = Reactive.watch(() => model.result, "
      "(current, previous) => { if (current == 42 && previous == " +
      std::to_string(depth) +
      ") { calls++; } }); bodies = 0; calls = 0; return 42; } "
      "func main(): int { Reactive.update(() => { model.input = 1; model.enabled = false; }); "
      "return model.result; } export func verify(): int { const current = subscription; "
      "if (current != null) { current.dispose(); } "
      "return bodies == 0 && calls == 1 ? 42 : -1; }";
  RunScript(state, source, {.expected = kAnswer, .items = 1, .expect_empty_graph = true},
            Delivery::Effects);
}

void DirectDirtyChain(benchmark::State& state) {
  const auto depth = state.range(0);
  const auto writes = std::to_string(kBatchWrites);
  const auto evaluations = std::to_string(depth * kBatchWrites);
  std::string source = "let bodies = 0; let calls = 0; class Model { signal value: int = 1; ";
  for (std::int64_t index = 0; index < depth; ++index) {
    const auto child = index == 0 ? "" : " + this.c" + std::to_string(index - 1);
    source += "computed c" + std::to_string(index) + ": int { bodies++; return this.value" + child +
              "; } ";
  }
  const auto result = "model.c" + std::to_string(depth - 1);
  source +=
      "} const model = Model(); let subscription: WatchSubscription? = null; "
      "export func prepare(): int { if (subscription == null) { subscription = "
      "Reactive.watch(() => " +
      result +
      ", (current, previous) => { "
      "if (current - previous == " +
      evaluations +
      ") { calls++; } }); } "
      "bodies = 0; calls = 0; return 42; } "
      "func main(): int { const before = " +
      result + "; let sum = 0; Reactive.update(() => { for (let index = 0; index < " + writes +
      "; index++) { model.value++; sum += " + result +
      " - before; } }); return sum; } "
      "export func verify(): int { return bodies == " +
      evaluations + " && calls == 1 ? 42 : -1; } export func evaluations(): int { return bodies; }";
  RunScript(state, source,
            {.expected = depth * kBatchWrites * (kBatchWrites + 1) / 2, .items = kBatchWrites},
            Delivery::Effects);
}

BENCHMARK_CAPTURE(Scalar, Plain, Storage::Ordinary, UpdateMode::Batch)
    ->Name("reactivity/jit/plain_field")
    ->UseRealTime();
BENCHMARK_CAPTURE(Scalar, Batch, Storage::Reactive, UpdateMode::Batch)
    ->Name("reactivity/jit/signal_batch")
    ->UseRealTime();
BENCHMARK_CAPTURE(Scalar, Individual, Storage::Reactive, UpdateMode::Individual)
    ->Name("reactivity/jit/signal_updates")
    ->UseRealTime();
BENCHMARK_CAPTURE(ArrayRead, PlainIndex, Storage::Ordinary, Traversal::Index)
    ->Name("reactivity/jit/array_index")
    ->UseRealTime();
BENCHMARK_CAPTURE(ArrayRead, ListIndex, Storage::Reactive, Traversal::Index)
    ->Name("reactivity/jit/list_index")
    ->UseRealTime();
BENCHMARK_CAPTURE(ArrayRead, PlainForIn, Storage::Ordinary, Traversal::ForIn)
    ->Name("reactivity/jit/array_iteration")
    ->UseRealTime();
BENCHMARK_CAPTURE(ArrayRead, ListForIn, Storage::Reactive, Traversal::ForIn)
    ->Name("reactivity/jit/list_iteration")
    ->UseRealTime();
BENCHMARK_CAPTURE(StructWrite, Signal, StructStorage::Signal)
    ->Name("reactivity/jit/struct_write")
    ->UseRealTime()
    ->Arg(kSmallStruct)
    ->Arg(kMediumStruct)
    ->Arg(kLargeStruct);
BENCHMARK_CAPTURE(StructWrite, List, StructStorage::List)
    ->Name("reactivity/jit/list_struct_write")
    ->UseRealTime()
    ->Arg(kSmallStruct)
    ->Arg(kMediumStruct)
    ->Arg(kLargeStruct);
BENCHMARK(Fanout)
    ->Name("reactivity/jit/fanout")
    ->UseRealTime()
    ->Arg(1)
    ->Arg(kSmallFanout)
    ->Arg(kLargeFanout);
BENCHMARK_CAPTURE(Dormant, Read, DormantWork::Read)
    ->Name("reactivity/jit/dormant_read")
    ->UseRealTime()
    ->Arg(kShortChain)
    ->Arg(kLongChain);
BENCHMARK_CAPTURE(Dormant, Unrelated, DormantWork::UnrelatedWrite)
    ->Name("reactivity/jit/dormant_unrelated")
    ->UseRealTime()
    ->Arg(kShortChain)
    ->Arg(kLongChain);
BENCHMARK_CAPTURE(Dormant, Activation, DormantWork::Activate)
    ->Name("reactivity/jit/activate_dispose")
    ->UseRealTime()
    ->Arg(kShortChain)
    ->Arg(kLongChain);
BENCHMARK_CAPTURE(ActiveChain, Batch, ActiveChainWork::BatchWrites)
    ->Name("reactivity/jit/active_batch_chain")
    ->UseRealTime()
    ->Arg(kShortChain)
    ->Arg(kLongChain);
BENCHMARK_CAPTURE(ActiveChain, Unrelated, ActiveChainWork::UnrelatedWrites)
    ->Name("reactivity/jit/active_unrelated")
    ->UseRealTime()
    ->Arg(kShortChain)
    ->Arg(kLongChain);
BENCHMARK_CAPTURE(DisposeMany, Independent, ObserverTopology::Independent)
    ->Name("reactivity/jit/dispose_many")
    ->UseRealTime()
    ->Arg(kBatchWrites)
    ->Arg(kArraySize);
BENCHMARK_CAPTURE(DisposeMany, Shared, ObserverTopology::Shared)
    ->Name("reactivity/jit/dispose_shared")
    ->UseRealTime()
    ->Arg(kBatchWrites)
    ->Arg(kArraySize);
BENCHMARK_CAPTURE(OrderedInputs, Stable, DependencyOrder::Stable)
    ->Name("reactivity/jit/stable_dependencies")
    ->UseRealTime()
    ->Arg(kLongChain);
BENCHMARK_CAPTURE(OrderedInputs, Reversed, DependencyOrder::Reversed)
    ->Name("reactivity/jit/reorder_dependencies")
    ->UseRealTime()
    ->Arg(kLongChain);
BENCHMARK(ObsoleteBranch)->Name("reactivity/jit/obsolete_branch")->UseRealTime()->Arg(kLongChain);
BENCHMARK(DirectDirtyChain)
    ->Name("reactivity/jit/direct_dirty_chain")
    ->UseRealTime()
    ->Arg(kLongChain)
    ->Arg(kDeepChain);

}  // namespace
}  // namespace vela::benchmarks
