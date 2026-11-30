#include "runtime/native/native_stack.h"
#include "runtime/native/native_stack_internal.h"

#include <pthread.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>

#include "base/execution_status.h"

namespace vela::runtime {

std::expected<NativeStackBounds, ExecutionStatus> CurrentNativeStackBounds() noexcept {
  if (const auto* active = ActiveNativeStackBounds()) {
    return *active;
  }
  // 线程栈区在线程存活期间固定；与 Darwin 一样只缓存成功的查询。
  constinit thread_local NativeStackBounds bounds{};
  if (bounds.upper != 0) {
    return bounds;
  }
  pthread_attr_t attributes;
  if (pthread_getattr_np(pthread_self(), &attributes) != 0) {
    return std::unexpected(ExecutionStatus::NativeFailure);
  }
  void* address = nullptr;
  std::size_t size = 0;
  const auto result = pthread_attr_getstack(&attributes, &address, &size);
  pthread_attr_destroy(&attributes);
  if (result != 0) {
    return std::unexpected(ExecutionStatus::NativeFailure);
  }
  const auto lower = std::bit_cast<std::uintptr_t>(address);
  bounds = {.lower = lower, .upper = lower + size};
  return bounds;
}

}  // namespace vela::runtime
