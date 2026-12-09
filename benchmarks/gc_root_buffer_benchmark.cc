#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <limits>
#include <memory>
#include <ratio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/functional/function_ref.h>

#include <benchmark/benchmark.h>
#include <vela/handles.h>
#include <vela/types.h>

#include "benchmarks/gc_pause_profile.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/root_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/isolate/layout_transaction.h"
#include "runtime/isolate/member_table.h"
#include "runtime/native/handle_access.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_program_state.h"
#include "runtime/reflection/reflection_index.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::benchmarks {
namespace {

constexpr std::size_t kRootChunk = 256;
constexpr std::size_t kControlChunk = 1024;
constexpr std::size_t kStepBudget = 16;

void MeasureCollections(
    benchmark::State& state,
    runtime::Heap& heap,
    std::string_view prefix,
    absl::FunctionRef<bool()> is_valid,
    const char* error,
    absl::FunctionRef<void()> prepare = [] {}) {
  GcPauseProfile profile;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    prepare();
    if (state.skipped()) {
      return;
    }
    profile.MeasureCollection(state, heap, kStepBudget);
    if (!is_valid()) {
      state.SkipWithError(error);
      return;
    }
  }
  profile.Report(state, prefix);
}

void MeasureRootCollection(benchmark::State& state,
                           runtime::Heap& heap,
                           std::string_view prefix,
                           const char* error) {
  GcPauseProfile profile;
  double start_ns = 0;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    const auto started_ns = profile.Start(heap, runtime::GcCollection::kFull);
    start_ns += started_ns;
    const auto elapsed_ns = started_ns + profile.FinishCycle(heap, kStepBudget);
    state.SetIterationTime(elapsed_ns / static_cast<double>(std::nano::den));
    if (heap.object_count() != 1) {
      state.SkipWithError(error);
      return;
    }
  }
  state.counters["start_ns"] = start_ns / static_cast<double>(state.iterations());
  profile.Report(state, prefix);
}

std::unique_ptr<runtime::NativeProgramState> MakeProgram(runtime::Isolate& isolate,
                                                         const runtime::NativeImage& image) {
  auto program = std::make_unique<runtime::NativeProgramState>(runtime::NativeHostTarget::Generic);
  program->isolate = &isolate;
  program->image = &image;
  return program;
}

const runtime::TypeSignature* CreateIntegerSignature(runtime::Isolate& isolate,
                                                      std::size_t parameter_count) {
  return isolate.CreateTypeSignature({
      .parameters = runtime::TypeSignature::Parameters(
          parameter_count,
          runtime::TypeSignature::Parameter{.type = {.kind = runtime::ValueKind::Integer}}),
  });
}

void RootBufferPause(benchmark::State& state) {
  using Clock = std::chrono::steady_clock;
  const auto strategy =
      state.range(0) == 0 ? runtime::GcStrategy::kIncremental : runtime::GcStrategy::kGenerational;
  const auto count = static_cast<std::size_t>(state.range(1));
  const bool distinct = state.range(2) != 0;
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven, strategy);
  auto& heap = isolate.heap();
  runtime::RootBuffer roots(heap, count);
  if (!roots.IsAllocated()) {
    state.SkipWithError("root buffer allocation failed");
    return;
  }
  runtime::Value text;
  for (std::size_t index = 0; index < count; ++index) {
    if (index == 0 || distinct) {
      text = runtime::Value::String(heap.AllocateString("root scan input"));
      if (text.AsString() == nullptr) {
        state.SkipWithError("root value allocation failed");
        return;
      }
    }
    roots.Set(index, text);
  }
  double maximum_root_ns = 0;
  double maximum_other_ns = 0;
  double p99_root_ns = 0;
  std::vector<double> root_steps;
  GcPauseProfile profile;
  root_steps.reserve((count / kRootChunk) + 2);
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    root_steps.clear();
    const auto started = Clock::now();
    const auto start_ns = profile.Start(heap, runtime::GcCollection::kFull);
    maximum_root_ns = std::max(maximum_root_ns, start_ns);
    while (heap.IsCollecting()) {
      const auto phase = heap.phase();
      const auto elapsed = profile.Step(heap, kStepBudget);
      if (phase == runtime::GcPhase::Roots) {
        root_steps.push_back(elapsed);
        maximum_root_ns = std::max(maximum_root_ns, elapsed);
      } else {
        maximum_other_ns = std::max(maximum_other_ns, elapsed);
      }
    }
    state.SetIterationTime(std::chrono::duration<double>(Clock::now() - started).count());
    std::ranges::sort(root_steps);
    p99_root_ns += SortedGcPercentile(root_steps, GcPercentile::P99);
    if (heap.object_count() != (distinct ? count : 1)) {
      state.SkipWithError("root buffer lost a live object");
      return;
    }
  }
  state.counters["maximum_root_pause_ns"] = maximum_root_ns;
  state.counters["p99_root_pause_ns"] = p99_root_ns / static_cast<double>(state.iterations());
  state.counters["maximum_other_phase_ns"] = maximum_other_ns;
  state.counters["root_slots"] = static_cast<double>(count);
  profile.Report(state,
                 "roots-" + std::to_string(state.range(0)) + "-" + std::to_string(state.range(2)));
}

