#pragma once

#include <expected>
#include <span>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/native/native_abi.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

// 位置链持有容器身份、已求值的键与必要的父位置；只投影 struct 值，class 引用在求值时固定。
[[nodiscard]] std::expected<Value, ExecutionStatus>
CreateDynamicPlace(NativeExecution& execution, Builtin operation, std::span<const Value> arguments);
[[nodiscard]] std::expected<Value, ExecutionStatus> ReadDynamicPlace(NativeExecution& execution,
                                                                     Value place);
[[nodiscard]] bool IsMutableDynamicPlace(NativeExecution& execution, Value place);
[[nodiscard]] std::expected<void, ExecutionStatus> WriteDynamicPlace(NativeExecution& execution,
                                                                     Value place,
                                                                     Value value);

struct DynamicStructReceiver final {
  Value place;
  const ClassLayout* layout = nullptr;
};

[[nodiscard]] NativeStructPlace BindDynamicStructReceiver(DynamicStructReceiver& receiver) noexcept;

}  // namespace vela::runtime
