#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>

#include "base/execution_status.h"
#include "benchmarks/production/contract.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_execution.h"
#include "runtime/value/value.h"

namespace vela::runtime {
class NativeExecution;
}  // namespace vela::runtime

namespace vela::benchmarks::production {

std::expected<runtime::Value, ExecutionStatus> CompleteWorkloadFuture(
    runtime::NativeExecution& execution,
    std::expected<runtime::Value, ExecutionStatus> value);

inline std::expected<runtime::Value, ExecutionStatus> InvokeAotWorkload(
    runtime::NativeExecution& execution,
    std::uint32_t function,
    Completion completion) {
  if (completion == Completion::Immediate) {
    return runtime::InvokeNativeTarget(execution, function, {});
  }
  auto value = runtime::InvokeNativeFunctionForAwait(execution, function);
  if (value && value->IsInteger()) {
    return value;
  }
  return CompleteWorkloadFuture(execution, value);
}

inline std::expected<std::int64_t, const char*> InvokeCheckedAotWorkload(
    runtime::NativeExecution& execution,
    const Case& problem) {
  const auto value = InvokeAotWorkload(execution, problem.function, problem.completion);
  if (!value || !value->IsInteger() || value->AsInteger() != problem.expected) {
    return std::unexpected("AOT workload checksum mismatch");
  }
  return value->AsInteger();
}

struct HeapBaselines final {
  std::size_t empty;
  std::size_t steady;
};

struct WorkloadRetention final {
  std::size_t steady;
  std::size_t retained;
  std::size_t expected;
};

std::expected<HeapBaselines, const char*> PrepareAotWorkload(runtime::NativeExecution& execution,
                                                             const Case& problem);
std::expected<WorkloadRetention, const char*> FinishAotWorkload(runtime::NativeExecution& execution,
                                                                const Case& problem,
                                                                HeapBaselines baselines);

}  // namespace vela::benchmarks::production
