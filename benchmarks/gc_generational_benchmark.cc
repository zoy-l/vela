#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <ratio>
#include <span>
#include <string>
#include <vector>

#include <benchmark/benchmark.h>

#include "benchmarks/gc_pause_profile.h"
#include "benchmarks/source.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/root_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::benchmarks {
namespace {

constexpr std::size_t kCohort = 4096;
constexpr std::size_t kCycles = 34;
constexpr std::size_t kBudget = 16;

void GeneratedReferenceStore(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven, runtime::GcStrategy::kGenerational);
  auto instance = CompileBenchmarkSource(state, R"(
class Node { child: Node? = null; }
export func create(): Node { return Node(); }
export func store(owner: Node, child: Node): void { owner.child = child; }
func main(): int { return 42; }
)",
                                         isolate);
  if (!instance) {
    return;
  }
  auto& heap = isolate.heap();
  const auto create = instance->FindFunction("create");
  const auto store = instance->FindFunction("store");
  if (!create || !store) {
    state.SkipWithError("generated reference-store functions are missing");
    return;
  }
  const auto created = runtime::ExecuteNativeFunction(*instance, *create);
  if (!created.Succeeded()) {
    state.SkipWithError("cannot prepare reference-store owner");
    return;
  }
  const std::array values{created.value, created.value};
  const runtime::RootRange roots(heap, values.data(), values.size());
  if (state.range(0) != 0) {
    heap.Collect();
  }
  if (state.range(1) != 0) {
    heap.StartCollection();
  }
  const std::array arguments{
      runtime::EncodeNativeValue(values.front()),
      runtime::EncodeNativeValue(values.back()),
  };
  runtime::NativeExecution execution(*instance);
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    if (!runtime::InvokeNativeTarget(execution, *store, arguments)) {
      state.SkipWithError("generated reference store failed");
      return;
    }
  }
  const auto field = runtime::Heap::GetField(*values.front().AsObject(), 0);
  if (!field || field->AsObjectOrNull() != values.back().AsObject()) {
    state.SkipWithError("generated reference store lost its target");
  }
}

BENCHMARK(GeneratedReferenceStore)
    ->Name("native/generational_reference_store")
    ->Args({0, 0})
    ->Args({1, 0})
    ->Args({1, 1})
    ->UseRealTime();

std::expected<void, const char*> AllocateCohort(runtime::Heap& heap,
                                                std::span<runtime::HeapObject* const> objects,
                                                std::size_t survivors) {
  for (std::size_t index = 0; index < kCohort; ++index) {
    auto* text = heap.AllocateString("temporary script text");
    if (text == nullptr ||
        (index < survivors && !heap.SetField(*objects[index], 1, runtime::Value::String(text)))) {
      return std::unexpected("cohort preparation failed");
    }
  }
  return {};
}

std::expected<void, const char*> CheckCohort(runtime::Heap& heap,
                                             std::span<runtime::HeapObject* const> objects,
                                             std::size_t survivors) {
  heap.Collect();
  if (heap.object_count() != objects.size() + survivors) {
    return std::unexpected("final live set differs from graph contract");
  }
  for (std::size_t index = 0; index < survivors; ++index) {
    const auto value = runtime::Heap::GetField(*objects[index], 1);
    if (!value || !value->IsString() || value->AsString()->value() != "temporary script text") {
      return std::unexpected("old-to-young edge was lost");
    }
  }
  return {};
}

std::expected<void, const char*> InitializeRoots(runtime::Heap& heap,
                                                 std::optional<runtime::RootBuffer>& roots,
                                                 std::size_t count,
                                                 runtime::Value value) {
  if (count == 0) {
    return {};
  }
  auto& buffer = roots.emplace(heap, count);
  if (!buffer.IsAllocated()) {
    return std::unexpected("large root buffer allocation failed");
  }
  for (std::size_t index = 0; index < count; ++index) {
    buffer.Set(index, value);
  }
  return {};
}