void RootReadControl(benchmark::State& state) {
  const auto count = static_cast<std::size_t>(state.range(0));
  runtime::Heap heap(std::numeric_limits<std::size_t>::max());
  const std::vector<runtime::Value> values(count, runtime::Value::Integer(42));
  const std::span<const runtime::Value> input(values);
  GcPauseProfile profile;
  constexpr std::size_t kCycles = 340;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    double elapsed_ns = 0;
    for (std::size_t cycle = 0; cycle < kCycles; ++cycle) {
      for (std::size_t index = 0; index < count; index += kControlChunk) {
        elapsed_ns += profile.ReadControl(heap, input.subspan(index, kControlChunk));
      }
    }
    state.SetIterationTime(elapsed_ns / static_cast<double>(std::nano::den));
  }
  profile.Report(state, "plain-memory-control");
}

void RootRegistryPause(benchmark::State& state) {
  runtime::Heap heap(std::numeric_limits<std::size_t>::max(), runtime::GcScheduling::kHostDriven);
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto text = runtime::Value::String(heap.AllocateString("registered root"));
  if (text.AsString() == nullptr) {
    state.SkipWithError("cannot allocate registry input");
    return;
  }
  std::vector<std::unique_ptr<runtime::RootBuffer>> buffers;
  buffers.reserve(count);
  for (std::size_t index = 0; index < count; ++index) {
    auto root = std::make_unique<runtime::RootBuffer>(heap, 1);
    if (!root->IsAllocated()) {
      state.SkipWithError("cannot allocate registry root");
      return;
    }
    root->Set(0, text);
    buffers.push_back(std::move(root));
  }
  MeasureRootCollection(state, heap, "root-registry", "registry scan lost its live object");
}

void HandleRootPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto text = runtime::Value::String(heap.AllocateString("local handle root"));
  if (text.AsString() == nullptr) {
    state.SkipWithError("cannot allocate handle root input");
    return;
  }
  HandleScope scope(isolate);
  for (std::size_t index = 0; index < count; ++index) {
    if (!internal::HandleAccess::Root<String>(scope, text)) {
      state.SkipWithError("cannot allocate local handle slot");
      return;
    }
  }
  MeasureRootCollection(state, heap, "handle-roots", "handle scan lost its live object");
}

void MetadataHeapPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto* node_layout = isolate.CreateClassLayout(0, {});
  runtime::TypeConstraint retained_type;
  {
    runtime::LayoutTransaction transaction(isolate, runtime::LayoutLifetime::Collectible);
    retained_type = {
        .kind = runtime::ValueKind::Object,
        .object_kind = runtime::ObjectKind::Array,
        .array = isolate.CreateArrayLayout({
            .element = {.kind = runtime::ValueKind::String, .nullable = true},
        }),
    };
    transaction.CommitStructural();
  }
  const runtime::RootRange type_root(heap, std::span(&retained_type, 1));
  runtime::RootBuffer objects(heap, count);
  if (!objects.IsAllocated()) {
    state.SkipWithError("cannot allocate metadata workload roots");
    return;
  }
  for (std::size_t index = 0; index < count; ++index) {
    auto* object = heap.AllocateInstance(*node_layout);
    if (object == nullptr) {
      state.SkipWithError("cannot allocate metadata workload objects");
      return;
    }
    objects.Set(index, runtime::Value::Object(object));
  }
  MeasureCollections(
      state, heap, "metadata-heap", [&] { return heap.object_count() == count; },
      "metadata collection lost a rooted object");
}

void MetadataTablesPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto initial = isolate.layout_counts();
  GcPauseProfile profile;
  double classes_max_ns = 0;
  double nominals_max_ns = 0;
  double other_max_ns = 0;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    {
      runtime::LayoutTransaction transaction(isolate, runtime::LayoutLifetime::Collectible);
      for (std::size_t index = 0; index < count; ++index) {
        benchmark::DoNotOptimize(isolate.CreateClassLayout(0, {}));
      }
      transaction.CommitImage();
    }
    auto previous = isolate.layout_counts();
    double elapsed_ns = profile.Start(heap, runtime::GcCollection::kFull);
    while (heap.IsCollecting()) {
      const auto pause_ns = profile.Step(heap, kStepBudget);
      elapsed_ns += pause_ns;
      const auto current = isolate.layout_counts();
      if (current.classes < previous.classes) {
        classes_max_ns = std::max(classes_max_ns, pause_ns);
      }
      if (current.nominal_types < previous.nominal_types) {
        nominals_max_ns = std::max(nominals_max_ns, pause_ns);
      }
      if (current == previous) {
        other_max_ns = std::max(other_max_ns, pause_ns);
      }
      previous = current;
    }
    state.SetIterationTime(elapsed_ns / static_cast<double>(std::nano::den));
    if (isolate.layout_counts() != initial) {
      state.SkipWithError("metadata table collection did not release unused layouts");
      return;
    }
  }
  state.counters["class_reclamation_max_ns"] = classes_max_ns;
  state.counters["nominal_reclamation_max_ns"] = nominals_max_ns;
  state.counters["other_metadata_max_ns"] = other_max_ns;
  profile.Report(state, "metadata-tables");
}

void MetadataSignaturePause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  runtime::TypeConstraint signature;
  {
    runtime::LayoutTransaction transaction(isolate, runtime::LayoutLifetime::Collectible);
    signature = {
        .kind = runtime::ValueKind::Object,
        .signature = CreateIntegerSignature(isolate, count),
    };
    transaction.CommitStructural();
  }
  const runtime::RootRange root(heap, std::span(&signature, 1));
  MeasureCollections(
      state, heap, "metadata-signature",
      [&] { return signature.signature->parameters.size() == count; },
      "metadata signature lost its parameters");
}

void MetadataSignatureRetirementPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto initial = isolate.layout_counts();
  MeasureCollections(
      state, heap, "metadata-signature-retirement",
      [&] { return isolate.layout_counts() == initial; },
      "type signature retirement did not reclaim unused signatures",
      [&] {
        runtime::LayoutTransaction transaction(isolate, runtime::LayoutLifetime::Collectible);
        benchmark::DoNotOptimize(CreateIntegerSignature(isolate, count));
        transaction.CommitStructural();
      });
}

void MetadataSignatureGraphPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto initial = isolate.layout_counts();
  runtime::TypeConstraint type{.kind = runtime::ValueKind::Integer};
  {
    runtime::LayoutTransaction transaction(isolate, runtime::LayoutLifetime::Collectible);
    for (std::size_t index = 0; index < count; ++index) {
      type = {
          .kind = runtime::ValueKind::Object,
          .signature = isolate.CreateTypeSignature({.parameters = {}, .result = type}),
      };
    }
    transaction.CommitStructural();
  }
  const runtime::RootRange root(heap, std::span(&type, 1));
  MeasureCollections(
      state, heap, "metadata-signature-graph",
      [&] { return isolate.layout_counts().signatures == initial.signatures + count; },
      "metadata graph collection lost a reachable signature");
}

void MetadataSignatureBulkRetirementPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto initial = isolate.layout_counts();
  MeasureCollections(
      state, heap, "metadata-signature-bulk-retirement",
      [&] { return isolate.layout_counts() == initial; },
      "signature graph retirement did not reclaim unused metadata",
      [&] {
        runtime::LayoutTransaction transaction(isolate, runtime::LayoutLifetime::Collectible);
        for (std::size_t index = 0; index < count; ++index) {
          const auto* nominal = isolate.CreateNominalType({.interfaces = {}, .declaration = {}});
          benchmark::DoNotOptimize(isolate.CreateTypeSignature({
              .parameters = {{.type = {.kind = runtime::ValueKind::Object, .nominal = nominal}}},
          }));
        }
        transaction.CommitImage();
      });
}

void NativeProgramRetirementPause(benchmark::State& state) {
  const runtime::NativeImage image;
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  const auto initial = isolate.layout_counts();
  MeasureCollections(
      state, heap, "native-program-retirement",
      [&] { return heap.object_count() == 0 && isolate.layout_counts() == initial; },
      "native program retirement did not clear owned layouts",
      [&] {
        runtime::LayoutTransaction transaction(isolate, runtime::LayoutLifetime::Collectible);
        auto program = MakeProgram(isolate, image);
        program->layouts.classes.reserve(count);
        for (std::size_t index = 0; index < count; ++index) {
          program->layouts.classes.push_back(isolate.CreateClassLayout(0, {}));
        }
        auto* anchor = heap.AllocateNativeProgram(std::move(program));
        if (anchor == nullptr) {
          state.SkipWithError("cannot allocate native program");
          return;
        }
        transaction.CommitNative(*anchor);
      });
}

void NativeProgramCacheRetirementPause(benchmark::State& state) {
  const runtime::NativeImage image;
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  MeasureCollections(
      state, heap, "native-program-cache-retirement",
      [&] { return heap.object_count() == 0 && heap.allocated_bytes() == 0; },
      "native program cache retirement did not finish",
      [&] {
        auto program = MakeProgram(isolate, image);
        program->field_caches.resize(count);
        program->call_signatures.resize(count);
        for (std::size_t index = 0; index < count; ++index) {
          constexpr std::size_t kFields = 8;
          auto* caches = static_cast<runtime::NativeFieldCache*>(
              heap.AllocateNative(kFields * sizeof(runtime::NativeFieldCache)));
          if (caches == nullptr) {
            state.SkipWithError("cannot allocate native field cache storage");
            return;
          }
          std::uninitialized_value_construct_n(caches, kFields);
          program->field_caches[index] = std::span(caches, kFields);
          program->call_signatures[index] = program->call_signature_pool.Create();
        }
        if (heap.AllocateNativeProgram(std::move(program)) == nullptr) {
          state.SkipWithError("cannot allocate native program with caches");
          return;
        }
      });
}

void NativeReflectionRetirementPause(benchmark::State& state) {
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  std::vector<runtime::NativeReflectionMember> members(count);
  for (std::size_t index = 0; index < count; ++index) {
    members[index].declaration = DeclarationId{index + 1};
  }
  const std::array<runtime::NativeReflectionType, 1> descriptions{};
  const std::array<runtime::TypeConstraint, 1> types{
      runtime::TypeConstraint{.kind = runtime::ValueKind::String},
  };
  runtime::NativeImage image;
  image.reflection_types = {.data = descriptions.data(), .size = descriptions.size()};
  image.reflection_members = {.data = members.data(), .size = members.size()};
  MeasureCollections(
      state, heap, "native-reflection-retirement",
      [&] { return heap.object_count() == 0 && heap.allocated_bytes() == 0; },
      "reflection retirement retained native storage",
      [&] {
        auto program = MakeProgram(isolate, image);
        auto reflection = runtime::ReflectionIndex::Create(heap, image, types);
        if (!reflection) {
          state.SkipWithError("cannot create reflection index");
          return;
        }
        program->reflection = std::move(*reflection);
        for (const auto& member : members) {
          if (!program->reflection->Signature(member)) {
            state.SkipWithError("cannot cache reflection signature");
            return;
          }
        }
        if (heap.AllocateNativeProgram(std::move(program)) == nullptr) {
          state.SkipWithError("cannot allocate reflected native program");
          return;
        }
      });
}

