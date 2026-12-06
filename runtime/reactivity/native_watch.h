#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class NativeExecution;

[[nodiscard]] std::expected<Value, ExecutionStatus> CreateReactiveWatch(
    NativeExecution& execution,
    Value read,
    Value callback,
    std::uint32_t layout,
    std::optional<ReactiveListWatchLayouts> list = std::nullopt);
void DisposeReactiveWatch(NativeExecution& execution, HeapObject& subscription) noexcept;

}  // namespace vela::runtime
