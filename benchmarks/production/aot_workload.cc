#include "benchmarks/production/aot_workload.h"

#include <array>
#include <cstddef>
#include <expected>
#include <optional>

#include "base/execution_status.h"
#include "benchmarks/production/contract.h"
#include "runtime/async/future.h"
#include "runtime/async/future_operations.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/value/value.h"

namespace vela::benchmarks::production {

namespace {

std::size_t CollectWorkloadHeap(runtime::Isolate& isolate) {
  auto& scheduler = isolate.scheduler();
  while (scheduler.PumpOne(runtime::FuturePumpMode::ReadyWork) ==
         runtime::FuturePumpStep::Executed) {
  }
  auto& heap = isolate.heap();
  heap.Collect();
  return heap.allocated_bytes();
}

bool IsWithinWorkloadPlateau(std::size_t steady, std::size_t baseline) {
  return steady <= baseline || steady - baseline <= kRingCapacity * kRingCapacity;
}

}  // namespace

std::expected<runtime::Value, ExecutionStatus> CompleteWorkloadFuture(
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
  if (const auto ready = future->succeeded_value()) {
    return *ready;
  }
  return std::unexpected(execution.RestoreFutureError(future->result()));
}

std::expected<HeapBaselines, const char*> PrepareAotWorkload(runtime::NativeExecution& execution,
                                                             const Case& problem) {
  const std::array input{
      runtime::EncodeNativeValue(runtime::Value::Integer(problem.size)),
      runtime::EncodeNativeValue(runtime::Value::Integer(kSuccess)),
  };
  if (!runtime::InvokeNativeTarget(execution, problem.prepare, input)) {
    return std::unexpected("AOT input preparation failed");
  }
  auto& isolate = execution.isolate();
  const auto empty = CollectWorkloadHeap(isolate);
  const auto warmups = WarmupCount(problem);
  for (std::size_t warmup = 0; warmup < warmups; ++warmup) {
    if (const auto result = InvokeCheckedAotWorkload(execution, problem); !result) {
      return std::unexpected(result.error());
    }
  }
  const auto steady = CollectWorkloadHeap(isolate);
  isolate.heap().ResetAllocationStatistics();
  return HeapBaselines{.empty = empty, .steady = steady};
}

std::expected<WorkloadRetention, const char*> FinishAotWorkload(runtime::NativeExecution& execution,
                                                                const Case& problem,
                                                                HeapBaselines baselines) {
  auto& isolate = execution.isolate();
  const auto steady = CollectWorkloadHeap(isolate);
  auto retained = steady;
  const auto churn = problem.family == Family::Churn;
  if (churn) {
    if (!IsWithinWorkloadPlateau(steady, baselines.steady)) {
      return std::unexpected("AOT live memory exceeded the bounded plateau");
    }
    if (!InvokeAotWorkload(execution, problem.cleanup, problem.cleanup_completion)) {
      return std::unexpected("AOT workload cleanup failed");
    }
    retained = CollectWorkloadHeap(isolate);
  }
  const auto expected = churn ? baselines.empty : baselines.steady;
  const auto& scheduler = isolate.scheduler();
  if (retained != expected || scheduler.suspended_frame_count() != 0 ||
      scheduler.saved_state_bytes() != 0) {
    return std::unexpected("AOT cleanup retained temporary state");
  }
  return WorkloadRetention{.steady = steady, .retained = retained, .expected = expected};
}

}  // namespace vela::benchmarks::production
