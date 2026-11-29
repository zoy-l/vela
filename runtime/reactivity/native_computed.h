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

[[nodiscard]] std::expected<void, ExecutionStatus> RecordReactiveRead(Isolate& isolate,
                                                                      HeapObject& source,
                                                                      DeclarationId declaration,
                                                                      ReactiveVersion stamp,
                                                                      ReactiveDependencyKind kind);
[[nodiscard]] std::expected<Value, ExecutionStatus> ReadComputed(NativeExecution& execution,
                                                                 HeapObject& cell);

}  // namespace vela::runtime
