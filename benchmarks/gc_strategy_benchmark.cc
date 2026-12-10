#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <numeric>
#include <ratio>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "benchmark/benchmark.h"

#include "base/inline_layout.h"
#include "benchmarks/gc_pause_profile.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/root_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/value/host_object.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::benchmarks {
namespace {

constexpr std::size_t kYoungObjects = 4096;
constexpr std::int64_t kRetainedGraph = 8192;
constexpr std::int64_t kSmallSurvivorSet = 64;
constexpr std::int64_t kSmallStepBudget = 16;
// 保留历史调用方传入的 64 单元预算，覆盖 Heap::Step 限制过大请求的路径。
constexpr std::int64_t kLargeStepBudget = 64;

struct CleanupPayload final {
  std::size_t* destroyed;
  std::chrono::microseconds cost;
};

void TimedHostCleanup(void* pointer) noexcept {
  auto* payload = static_cast<CleanupPayload*>(pointer);
  const auto deadline = std::chrono::steady_clock::now() + payload->cost;
  while (std::chrono::steady_clock::now() < deadline) {
    benchmark::DoNotOptimize(payload);
  }
  ++*payload->destroyed;
  std::destroy_at(payload);
}

void FastHostCleanup(void* pointer) noexcept {
  auto* payload = static_cast<CleanupPayload*>(pointer);
  ++*payload->destroyed;
  std::destroy_at(payload);
}

const runtime::ClassLayout* CreateHostObjectLayout(runtime::Isolate& isolate) {
  return isolate.CreateClassLayout(0, {},
                                   {
                                       .callable = {},
                                       .interfaces = {},
                                       .storage = runtime::ClassStorage::Host,
                                       .field_declarations = {},
                                       .value_slots = {},
                                   });
}

std::vector<std::uint32_t> ReferenceFieldIndices(std::size_t count) {
  std::vector<std::uint32_t> references(count);
  std::ranges::iota(references, 0);
  return references;
}

std::expected<runtime::HeapObject*, runtime::HostObjectError> CreateCleanupPayload(
    runtime::Heap& heap,
    const runtime::ClassLayout& layout,
    CleanupPayload payload,
    runtime::HostObjectStorage::Destructor destroy) {
  auto construction = heap.PrepareHostConstruction(layout, sizeof(CleanupPayload),
                                                   alignof(CleanupPayload), destroy);
  if (!construction) {
    return std::unexpected(construction.error());
  }
  std::construct_at(static_cast<CleanupPayload*>(construction->pointer()), payload);
  return heap.PublishHostConstruction(std::move(*construction));
}

void HostIndexPause(benchmark::State& state) {
  constexpr std::size_t kSurvivorDivisor = 8;
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto survivors = count / kSurvivorDivisor;
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    std::size_t destroyed = 0;
    runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                             runtime::GcScheduling::kHostDriven);
    auto& heap = isolate.heap();
    const auto* layout = CreateHostObjectLayout(isolate);
    runtime::RootBuffer roots(heap, survivors);
    if (!roots.IsAllocated()) {
      state.SkipWithError("cannot prepare host index roots");
      return;
    }
    for (std::size_t index = 0; index < count; ++index) {
      const auto object = CreateCleanupPayload(
          heap, *layout, {.destroyed = &destroyed, .cost = std::chrono::microseconds::zero()},
          &FastHostCleanup);
      if (!object) {
        state.SkipWithError("cannot create host index payload");
        return;
      }
      if (index < survivors) {
        roots.Set(index, runtime::Value::Object(*object));
      }
    }
    profile.MeasureCollection(state, heap, kSmallStepBudget);
    if (heap.object_count() != survivors || destroyed != count - survivors) {
      state.SkipWithError("host index collection lost a survivor or failed to reclaim garbage");
      return;
    }
    for (const auto value : roots.values()) {
      auto& object = *value.AsObject();
      if (heap.FindHostObject(layout->nominal_type(), runtime::HostObjectPointer(object)) !=
          &object) {
        state.SkipWithError("host index compaction lost canonical identity");
        return;
      }
    }
  }
  profile.Report(state, "host-index");
}

