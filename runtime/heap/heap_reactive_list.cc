#include "runtime/heap/heap.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

#include "runtime/reactivity/list_storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

std::expected<void, ArrayAccessError> Heap::InitializeReactiveListElement(HeapObject& list,
                                                                          std::uint32_t index,
                                                                          Value value) noexcept {
  return SetElement(*reactive_internal::List(list).backing, index, value);
}

HeapObject* Heap::AllocateReactiveList(const ArrayLayout& layout, std::size_t length) noexcept {
  auto* backing = AllocateArray(layout, length);
  if (backing == nullptr) {
    return nullptr;
  }
  const auto retained = Value::Object(backing);
  const RootRange root(*this, &retained, 1, std::nullopt);
  return AllocateObject(
      ObjectKind::ReactiveList, sizeof(HeapObject) + sizeof(reactive_internal::ListStorage),
      [&](HeapObject& object) {
        object.SetTypeMetadata(&layout);
        std::construct_at(StorageAfter<reactive_internal::ListStorage>(object))->backing = backing;
      });
}

}  // namespace vela::runtime
