#include "runtime/reactivity/value_comparison.h"

#include <cstdint>

#include "runtime/heap/heap.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

bool IsSameReactiveObject(const HeapObject& left, const HeapObject& right) noexcept {
  const auto* layout = Heap::ClassOf(left);
  if (layout == nullptr || (!layout->IsStruct() && !layout->IsEnum())) {
    return &left == &right;
  }
  const auto* other = Heap::ClassOf(right);
  if (other == nullptr || &layout->nominal_type() != &other->nominal_type()) {
    return false;
  }
  if (layout->IsEnum()) {
    return EnumOrdinal(left) == EnumOrdinal(right);
  }
  for (std::uint32_t index = 0; index < layout->field_count(); ++index) {
    if (!IsSameReactiveValue(Heap::LoadField(left, index), Heap::LoadField(right, index))) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool IsSameReactiveReference(Value left, Value right) noexcept {
  return left.IsString() ? IsEqualString(*left.AsString(), *right.AsString())
                         : IsSameReactiveObject(*left.AsObject(), *right.AsObject());
}

}  // namespace vela::runtime
