#pragma once

#include <cstdint>
#include <expected>

#include "base/execution_status.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class NativeExecution;

[[nodiscard]] std::expected<Value, ExecutionStatus> CreateReactiveWatch(NativeExecution& execution,
                                                                        Value read,
                                                                        Value callback,
                                                                        std::uint32_t layout);
void DisposeReactiveWatch(NativeExecution& execution, HeapObject& subscription) noexcept;

}  // namespace vela::runtime
