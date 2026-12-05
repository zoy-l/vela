#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_program_state.h"
#include "runtime/reactivity/context.h"
#include "runtime/value/value.h"

namespace vela::runtime::internal {

inline void StoreNativeGlobal(Heap& heap,
                              HeapObject& storage,
                              std::size_t index,
                              NativeProgramState::GlobalState& state,
                              Value value) noexcept {
  heap.SetValueSlot(storage, index, value);
  state = NativeProgramState::GlobalState::Ready;
}

// 调用方拥有实例借用及发布保护域。初始化器返回存储表示，不能套用导出结果的 enum 装箱。
inline std::expected<Value, ExecutionStatus> InitializeNativeGlobal(
    NativeExecution& execution,
    NativeEntry entry,
    HeapObject& storage,
    std::size_t index,
    NativeProgramState::GlobalState& state,
    std::uint32_t flags) {
  using State = NativeProgramState::GlobalState;
  if (state == State::Initializing) {
    return std::unexpected(ExecutionStatus::CyclicInitialization);
  }
  state = State::Initializing;
  NativeValue result;
  const auto status = static_cast<ExecutionStatus>(entry(&execution, nullptr, 0, &result));
  if (status != ExecutionStatus::Returned) {
    state = State::Uninitialized;
    return std::unexpected(status);
  }
  auto value = DecodeNativeValue(result);
  auto& isolate = execution.isolate();
  if (IsReactiveGlobal(flags)) {
    // signal 的入口返回初值，computed 的入口返回延迟求值闭包。
    // 单元分配成功后才发布，失败保留惰性初始化重试。
    auto& reactive = isolate.reactivity();
    auto* cell = (flags & static_cast<std::uint32_t>(GlobalFlag::Computed)) != 0
                     ? reactive.AllocateComputedCell(value)
                     : reactive.AllocateSignalCell(value);
    if (cell == nullptr) {
      state = State::Uninitialized;
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    value = Value::Object(cell);
  }
  StoreNativeGlobal(isolate.heap(), storage, index, state, value);
  return value;
}

}  // namespace vela::runtime::internal