BENCHMARK(HostIndexPause)
    ->Name("gc/host_index")
    ->Arg(65536)
    ->Arg(262144)
    ->Iterations(10)
    ->UseManualTime();

void HostCleanupPause(benchmark::State& state) {
  constexpr std::size_t kObjects = 32;
  std::size_t destroyed = 0;
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = CreateHostObjectLayout(isolate);
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    const auto before = destroyed;
    for (std::size_t index = 0; index < kObjects; ++index) {
      if (!CreateCleanupPayload(
              heap, *layout,
              {.destroyed = &destroyed, .cost = std::chrono::microseconds(state.range(0))},
              &TimedHostCleanup)) {
        state.SkipWithError("cannot create host cleanup payload");
        return;
      }
    }
    profile.MeasureCollection(state, heap, kSmallStepBudget);
    if (destroyed - before != kObjects || heap.object_count() != 0) {
      state.SkipWithError("host cleanup did not release every object exactly once");
      return;
    }
  }
  profile.Report(state, "host-cleanup");
}

BENCHMARK(HostCleanupPause)->Name("gc/host_cleanup")->Arg(100)->Iterations(10)->UseManualTime();

void LargeBlockReleasePause(benchmark::State& state) {
  const auto bytes = static_cast<std::size_t>(state.range(0));
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    runtime::Heap heap(std::numeric_limits<std::size_t>::max(), runtime::GcScheduling::kHostDriven);
    if (heap.AllocateByteArray(bytes) == nullptr) {
      state.SkipWithError("cannot allocate large block release input");
      return;
    }
    profile.MeasureCollection(state, heap, kSmallStepBudget);
    if (heap.object_count() != 0 || heap.allocated_bytes() != 0 || heap.committed_bytes() != 0) {
      state.SkipWithError("large block release left live objects or committed storage");
      return;
    }
  }
  profile.Report(state, "large-block-release");
}

BENCHMARK(LargeBlockReleasePause)
    ->Name("gc/large_block_release")
    ->Arg(64LL * 1024 * 1024)
    ->Iterations(10)
    ->UseManualTime();

void CollectionReferences(benchmark::State& state) {
  runtime::Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateCollectionLayout({
      .keys = {.element = {.kind = runtime::ValueKind::String}},
      .values = runtime::ArrayLayout{.element = {.kind = runtime::ValueKind::String}},
  });
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto map = runtime::Value::Object(heap.AllocateCollection(*layout));
  if (map.AsObject() == nullptr) {
    state.SkipWithError("cannot allocate reference map");
    return;
  }
  const runtime::RootRange map_root(heap, &map, 1);
  std::array<runtime::Value, 2> input;
  const runtime::RootRange input_roots(heap, input.data(), input.size());
  for (std::size_t index = 0; index < count; ++index) {
    const auto text = std::to_string(index);
    auto* key = heap.AllocateString(text);
    if (key == nullptr) {
      state.SkipWithError("cannot allocate map key");
      return;
    }
    input.front() = runtime::Value::String(key);
    auto* value = heap.AllocateString(text);
    if (value == nullptr) {
      state.SkipWithError("cannot allocate map value");
      return;
    }
    input.back() = runtime::Value::String(value);
    if (!heap.InsertCollection(*map.AsObject(), input.front(), input.back())) {
      state.SkipWithError("cannot populate reference map");
      return;
    }
  }
  input.fill(runtime::Value::Null());
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    heap.Collect();
    if (heap.object_count() != (count * 2) + 1) {
      state.SkipWithError("collector lost a reference map entry");
      return;
    }
  }
}

BENCHMARK(CollectionReferences)->Name("gc/map_references")->Arg(4096);

void WideObjectPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  const auto kind = state.range(0);
  const auto count = static_cast<std::uint32_t>(state.range(1));
  runtime::Value owner;
  const runtime::RootRange root(heap, &owner, 1);
  const auto text = runtime::Value::String(heap.AllocateString("wide object child"));
  const runtime::RootRange text_root(heap, &text, 1);
  if (kind == 0) {
    const auto* layout = isolate.CreateCollectionLayout({
        .keys = {.element = {.kind = runtime::ValueKind::Integer}},
        .values = runtime::ArrayLayout{.element = {.kind = runtime::ValueKind::String}},
    });
    owner = runtime::Value::Object(heap.AllocateCollection(*layout, count));
    if (owner.AsObject() == nullptr) {
      state.SkipWithError("cannot allocate wide map");
      return;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
      if (!heap.InsertCollection(*owner.AsObject(), runtime::Value::Integer(index), text)) {
        state.SkipWithError("cannot initialize wide map");
        return;
      }
    }
  } else if (kind == 1) {
    owner = runtime::Value::Object(heap.AllocateValueSlots(count));
    if (owner.AsObject() == nullptr) {
      state.SkipWithError("cannot allocate wide value slots");
      return;
    }
    for (std::uint32_t index = 0; index < count; ++index) {
      heap.SetValueSlot(*owner.AsObject(), index, text);
    }
  } else {
    auto references = ReferenceFieldIndices(count);
    const auto* layout = isolate.CreateClassLayout(count, references);
    const std::vector fields(count, text);
    owner = runtime::Value::Object(heap.AllocateInstance(*layout, fields));
    if (owner.AsObject() == nullptr) {
      state.SkipWithError("cannot allocate wide instance");
      return;
    }
  }
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    const auto first_step_ns = profile.MeasureFirstStep(heap, kSmallStepBudget);
    state.SetIterationTime(first_step_ns / static_cast<double>(std::nano::den));
    if (heap.object_count() != 2) {
      state.SkipWithError("wide object lost its child");
      return;
    }
  }
  profile.Report(state, "wide-object-" + std::to_string(kind));
}

BENCHMARK(WideObjectPause)
    ->Name("gc/wide_object")
    ->Args({0, 1048576})
    ->Args({1, 1048576})
    ->Args({2, 1048576})
    ->Iterations(10)
    ->UseManualTime();

void InlineElementPause(benchmark::State& state) {
  using Clock = std::chrono::steady_clock;
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::uint32_t>(state.range(1));
  auto references = ReferenceFieldIndices(count);
  const auto* record =
      isolate.CreateClassLayout(count, references,
                                {
                                    .callable = {},
                                    .interfaces = {},
                                    .nominal = isolate.CreateNominalType({
                                        .kind = runtime::NominalKind::Struct,
                                        .interfaces = {},
                                        .declaration = {},
                                    }),
                                    .field_declarations = {},
                                    .value_slots = std::vector(count, InlineSlotKind::String),
                                });
  const auto text = runtime::Value::String(heap.AllocateString("inline record child"));
  const std::vector fields(count, text);
  const auto source = runtime::Value::Object(heap.AllocateInstance(*record, fields));
  if (text.AsString() == nullptr || source.AsObject() == nullptr) {
    state.SkipWithError("cannot allocate inline record source");
    return;
  }
  const runtime::ArrayLayout elements{
      .element = {.kind = runtime::ValueKind::Object, .nominal = &record->nominal_type()},
      .value_layout = record,
  };
  runtime::Value owner;
  if (state.range(0) == 0) {
    const auto* layout = isolate.CreateArrayLayout(elements);
    owner = runtime::Value::Object(heap.AllocateArray(*layout, 1));
    if (owner.AsObject() == nullptr || !heap.SetElement(*owner.AsObject(), 0, source)) {
      state.SkipWithError("cannot initialize inline array element");
      return;
    }
  } else {
    const auto* layout = isolate.CreateCollectionLayout({
        .keys = {.element = {.kind = runtime::ValueKind::Integer}},
        .values = elements,
    });
    owner = runtime::Value::Object(heap.AllocateCollection(*layout));
    if (owner.AsObject() == nullptr ||
        !heap.InsertCollection(*owner.AsObject(), runtime::Value::Integer(0), source)) {
      state.SkipWithError("cannot initialize inline map value");
      return;
    }
  }
  const runtime::RootRange root(heap, &owner, 1);
  heap.Collect();
  GcPauseProfile profile;
  double first_ns = 0;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    const auto started = Clock::now();
    first_ns += profile.MeasureFirstStep(heap, kSmallStepBudget);
    state.SetIterationTime(std::chrono::duration<double>(Clock::now() - started).count());
    if (heap.object_count() != 2) {
      state.SkipWithError("inline element lost its child");
      return;
    }
  }
  state.counters["first_step_ns"] = first_ns / static_cast<double>(state.iterations());
  profile.Report(state, "inline-element-" + std::to_string(state.range(0)));
}

