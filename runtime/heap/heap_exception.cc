#include "runtime/exceptions/exception.h"

#include <memory>
#include <optional>

#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

static_assert(sizeof(HeapObject) % alignof(ExceptionData) == 0);

HeapObject* Heap::AllocateException(HeapObject& payload, ExecutionStatus status) noexcept {
  const auto rooted_payload = Value::Object(&payload);
  RootRange roots(*this, &rooted_payload, 1, std::nullopt);
  return AllocateObject(ObjectKind::Exception, sizeof(HeapObject) + sizeof(ExceptionData),
                        [&payload, status](HeapObject& object) {
                          auto* exception = std::construct_at(StorageAfter<ExceptionData>(object));
                          exception->payload = &payload;
                          exception->status = status;
                        });
}

}  // namespace vela::runtime
