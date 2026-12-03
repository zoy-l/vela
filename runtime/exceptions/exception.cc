#include "runtime/exceptions/exception.h"

#include "runtime/value/object.h"

namespace vela::runtime {

ExceptionData& ExceptionData::From(HeapObject& object) noexcept {
  return *StorageAfter<ExceptionData>(object);
}

}  // namespace vela::runtime