BENCHMARK(InlineElementPause)
    ->Name("gc/inline_element")
    ->Args({0, 1048576})
    ->Args({1, 1048576})
    ->Iterations(10)
    ->UseManualTime();

void SweepRootPublication(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto child = runtime::Value::String(heap.AllocateString("published graph"));
  auto* slots = heap.AllocateValueSlots(count);
  if (child.AsString() == nullptr || slots == nullptr) {
    state.SkipWithError("cannot allocate sweep publication graph");
    return;
  }
  for (std::size_t index = 0; index < count; ++index) {
    heap.SetValueSlot(*slots, index, child);
  }
  const auto sentinel = runtime::Value::String(heap.AllocateString("sweep sentinel"));
  if (sentinel.AsString() == nullptr) {
    state.SkipWithError("cannot allocate sweep sentinel");
    return;
  }
  runtime::Value root;
  const runtime::RootRange roots(heap, &root, 1);
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    root = sentinel;
    profile.Start(heap, runtime::GcCollection::kFull);
    profile.Step(heap, 1);
    if (heap.phase() != runtime::GcPhase::Sweep) {
      state.SkipWithError("publication fixture did not reach sweep");
      return;
    }
    root = runtime::Value::Object(slots);
    const auto elapsed_ns = profile.PublishRoots(heap, std::span(&root, 1));
    state.SetIterationTime(elapsed_ns / static_cast<double>(std::nano::den));
    profile.FinishCycle(heap, kSmallStepBudget);
    if (heap.object_count() != 3 ||
        runtime::Heap::ValueSlots(*slots).back().AsString() != child.AsString()) {
      state.SkipWithError("published graph was reclaimed");
      return;
    }
  }
  profile.Report(state, "sweep-publication");
}

BENCHMARK(SweepRootPublication)
    ->Name("gc/sweep_root_publication")
    ->Arg(1048576)
    ->Iterations(10)
    ->UseManualTime();

