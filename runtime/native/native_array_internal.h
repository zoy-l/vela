#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>

#include "runtime/heap/heap.h"

namespace vela::runtime::internal {

enum class NativeArrayInitialization : std::uint8_t { Value, Default };

// 由调用者独占并经 Heap::FreeNative 释放；返回前建立所选初始化策略的全部元素。
template <class T>
[[nodiscard]] T* AllocateNativeArray(
    Heap& heap,
    std::size_t count,
    NativeArrayInitialization initialization = NativeArrayInitialization::Value) {
  if (count == 0 || count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
    return nullptr;
  }
  auto* values = static_cast<T*>(heap.AllocateNative(count * sizeof(T)));
  if (values != nullptr) {
    if (initialization == NativeArrayInitialization::Value) {
      std::uninitialized_value_construct_n(values, count);
    } else {
      std::uninitialized_default_construct_n(values, count);
    }
  }
  return values;
}

}  // namespace vela::runtime::internal
