#pragma once

#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <vector>

#include "base/execution_status.h"
#include "runtime/async/execution_context.h"
#include "runtime/async/future.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class NativeInstance;
class NativeExecution;

struct ExecutionResult final {
  // 返回值或异常载荷借用 Isolate 堆；宿主须在下一次分配前保根。
  Value value = Value::Null();
  ExecutionStatus status = ExecutionStatus::Returned;
  std::vector<FutureTraceFrame> stack_trace;
  std::string message;
  ErrorOrigin origin;

  [[nodiscard]] bool Succeeded() const noexcept { return status == ExecutionStatus::Returned; }
};

[[nodiscard]] ExecutionResult ExecuteNativeFunction(NativeInstance& instance,
                                                    std::uint32_t function,
                                                    std::span<const Value> arguments = {});
// 仅消费完成值的入口。成功值可能是立即结果或需要由调用方驱动的 Future。
// 像普通入口一样用 AsFuture 识别需等待的值。
[[nodiscard]] ExecutionResult ExecuteNativeFunctionForAwait(NativeInstance& instance,
                                                            std::uint32_t function);
[[nodiscard]] std::expected<Value, ExecutionStatus> InvokeNativeFunctionForAwait(
    NativeExecution& execution,
    std::uint32_t function);
[[nodiscard]] ExecutionResult ExecuteNativeCallable(NativeInstance& instance,
                                                    Value callable,
                                                    std::span<const Value> arguments = {});
[[nodiscard]] ExecutionResult FutureFailure(const FutureResult& completion);

}  // namespace vela::runtime
