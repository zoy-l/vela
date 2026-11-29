#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include <benchmark/benchmark.h>

#include "base/native_program_mode.h"
#include "benchmarks/source.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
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

enum class Storage : std::uint8_t { Ordinary, Reactive };
enum class UpdateMode : std::uint8_t { Batch, Individual };
enum class Delivery : std::uint8_t { None, Effects };
enum class Traversal : std::uint8_t { Index, ForIn };
enum class DormantWork : std::uint8_t { Read, UnrelatedWrite, Activate };
enum class StructStorage : std::uint8_t { Signal, List };

bool IsAnswer(const runtime::ExecutionResult& result, std::int64_t expected) {
  return result.Succeeded() && result.value.IsInteger() && result.value.AsInteger() == expected;
}

struct ScriptWork final {
  std::int64_t expected;
  std::int64_t items;
};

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
  const auto evaluations = instance->FindFunction("evaluations");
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
  const auto iterations = static_cast<double>(state.iterations());
  const auto allocations = heap.allocation_statistics();
  const auto statistics = isolate.reactivity().statistics();
  state.counters["allocations_per_batch"] = static_cast<double>(allocations.count) / iterations;
  state.counters["allocated_bytes_per_batch"] = static_cast<double>(allocations.bytes) / iterations;
  state.counters["heap_peak_bytes"] = static_cast<double>(allocations.peak_live_bytes - baseline);
  state.counters["node_evaluations_per_batch"] =
      static_cast<double>(statistics.computed_evaluations) / iterations;
  if (evaluations) {
    const auto count = runtime::ExecuteNativeFunction(*instance, *evaluations);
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
  const auto* graph = isolate.reactivity().graph();
  state.counters["active_nodes"] =
      graph == nullptr ? 0.0 : static_cast<double>(graph->observer_count());
  state.counters["reverse_edges"] =
      graph == nullptr ? 0.0 : static_cast<double>(graph->edge_count());
  heap.Collect();
  state.counters["retained_delta_bytes"] =
      static_cast<double>(heap.allocated_bytes()) - static_cast<double>(baseline);
  state.SetItemsProcessed(state.iterations() * work.items);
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

}  // namespace
}  // namespace vela::benchmarks
