#include "runtime/value/value_buffer.h"

#include <cstddef>
#include <limits>
#include <memory>
#include <new>

#include "runtime/value/value.h"

namespace vela::runtime {

ValueBuffer::ValueBuffer(std::size_t count) noexcept : count_(count) {
  if (count <= kInlineCapacity) {
    data_ = inline_.data();
    return;
  }
  if (count > std::numeric_limits<std::size_t>::max() / sizeof(Value)) {
    return;
  }
  data_ = static_cast<Value*>(::operator new(count * sizeof(Value), std::nothrow));
  if (data_ != nullptr) {
    std::uninitialized_value_construct_n(data_, count);
  }
}

ValueBuffer::~ValueBuffer() {
  if (count_ > kInlineCapacity && data_ != nullptr) {
    std::destroy_n(data_, count_);
    ::operator delete(data_);
  }
}

}  // namespace vela::runtime