void NativeMemberRetirementPause(benchmark::State& state) {
  const runtime::NativeImage image;
  runtime::Isolate isolate(std::numeric_limits<std::size_t>::max(),
                           runtime::GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto count = static_cast<std::size_t>(state.range(0));
  std::vector<std::string> names(count);
  std::vector<runtime::MemberTable::Member> members(count);
  for (std::size_t index = 0; index < count; ++index) {
    names[index] = "member_name_owning_external_string_" + std::to_string(index);
    members[index].name = names[index];
  }
  const std::array<runtime::TypeConstraint, 1> types{
      runtime::TypeConstraint{.kind = runtime::ValueKind::String},
  };
  MeasureCollections(
      state, heap, "native-member-retirement", [&] { return heap.object_count() == 0; },
      "native member retirement retained its program",
      [&] {
        auto program = MakeProgram(isolate, image);
        program->members = runtime::MemberTable(isolate.layout_buffers(), types, members);
        if (heap.AllocateNativeProgram(std::move(program)) == nullptr) {
          state.SkipWithError("cannot allocate native member owner");
          return;
        }
      });
}

void EmptyProbeControl(benchmark::State& state) {
  runtime::Heap heap(std::numeric_limits<std::size_t>::max());
  GcPauseProfile profile;
  constexpr std::size_t kSamples = 1000000;
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    double elapsed_ns = 0;
    for (std::size_t index = 0; index < kSamples; ++index) {
      elapsed_ns += profile.ReadControl(heap, {});
    }
    state.SetIterationTime(elapsed_ns / static_cast<double>(std::nano::den));
  }
  profile.Report(state, "empty-probe-control");
}

BENCHMARK(RootBufferPause)
    ->Name("gc/root_buffer")
    ->Args({0, 1048576, 0})
    ->Args({1, 1048576, 0})
    ->Args({0, 1048576, 1})
    ->Args({1, 1048576, 1})
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(RootReadControl)
    ->Name("gc/root_read_control")
    ->Arg(1048576)
    ->Iterations(1)
    ->UseManualTime();

BENCHMARK(EmptyProbeControl)->Name("gc/empty_probe_control")->Iterations(1)->UseManualTime();

BENCHMARK(RootRegistryPause)
    ->Name("gc/root_registry")
    ->Arg(262144)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(HandleRootPause)->Name("gc/handle_roots")->Arg(1048576)->Iterations(10)->UseManualTime();

BENCHMARK(MetadataHeapPause)
    ->Name("gc/metadata_heap")
    ->Arg(1048576)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(MetadataTablesPause)
    ->Name("gc/metadata_tables")
    ->Arg(65536)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(MetadataSignaturePause)
    ->Name("gc/metadata_signature")
    ->Arg(262144)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(MetadataSignatureRetirementPause)
    ->Name("gc/metadata_signature_retirement")
    ->Arg(262144)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(MetadataSignatureGraphPause)
    ->Name("gc/metadata_signature_graph")
    ->Arg(262144)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(MetadataSignatureBulkRetirementPause)
    ->Name("gc/metadata_signature_bulk_retirement")
    ->Arg(65536)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(NativeProgramRetirementPause)
    ->Name("gc/native_program_retirement")
    ->Arg(65536)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(NativeProgramCacheRetirementPause)
    ->Name("gc/native_program_cache_retirement")
    ->Arg(65536)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(NativeReflectionRetirementPause)
    ->Name("gc/native_reflection_retirement")
    ->Arg(65536)
    ->Arg(262144)
    ->Iterations(10)
    ->UseManualTime();

BENCHMARK(NativeMemberRetirementPause)
    ->Name("gc/native_member_retirement")
    ->Arg(65536)
    ->Arg(262144)
    ->Iterations(10)
    ->UseManualTime();

}  // namespace
}  // namespace vela::benchmarks
