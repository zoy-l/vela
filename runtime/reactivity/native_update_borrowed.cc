#include "runtime/reactivity/native_update.h"

#include <cstdint>

#include "base/execution_status.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/reactivity/context.h"
#include "runtime/value/value.h"

namespace vela::runtime {

extern "C" std::uint8_t vela_native_v1_update_borrowed(NativeExecution* execution,
                                                       const void* fields,
                                                       NativeBorrowedUpdateEntry entry,
                                                       std::uint64_t depth,
                                                       NativeValue* result) {
  // 调用者持续保活字段，作用域在成功和错误退出时都归还同步写权限。
  const auto entered = ReactiveUpdateScope::Enter(execution->isolate().reactivity());
  if (!entered) {
    return ToNativeStatus(entered.error());
  }
  const auto status = entry(execution, fields, depth, result);
  if (status == ToNativeStatus(ExecutionStatus::Returned)) {
    *result = EncodeNativeValue(Value::Null());
  }
  return status;
}

}  // namespace vela::runtime
