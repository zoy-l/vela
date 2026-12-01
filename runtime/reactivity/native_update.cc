#include "runtime/reactivity/native_update.h"

#include <cstdint>
#include <optional>

#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_image.h"
#include "runtime/reactivity/context.h"
#include "runtime/value/value.h"

namespace vela::runtime {

extern "C" std::uint8_t vela_native_v1_update_closure(NativeExecution* execution,
                                                      HeapObject* closure,
                                                      NativeNullaryEntry entry,
                                                      NativeValue* result) {
  const auto retained = Value::Object(closure);
  const RootRange root(execution->isolate().heap(), &retained, 1, std::nullopt);
  const auto entered = ReactiveUpdateScope::Enter(execution->isolate().reactivity());
  if (!entered) {
    return ToNativeStatus(entered.error());
  }
  const auto output = entry(execution, closure);
  const auto status = DecodeNativeNullaryStatus(output);
  if (status == ToNativeStatus(ExecutionStatus::Returned)) {
    *result = DecodeNativeNullaryValue(output);
  }
  return status;
}

}  // namespace vela::runtime
