#include "benchmarks/production/aot.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <string>

#include <benchmark/benchmark.h>

#include "benchmarks/process_memory.h"
#include "benchmarks/production/aot_workload.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/deadline_probe.h"
#include "benchmarks/production/measurement.h"
#include "benchmarks/production/soak.h"
#include "benchmarks/production_native/entries.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/host_data.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_instance.h"

namespace vela::benchmarks::production {

static std::int64_t ProductionDeadline([[maybe_unused]] runtime::NativeContext& context,
                                       std::int64_t milliseconds) noexcept {
  return DeadlineProbe::Target(milliseconds);
}
static void ProductionArrived(runtime::NativeContext& context, std::int64_t target) noexcept {
  runtime::HostData::Find<DeadlineProbe>(context.isolate())->Arrived(target);
}

static void ReportAotRetention(
    benchmark::State& state,
    const std::expected<WorkloadRetention, const char*>& retention) {
  if (!retention) {
    state.SkipWithError(retention.error());
    return;
  }
  state.counters["retained_bytes"] = static_cast<double>(retention->retained);
  state.counters["expected_retained_bytes"] = static_cast<double>(retention->expected);
}

static void ReportAotAllocations(benchmark::State& state,
                                 runtime::Isolate& isolate,
                                 runtime::NativeExecution& execution,
                                 const Case& problem,
                                 HeapBaselines baselines) {
  auto& heap = isolate.heap();
  const auto statistics = heap.allocation_statistics();
  const auto count = static_cast<double>(state.iterations());
  state.counters["allocations_per_invocation"] = static_cast<double>(statistics.count) / count;
  state.counters["allocation_bytes_per_invocation"] = static_cast<double>(statistics.bytes) / count;
  state.counters["peak_live_growth_bytes"] =
      static_cast<double>(statistics.peak_live_bytes - baselines.steady);
  state.counters["baseline_bytes"] = static_cast<double>(baselines.steady);
  const auto retention = FinishAotWorkload(execution, problem, baselines);
  ReportAotRetention(state, retention);
  if (state.skipped()) {
    return;
  }
  if (problem.family == Family::Churn) {
    state.counters["steady_live_bytes"] = static_cast<double>(retention->steady);
  }
  auto& scheduler = isolate.scheduler();
  state.counters["remaining_suspended_frames"] =
      static_cast<double>(scheduler.suspended_frame_count());
  state.counters["remaining_saved_bytes"] = static_cast<double>(scheduler.saved_state_bytes());
}

static void FinishAotSoak(benchmark::State& state,
                          runtime::NativeExecution& execution,
                          const Case& problem,
                          HeapBaselines baselines,
                          SoakSamples& soak) {
  soak.Report(state);
  const auto retention = FinishAotWorkload(execution, problem, baselines);
  ReportAotRetention(state, retention);
}

template <Measurement Mode>
static void MeasureAot(benchmark::State& state, const Case& problem, const Options& options) {
  const auto strategy = options.collector == Collector::Generational
                            ? runtime::GcStrategy::kGenerational
                            : runtime::GcStrategy::kIncremental;
  runtime::Isolate isolate(runtime::kDefaultGcThreshold, runtime::GcScheduling::kAutomatic,
                           strategy);
  DeadlineProbe probe;
  const runtime::HostData attached(isolate, probe);
  if (!isolate.RegisterNative(
          runtime::NativeFunction::Bind<ProductionDeadline>("productionDeadline")) ||
      !isolate.RegisterNative(
          runtime::NativeFunction::Bind<ProductionArrived>("productionArrived"))) {
    state.SkipWithError("Timer probe binding failed");
    return;
  }
  const auto instance = runtime::NativeInstance::Instantiate(isolate, *kImage);
  if (!instance) {
    state.SkipWithError(instance.error().message);
    return;
  }
  runtime::NativeExecution execution(**instance);
  const auto baselines = PrepareAotWorkload(execution, problem);
  if (!baselines) {
    state.SkipWithError(baselines.error());
    return;
  }
  probe.Reset();
  LatencySamples samples(Mode == Measurement::Latency ? options.samples : 0);
  std::unique_ptr<SoakSamples> soak;
  if constexpr (Mode == Measurement::Soak) {
    soak = std::make_unique<SoakSamples>(options, "aot", problem.name);
    if (!soak->IsReady()) {
      state.SkipWithError("Cannot create soak timeline");
      return;
    }
  }
  const auto resident = CurrentResidentBytes();
  if (!resident) {
    state.SkipWithError(resident.error());
    return;
  }
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    benchmark::ClobberMemory();
    [[maybe_unused]] LatencySamples::Clock::time_point started;
    if constexpr (Mode == Measurement::Latency || Mode == Measurement::Soak) {
      started = LatencySamples::Clock::now();
    }
    auto value = InvokeCheckedAotWorkload(execution, problem);
    if (!value) {
      state.SkipWithError(value.error());
      return;
    }
    auto result = *value;
    benchmark::DoNotOptimize(result);
    if constexpr (Mode == Measurement::Latency) {
      samples.Record(state, started);
    }
    if constexpr (Mode == Measurement::Soak) {
      soak->Record(state, started);
    }
  }
  const auto& heap = isolate.heap();
  state.counters["gc_minor_cycles"] = static_cast<double>(heap.minor_collections());
  state.counters["gc_full_cycles"] = static_cast<double>(heap.full_collections());
  if constexpr (Mode == Measurement::Latency) {
    samples.Report(state);
    ReportResidentMemory(state, *resident);
  }
  if constexpr (Mode == Measurement::Allocations) {
    ReportAotAllocations(state, isolate, execution, problem, *baselines);
  }
  if constexpr (Mode == Measurement::Soak) {
    FinishAotSoak(state, execution, problem, *baselines, *soak);
  }
  state.counters["result"] = static_cast<double>(problem.expected);
  if (problem.kind == Kind::AsyncDeadline) {
    probe.Report(state);
  }
  state.counters["expected_result"] = static_cast<double>(problem.expected);
}

void RunAot(benchmark::State& state, const Case& problem, const Options& options) {
  switch (options.measurement) {
    case Measurement::Throughput: {
      MeasureAot<Measurement::Throughput>(state, problem, options);
      return;
    }
    case Measurement::Latency: {
      MeasureAot<Measurement::Latency>(state, problem, options);
      return;
    }
    case Measurement::Allocations: {
      MeasureAot<Measurement::Allocations>(state, problem, options);
      return;
    }
    case Measurement::Soak:
      MeasureAot<Measurement::Soak>(state, problem, options);
      return;
  }
}

}  // namespace vela::benchmarks::production
