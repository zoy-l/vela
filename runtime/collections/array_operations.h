#pragma once

#include <cstdint>
#include <expected>
#include <span>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/value/value.h"

namespace vela::runtime {

// 只接收整数比较器的差值检查及已证明的升序、降序操作。
[[nodiscard]] std::expected<Value, ExecutionStatus> ExecuteIntegerArrayOrder(Builtin builtin,
                                                                             HeapObject& array);

// 原生整数参数位于独立的调用帧。splice 的前两个参数是起点与删除数。
[[nodiscard]] std::expected<Value, ExecutionStatus> ExecuteIntegerArrayBatch(
    Builtin builtin,
    HeapObject& array,
    std::span<const std::int64_t> arguments,
    Heap& heap);

[[nodiscard]] std::expected<Value, ExecutionStatus>
ExecuteArrayBuiltin(Builtin builtin, std::span<const Value> arguments, Heap& heap);

}  // namespace vela::runtime