// 连续运行覆盖 16 次 minor 后的 major，不将 major 移出测量范围。
void GenerationalStream(benchmark::State& state) {
  const auto strategy =
      state.range(0) == 0 ? runtime::GcStrategy::kIncremental : runtime::GcStrategy::kGenerational;
  const auto old_count = static_cast<std::size_t>(state.range(1));
  const auto survivors = static_cast<std::size_t>(state.range(2));
  const auto root_count = static_cast<std::size_t>(state.range(3));
  double maximum_ns = 0;
  double p95_ns = 0;
  double p99_ns = 0;
  double maximum_start_ns = 0;
  double full_cycles = 0;
  double minor_cycles = 0;
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                             runtime::GcScheduling::kHostDriven, strategy);
    auto& heap = isolate.heap();
    const std::array<std::uint32_t, 2> references{0, 1};
    const auto* layout = isolate.CreateClassLayout(2, references);
    runtime::Value head;
    const runtime::RootRange head_root(heap, &head, 1);
    std::vector<runtime::HeapObject*> old_objects;
    old_objects.reserve(old_count);
    for (std::size_t index = 0; index < old_count; ++index) {
      const std::array fields{head, runtime::Value::Null()};
      auto* node = heap.AllocateInstance(*layout, fields);
      if (node == nullptr) {
        state.SkipWithError("retained graph allocation failed");
        return;
      }
      head = runtime::Value::Object(node);
      old_objects.push_back(node);
    }
    std::optional<runtime::RootBuffer> extra_roots;
    if (const auto rooted = InitializeRoots(heap, extra_roots, root_count, head); !rooted) {
      state.SkipWithError(rooted.error());
      return;
    }
    heap.Collect();
    const auto previous_full = heap.full_collections();
    const auto previous_minor = heap.minor_collections();
    std::vector<double> pauses;
    pauses.reserve(kCycles * ((2 * (old_count + kCohort) / kBudget) + 4));
    double elapsed_ns = 0;
    for (std::size_t cycle = 0; cycle < kCycles; ++cycle) {
      if (const auto prepared = AllocateCohort(heap, old_objects, survivors); !prepared) {
        state.SkipWithError(prepared.error());
        return;
      }
      const auto start_ns = profile.Start(heap, runtime::GcCollection::kScheduled);
      pauses.push_back(start_ns);
      maximum_start_ns = std::max(maximum_start_ns, start_ns);
      elapsed_ns += start_ns;
      while (heap.IsCollecting()) {
        const auto duration = profile.Step(heap, kBudget);
        pauses.push_back(duration);
        elapsed_ns += duration;
      }
      if (heap.object_count() < old_count + survivors) {
        state.SkipWithError("collector lost a live cohort object");
        return;
      }
    }
    full_cycles += static_cast<double>(heap.full_collections() - previous_full);
    minor_cycles += static_cast<double>(heap.minor_collections() - previous_minor);
    state.SetIterationTime(elapsed_ns / static_cast<double>(std::nano::den));
    std::ranges::sort(pauses);
    p95_ns += SortedGcPercentile(pauses, GcPercentile::P95);
    p99_ns += SortedGcPercentile(pauses, GcPercentile::P99);
    maximum_ns = std::max(maximum_ns, pauses.back());
    // 精确核对最后一代，并检查任意数量 minor 后的显式 full。
    if (const auto checked = CheckCohort(heap, old_objects, survivors); !checked) {
      state.SkipWithError(checked.error());
      return;
    }
  }
  const auto count = static_cast<double>(state.iterations());
  state.counters["p95_all_pause_ns"] = p95_ns / count;
  state.counters["p99_all_pause_ns"] = p99_ns / count;
  state.counters["maximum_all_pause_ns"] = maximum_ns;
  state.counters["maximum_start_ns"] = maximum_start_ns;
  state.counters["full_cycles"] = full_cycles / count;
  state.counters["minor_cycles"] = minor_cycles / count;
  state.counters["cycles"] = static_cast<double>(kCycles);
  profile.Report(state, "stream-" + std::to_string(state.range(0)) + "-" +
                            std::to_string(old_count) + "-" + std::to_string(survivors) + "-" +
                            std::to_string(root_count));
}

BENCHMARK(GenerationalStream)
    ->Name("gc/generational_stream")
    ->Args({0, 8192, 64, 0})
    ->Args({1, 8192, 64, 0})
    ->Args({0, 8192, 4096, 0})
    ->Args({1, 8192, 4096, 0})
    ->Args({0, 65536, 64, 0})
    ->Args({1, 65536, 64, 0})
    ->Args({0, 8192, 64, 1048576})
    ->Args({1, 8192, 64, 1048576})
    ->Iterations(10)
    ->UseManualTime();

}  // namespace
}  // namespace vela::benchmarks
