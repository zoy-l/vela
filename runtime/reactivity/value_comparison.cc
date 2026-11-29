#include "runtime/reactivity/value_comparison.h"

#include <bit>
#include <cmath>
#include <cstdint>
#include <utility>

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

bool IsSameReactiveValue(Value left, Value right) noexcept {
  const auto kind = left.kind();
  if (kind != right.kind()) {
    return false;
  }
  switch (kind) {
    case ValueKind::Null:
      return true;
    case ValueKind::Boolean:
      return left.AsBoolean() == right.AsBoolean();
    case ValueKind::Integer:
      return left.AsInteger() == right.AsInteger();
    case ValueKind::Double: {
      const auto first = left.AsDouble();
      const auto second = right.AsDouble();
      return (std::isnan(first) && std::isnan(second)) ||
             std::bit_cast<std::uint64_t>(first) == std::bit_cast<std::uint64_t>(second);
    }
    case ValueKind::String:
      return IsEqualString(*left.AsString(), *right.AsString());
    case ValueKind::Object:
      return IsSameReactiveObject(*left.AsObject(), *right.AsObject());
  }
  std::unreachable();
}

}  // namespace vela::runtime
