#include "runtime/native/native_stack.h"

#include <cstdint>
#include <utility>

#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"

namespace vela::runtime {
namespace {

struct StackInvocation final {
  NativeControlState* control;
  NativeStackEntry entry;
  void* argument;
};

}  // namespace

NativeStackPool::~NativeStackPool() {
  ReleaseSegments();
}

std::uint8_t NativeStackPool::InvokeEntry(void* argument) noexcept {
  const auto& invocation = *static_cast<StackInvocation*>(argument);
  const auto bounds = CurrentNativeStackBounds();
  if (!bounds) {
    return ToNativeStatus(bounds.error());
  }
  const auto limit = NativeStackLimit(*bounds);
  if (!limit) {
    return ToNativeStatus(limit.error());
  }
  auto& control = *invocation.control;
  const auto previous_callback_limit = control.callback_stack_limit;
  const auto previous_stack_bytes = control.cached_stack_bytes;
  control.callback_stack_limit = *limit;
  control.cached_stack_bytes = bounds->upper - bounds->lower;
  // 原段的逻辑帧、checkpoint 和 GC 根保持有效；这里只发布当前段的回调预算。
  const auto status = invocation.entry(invocation.argument);
  control.cached_stack_bytes = previous_stack_bytes;
  control.callback_stack_limit = previous_callback_limit;
  return status;
}

std::uint8_t NativeStackPool::Invoke(NativeStackEntry entry, void* argument) noexcept {
  StackInvocation invocation{.control = control_, .entry = entry, .argument = argument};
  return CallOnSegment(&InvokeEntry, &invocation);
}

std::uint8_t NativeExecution::GrowStack(NativeStackContinuation entry, void* argument) noexcept {
  struct Continuation {
    NativeExecution* parent;
    NativeStackContinuation entry;
    void* argument;
  } continuation{.parent = this, .entry = entry, .argument = argument};
  const auto invoke = +[](void* data) noexcept -> std::uint8_t {
    const auto& call = *static_cast<Continuation*>(data);
    auto& parent = *call.parent;
    NativeExecution execution(parent.instance(), &parent);
    // 扩栈接续同一次执行，异常所有权随之移交；构造与移交都不触发托管分配。
    const auto transfer = [](NativeExecution& source, NativeExecution& destination) {
      const auto exception = source.TakeException();
      if (!exception.IsNull()) {
        destination.SetException(exception);
      }
      destination.exception_allocation_failed_ =
          std::exchange(source.exception_allocation_failed_, false);
    };
    transfer(parent, execution);
    const auto status = call.entry(call.argument, &execution);
    transfer(execution, parent);
    return status;
  };
  return control_state_->stack_pool.Invoke(invoke, &continuation);
}

extern "C" std::uint8_t vela_native_v1_grow_stack(NativeExecution* execution,
                                                  NativeStackContinuation entry,
                                                  void* argument) noexcept {
  return execution->GrowStack(entry, argument);
}

extern "C" std::uint8_t vela_native_v1_grow_host_stack(NativeHostContext* context,
                                                       NativeHostStackContinuation entry,
                                                       void* argument) noexcept {
  struct Continuation {
    NativeHostContext* parent;
    NativeHostStackContinuation entry;
    void* argument;
  } continuation{.parent = context, .entry = entry, .argument = argument};
  const auto invoke = +[](void* data) noexcept -> std::uint8_t {
    const auto& call = *static_cast<Continuation*>(data);
    auto& parent = *call.parent;
    auto active = parent;
    active.stack_limit = active.control->callback_stack_limit;
    const auto status = call.entry(call.argument, &active);
    parent.trace_count = active.trace_count;
    parent.trace = active.trace;
    return status;
  };
  return context->control->stack_pool.Invoke(invoke, &continuation);
}

extern "C" std::uint8_t vela_native_v1_grow_callback_stack(const NativeControlState* control,
                                                           NativeStackEntry entry,
                                                           void* argument) noexcept {
  return control->stack_pool.Invoke(entry, argument);
}

}  // namespace vela::runtime