void CollectionCycle(benchmark::State& state) {
  using Clock = std::chrono::steady_clock;
  const auto old_count = static_cast<std::size_t>(state.range(0));
  const auto survivor_count = static_cast<std::size_t>(state.range(1));
  const auto budget = static_cast<std::size_t>(state.range(2));
  double maximum_step_ns = 0;
  double percentile_step_ns = 0;
  double start_ns = 0;
  double committed_bytes = 0;
  double live_bytes = 0;
  double before_bytes = 0;
  double reclaimed_bytes = 0;
  double reclaimed_objects = 0;
  double step_count = 0;
  GcPauseProfile profile;
  for (auto iteration : state) {
    runtime::Isolate isolate(std::numeric_limits<std::size_t>::max());
    auto& heap = isolate.heap();
    const auto references = std::to_array<std::uint32_t>({0, 1});
    auto* layout = isolate.CreateClassLayout(2, references);
    runtime::Value head;
    runtime::RootRange head_root(heap, &head, 1);
    std::vector<runtime::HeapObject*> old_objects;
    old_objects.reserve(old_count);
    for (std::size_t index = 0; index < old_count; ++index) {
      const std::array fields{head, runtime::Value::Null()};
      auto* object = heap.AllocateInstance(*layout, fields);
      if (object == nullptr) {
        state.SkipWithError("cannot allocate retained graph");
        return;
      }
      old_objects.push_back(object);
      head = runtime::Value::Object(object);
    }
    heap.Collect();
    std::vector<runtime::Value> survivors(survivor_count);
    runtime::RootRange survivor_roots(heap, survivors.data(), survivors.size());
    for (std::size_t index = 0; index < kYoungObjects; ++index) {
      auto* string = heap.AllocateString("temporary script text");
      if (string == nullptr) {
        state.SkipWithError("cannot allocate young cohort");
        return;
      }
      if (index < survivor_count) {
        const auto value = runtime::Value::String(string);
        survivors.at(index) = value;
        if (index < old_count && !heap.SetField(*old_objects.at(index), 1, value)) {
          state.SkipWithError("cannot update retained object");
          return;
        }
      }
    }
    std::vector<double> steps;
    steps.reserve(((old_count + kYoungObjects) * 2 / budget) + 2);
    const auto allocated_bytes = heap.allocated_bytes();
    const auto allocated_objects = heap.object_count();
    const auto start = Clock::now();
    const auto start_elapsed = profile.Start(heap, runtime::GcCollection::kFull);
    start_ns += start_elapsed;
    while (heap.IsCollecting()) {
      const auto elapsed = profile.Step(heap, budget);
      maximum_step_ns = std::max(maximum_step_ns, elapsed);
      steps.push_back(elapsed);
    }
    state.SetIterationTime(std::chrono::duration<double>(Clock::now() - start).count());
    std::ranges::sort(steps);
    const auto steps_in_cycle = steps.size();
    percentile_step_ns += SortedGcPercentile(steps, GcPercentile::P95);
    step_count += static_cast<double>(steps_in_cycle);
    const auto remaining_objects = heap.object_count();
    const auto remaining_bytes = heap.allocated_bytes();
    if (remaining_objects != old_count + survivor_count) {
      state.SkipWithError("collector retained the wrong cohort");
      return;
    }
    committed_bytes = static_cast<double>(heap.committed_bytes());
    live_bytes = static_cast<double>(remaining_bytes);
    before_bytes = static_cast<double>(allocated_bytes);
    reclaimed_bytes = static_cast<double>(allocated_bytes - remaining_bytes);
    reclaimed_objects = static_cast<double>(allocated_objects - remaining_objects);
  }
  state.counters["old_objects"] = static_cast<double>(old_count);
  state.counters["new_objects"] = static_cast<double>(kYoungObjects);
  state.counters["new_survivors"] = static_cast<double>(survivor_count);
  state.counters["maximum_step_ns"] = maximum_step_ns;
  const auto iterations = static_cast<double>(state.iterations());
  state.counters["p95_step_ns"] = percentile_step_ns / iterations;
  state.counters["start_ns"] = start_ns / iterations;
  state.counters["steps_per_cycle"] = step_count / iterations;
  state.counters["heap_before_bytes"] = before_bytes;
  state.counters["reclaimed_bytes"] = reclaimed_bytes;
  state.counters["reclaimed_objects"] = reclaimed_objects;
  state.counters["heap_live_bytes"] = live_bytes;
  state.counters["heap_committed_bytes"] = committed_bytes;
  profile.Report(state, "cohort-" + std::to_string(old_count) + "-" + std::to_string(budget));
}

BENCHMARK(CollectionCycle)
    ->Name("gc/cohort")
    ->Args({0, kSmallSurvivorSet, kSmallStepBudget})
    ->Args({kRetainedGraph, kSmallSurvivorSet, kSmallStepBudget})
    ->Args({kRetainedGraph, static_cast<std::int64_t>(kYoungObjects), kSmallStepBudget})
    ->Args({kRetainedGraph, kSmallSurvivorSet, kLargeStepBudget})
    ->UseManualTime();

void RootScanPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto text = runtime::Value::String(heap.AllocateString("rooted text"));
  if (text.AsString() == nullptr) {
    state.SkipWithError("cannot allocate root scan input");
    return;
  }
  const std::vector roots(count, text);
  const runtime::RootRange root_range(heap, roots.data(), roots.size());
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    state.SetIterationTime(profile.Start(heap, runtime::GcCollection::kFull) /
                           static_cast<double>(std::nano::den));
    profile.FinishCycle(heap, kSmallStepBudget);
    if (heap.object_count() != 1) {
      state.SkipWithError("collector lost a root scan input");
      return;
    }
  }
  GcPauseProfile::ReportScannedReferences(state, heap, count);
  profile.Report(state, "borrowed-root-scan");
}

