#pragma once

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>

#include "base/execution_limits.h"
#include "base/execution_status.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_async.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace internal {

// 调用方只消费完成结果。计划内的中间值都不逃逸，且已证明每步最多入队一个续延。
// 队列已有可观察工作时用原入口；执行中收到控制请求时只物化尚未执行的后缀。
[[nodiscard, clang::always_inline]] inline std::optional<std::expected<Value, ExecutionStatus>>
TryInvokeAwaitedAsync(NativeExecution& execution, const NativeFunctionDescription& target) {
  const auto* plan = target.awaited;
  if (plan == nullptr) {
    return std::nullopt;
  }
  const auto& control = execution.control_state();
  const auto* requests = control.requests;
  std::byte stack_slot{};
  const auto stack_position = std::bit_cast<std::uintptr_t>(&stack_slot);
  const auto limit = execution.stack_limit();
  if (requests->load(std::memory_order_relaxed) != 0 ||
      execution.frame_count() > kMaxCallFrames - plan->maximum_depth || limit == 0 ||
      stack_position <= limit) {
    return std::nullopt;
  }
  const auto steps = plan->steps.size;
  if (steps != 0) {
    if (stack_position <= CachedNativeStackLimit(control) ||
        !execution.isolate().scheduler().CanDrainPrivateMicrotasks()) {
      return std::nullopt;
    }
    for (std::size_t step = 0; step < steps; ++step) {
      if (requests->load(std::memory_order_relaxed) != 0) [[unlikely]] {
        return MaterializeFoldedAsync(execution, *plan, step);
      }
    }
  }
  return Value::Integer(plan->value);
}

[[nodiscard]] std::expected<Value, ExecutionStatus> FinishNativeFuture(NativeExecution& execution,
                                                                       Value value,
                                                                       Future& future);

}  // namespace internal

[[nodiscard]] inline std::expected<Value, ExecutionStatus> AwaitNativeFuture(
    NativeExecution& execution,
    Value value) {
  auto* object = value.AsObjectOrNull();
  auto* future = object != nullptr ? Heap::GetFuture(*object) : nullptr;
  if (future == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (const auto completed = future->succeeded_value()) {
    return *completed;
  }
  return internal::FinishNativeFuture(execution, value, *future);
}

// 与调用后立即等待等价，调用方不持有结果 Future 句柄。
[[nodiscard]] inline std::expected<Value, ExecutionStatus> InvokeNativeAsyncToCompletion(
    NativeExecution& execution,
    const NativeFunctionDescription& target) {
  if (const auto awaited = internal::TryInvokeAwaitedAsync(execution, target)) {
    if (!*awaited || (*awaited)->IsInteger()) {
      return *awaited;
    }
    return AwaitNativeFuture(execution, **awaited);
  }
  const auto invoked = InvokeNativeTarget(execution, target, {});
  return invoked ? AwaitNativeFuture(execution, *invoked) : invoked;
}

}  // namespace vela::runtime
