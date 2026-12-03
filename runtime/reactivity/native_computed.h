#pragma once

#include <cstdint>
#include <expected>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
class NativeExecution;
struct HeapObject;

enum class ReactiveDependencyKind : std::uint8_t { Signal, Computed, List };

[[nodiscard]] constexpr bool IsUncacheableReactiveFailure(ExecutionStatus status) noexcept {
  return status == ExecutionStatus::OutOfMemory || status == ExecutionStatus::ExecutionStopped ||
         status == ExecutionStatus::ExecutionTimedOut;
}

// 返回本次收集保活的依赖记录；无收集者时为空，刷新源后可直接确认该记录的版本。
[[nodiscard]] std::expected<HeapObject*, ExecutionStatus> RecordReactiveRead(
    Isolate& isolate,
    HeapObject& owner,
    ReactiveSourceRecord& source,
    ReactiveDependencyKind kind);
[[nodiscard]] std::expected<void, ExecutionStatus>
RecordReactiveSignalRead(Isolate& isolate, HeapObject& owner, DeclarationId declaration);
[[nodiscard]] std::expected<Value, ExecutionStatus> ReadComputed(NativeExecution& execution,
                                                                 HeapObject& cell);

}  // namespace vela::runtime
