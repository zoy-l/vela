#pragma once

#include <cstdint>
#include <expected>

#include "base/execution_status.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Heap;
class Isolate;
class NativeExecution;

[[nodiscard]] std::expected<Value, ExecutionStatus> CreateReactiveScope(NativeExecution& execution,
                                                                        Value initialize,
                                                                        std::uint32_t layout);
[[nodiscard]] Value ReactiveScopeValue(const HeapObject& scope) noexcept;
[[nodiscard]] std::expected<Value, ExecutionStatus> DisposeReactiveScope(NativeExecution& execution,
                                                                         HeapObject& scope);
[[nodiscard]] std::expected<Value, ExecutionStatus> RegisterReactiveDisposal(Isolate& isolate,
                                                                             HeapObject* scope,
                                                                             Value action);
[[nodiscard]] std::expected<void, ExecutionStatus> AttachReactiveSubscription(
    Isolate& isolate,
    HeapObject& subscription);
void UnlinkReactiveSubscription(Heap& heap, const HeapObject& subscription) noexcept;
[[nodiscard]] Value ReactiveSubscriptionScope(const HeapObject& subscription) noexcept;

}  // namespace vela::runtime
