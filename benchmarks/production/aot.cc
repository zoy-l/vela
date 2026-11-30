#include "benchmarks/production/aot.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <string>

#include <benchmark/benchmark.h>

#include "base/execution_status.h"
#include "benchmarks/process_memory.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/deadline_probe.h"
#include "benchmarks/production/measurement.h"
#include "benchmarks/production/soak.h"
#include "benchmarks/production_native/entries.h"
#include "runtime/async/future.h"
#include "runtime/async/future_operations.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/host_data.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/value.h"

namespace vela::benchmarks::production {

static std::int64_t ProductionDeadline([[maybe_unused]] runtime::NativeContext& context,
                                       std::int64_t milliseconds) noexcept {
  return DeadlineProbe::Target(milliseconds);
}
static void ProductionArrived(runtime::NativeContext& context, std::int64_t target) noexcept {
  runtime::HostData::Find<DeadlineProbe>(context.isolate())->Arrived(target);
}

static void DrainReady(runtime::Isolate& isolate) {
  while (isolate.scheduler().PumpOne(runtime::FuturePumpMode::ReadyWork) ==
         runtime::FuturePumpStep::Executed) {
  }
}

static std::expected<runtime::Value, ExecutionStatus> Complete(
    runtime::NativeExecution& execution,
    std::expected<runtime::Value, ExecutionStatus> value) {
  if (!value) {
    return value;
  }
  auto* future = runtime::AsFuture(*value);
  if (future == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (const auto ready = future->succeeded_value()) {
    return *ready;
  }
  auto& isolate = execution.isolate();
  const runtime::RootRange root(isolate.heap(), &*value, 1, std::nullopt);
  future->MarkObserved();
  if (isolate.scheduler().PumpUntil(*future) == runtime::FuturePumpResult::Idle) {
    return std::unexpected(ExecutionStatus::AsyncIdle);
  }
  if (const auto completed = future->succeeded_value()) {
    return *completed;
  }
  return std::unexpected(execution.RestoreFutureError(future->result()));
}

static std::expected<runtime::Value, ExecutionStatus> Invoke(runtime::NativeExecution& execution,
                                                             const Case& problem) {
  auto value = runtime::InvokeNativeTarget(execution, problem.function, {});
  return problem.completion == Completion::Future ? Complete(execution, value) : value;
}

static void ReportAotAllocations(benchmark::State& state,
                                 runtime::Isolate& isolate,
                                 runtime::NativeExecution& execution,
                                 const Case& problem,
                                 std::size_t baseline,
                                 std::size_t empty_baseline) {
  auto& heap = isolate.heap();
  const auto statistics = heap.allocation_statistics();
  const auto count = static_cast<double>(state.iterations());
  state.counters["allocations_per_invocation"] = static_cast<double>(statistics.count) / count;
  state.counters["allocation_bytes_per_invocation"] = static_cast<double>(statistics.bytes) / count;
  state.counters["peak_live_growth_bytes"] =
      static_cast<double>(statistics.peak_live_bytes - baseline);
  state.counters["baseline_bytes"] = static_cast<double>(baseline);
  DrainReady(isolate);
  heap.FinishCollection();
  heap.Collect();
  if (problem.family == Family::Churn) {
    const auto steady = heap.allocated_bytes();
    state.counters["steady_live_bytes"] = static_cast<double>(steady);
    constexpr std::size_t kRingTextGrowthLimit = kRingCapacity * kRingCapacity;
    if (steady > baseline + kRingTextGrowthLimit) {
      state.SkipWithError("AOT ring memory exceeded its bounded plateau");
    }
    auto cleaned = runtime::InvokeNativeTarget(execution, problem.cleanup, {});
    if (problem.cleanup_completion == Completion::Future) {
      cleaned = Complete(execution, cleaned);
    }
    if (!cleaned) {
      state.SkipWithError("AOT cleanup failed");
      return;
    }
    DrainReady(isolate);
    heap.FinishCollection();
    heap.Collect();
  }
  state.counters["retained_bytes"] = static_cast<double>(heap.allocated_bytes());
  const auto expected_retained = problem.family == Family::Churn ? empty_baseline : baseline;
  state.counters["expected_retained_bytes"] = static_cast<double>(expected_retained);
  if (heap.allocated_bytes() != expected_retained) {
    state.SkipWithError("AOT cleanup retained " + std::to_string(heap.allocated_bytes()) +
                        " bytes; expected " + std::to_string(expected_retained));
  }
  auto& scheduler = isolate.scheduler();
  state.counters["remaining_suspended_frames"] =
      static_cast<double>(scheduler.suspended_frame_count());
  state.counters["remaining_saved_bytes"] = static_cast<double>(scheduler.saved_state_bytes());
  if (scheduler.suspended_frame_count() != 0 || scheduler.saved_state_bytes() != 0) {
    state.SkipWithError("AOT completed async work retained suspended state");
  }
}

static void FinishAotSoak(benchmark::State& state,
                          runtime::Isolate& isolate,
                          runtime::NativeExecution& execution,
                          const Case& problem,
                          std::size_t empty_baseline,
                          SoakSamples& soak) {
  soak.Report(state);
  auto cleaned = runtime::InvokeNativeTarget(execution, problem.cleanup, {});
  if (problem.cleanup_completion == Completion::Future) {
    cleaned = Complete(execution, cleaned);
  }
  if (!cleaned) {
    state.SkipWithError("AOT soak cleanup failed");
    return;
  }
  DrainReady(isolate);
  auto& heap = isolate.heap();
  heap.FinishCollection();
  heap.Collect();
  const auto retained = heap.allocated_bytes();
  state.counters["retained_bytes"] = static_cast<double>(retained);
  state.counters["expected_retained_bytes"] = static_cast<double>(empty_baseline);
  auto& scheduler = isolate.scheduler();
  if (retained != empty_baseline || scheduler.suspended_frame_count() != 0 ||
      scheduler.saved_state_bytes() != 0) {
    state.SkipWithError("AOT soak cleanup retained state");
  }
}

struct HeapBaselines final {
  std::size_t empty;
  std::size_t steady;
};

static std::expected<HeapBaselines, std::string> PrepareAot(runtime::Isolate& isolate,
                                                            runtime::NativeExecution& execution,
                                                            const Case& problem) {
  const std::array input{
      runtime::EncodeNativeValue(runtime::Value::Integer(problem.size)),
      runtime::EncodeNativeValue(runtime::Value::Integer(kSuccess)),
  };
  if (!runtime::InvokeNativeTarget(execution, problem.prepare, input)) {
    return std::unexpected("AOT input preparation failed");
  }
  auto& heap = isolate.heap();
  heap.FinishCollection();
  heap.Collect();
  const auto empty_baseline = heap.allocated_bytes();
  const auto warmups = WarmupCount(problem);
  for (std::size_t warmup = 0; warmup < warmups; ++warmup) {
    const auto warm = Invoke(execution, problem);
    if (!warm || !warm->IsInteger() || warm->AsInteger() != problem.expected) {
      return std::unexpected("AOT warm-up checksum mismatch");
    }
  }
  DrainReady(isolate);
  heap.FinishCollection();
  heap.Collect();
  const auto baseline = heap.allocated_bytes();
  heap.ResetAllocationStatistics();
  return HeapBaselines{.empty = empty_baseline, .steady = baseline};
}

template <Measurement Mode>
static void MeasureAot(benchmark::State& state, const Case& problem, const Options& options) {
  runtime::Isolate isolate;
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
  const auto baselines = PrepareAot(isolate, execution, problem);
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
    auto value = Invoke(execution, problem);
    if (!value || !value->IsInteger() || value->AsInteger() != problem.expected) {
      state.SkipWithError("AOT checksum mismatch");
      return;
    }
    auto result = value->AsInteger();
    benchmark::DoNotOptimize(result);
    if constexpr (Mode == Measurement::Latency) {
      samples.Record(state, started);
    }
    if constexpr (Mode == Measurement::Soak) {
      soak->Record(state, started);
    }
  }
  if constexpr (Mode == Measurement::Latency) {
    samples.Report(state);
    ReportResidentMemory(state, *resident);
  }
  if constexpr (Mode == Measurement::Allocations) {
    ReportAotAllocations(state, isolate, execution, problem, baselines->steady, baselines->empty);
  }
  if constexpr (Mode == Measurement::Soak) {
    FinishAotSoak(state, isolate, execution, problem, baselines->empty, *soak);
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