BENCHMARK(RootScanPause)
    ->Name("gc/root_scan")
    ->Arg(4096)
    ->Arg(65536)
    ->Arg(1048576)
    ->UseManualTime();

void WideArrayPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = runtime::ValueKind::String}});
  runtime::Value array;
  const runtime::RootRange array_root(heap, &array, 1);
  {
    const auto text = runtime::Value::String(heap.AllocateString("array text"));
    if (text.AsString() == nullptr) {
      state.SkipWithError("cannot allocate wide array input");
      return;
    }
    const runtime::RootRange text_root(heap, &text, 1);
    auto* object = heap.AllocateArray(*layout, count);
    if (object == nullptr) {
      state.SkipWithError("cannot allocate wide reference array");
      return;
    }
    array = runtime::Value::Object(object);
    for (std::size_t index = 0; index < count; ++index) {
      if (!heap.SetElement(*object, static_cast<std::uint32_t>(index), text)) {
        state.SkipWithError("cannot initialize wide reference array");
        return;
      }
    }
  }
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    const auto first_step_ns = profile.MeasureFirstStep(heap, kSmallStepBudget);
    state.SetIterationTime(first_step_ns / static_cast<double>(std::nano::den));
    if (heap.object_count() != 2) {
      state.SkipWithError("collector lost a wide array reference");
      return;
    }
  }
  GcPauseProfile::ReportScannedReferences(state, heap, count);
  profile.Report(state, "wide-array-" + std::to_string(state.range(0)));
}

BENCHMARK(WideArrayPause)
    ->Name("gc/wide_array")
    ->Arg(4096)
    ->Arg(65536)
    ->Arg(1048576)
    ->Iterations(100)
    ->UseManualTime();

void MarkArrayWithAppends(benchmark::State& state) {
  constexpr std::uint32_t kAppends = 256;
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = runtime::ValueKind::String}});
  const auto count = static_cast<std::uint32_t>(state.range(0));
  std::array inputs{
      runtime::Value::String(heap.AllocateString("array text")),
      runtime::Value::Object(heap.AllocateArray(*layout, count)),
  };
  const runtime::RootRange roots(heap, inputs.data(), inputs.size());
  const auto text = inputs.front();
  auto* array = inputs.back().AsObject();
  if (text.AsString() == nullptr || array == nullptr ||
      !heap.ReserveArray(*array, count + kAppends) || !heap.FillArray(*array, text, 0, count)) {
    state.SkipWithError("cannot prepare array append inputs");
    return;
  }
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    const auto started = std::chrono::steady_clock::now();
    heap.StartCollection();
    for (std::uint32_t index = 0; index < kAppends; ++index) {
      if (!heap.PushArray(*array, text)) {
        state.SkipWithError("cannot append to the reserved array");
        return;
      }
      heap.Step(1);
    }
    while (heap.phase() == runtime::GcPhase::Mark) {
      heap.Step(1);
    }
    state.SetIterationTime(
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count());
    heap.FinishCollection();
    if (heap.object_count() != 2 || runtime::Heap::ArrayLength(*array) != count + kAppends ||
        heap.GetElement(*array, count + kAppends - 1).transform(&runtime::Value::AsString) !=
            text.AsString()) {
      state.SkipWithError("collector lost an appended reference");
      return;
    }
    for (std::uint32_t index = 0; index < kAppends; ++index) {
      if (!heap.PopArray(*array)) {
        state.SkipWithError("cannot restore array length");
        return;
      }
    }
  }
}

BENCHMARK(MarkArrayWithAppends)
    ->Name("gc/array_mark_with_appends")
    ->Arg(65536)
    ->Iterations(100)
    ->UseManualTime();

}  // namespace
}  // namespace vela::benchmarks
