#include "runtime/heap/heap.h"

#include <cstdint>
#include <memory>
#include <optional>

#include "base/declaration.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

HeapObject* Heap::AllocateReactiveDependency(HeapObject& owner,
                                             ReactiveSourceRecord& source,
                                             std::uint64_t version,
                                             std::uint64_t epoch,
                                             ReactiveDependencyKind kind) noexcept {
  const auto retained = Value::Object(&owner);
  const RootRange root(*this, &retained, 1, std::nullopt);
  return AllocateObject(
      ObjectKind::ReactiveDependency,
      sizeof(HeapObject) + sizeof(reactive_internal::DependencyStorage), [&](HeapObject& object) {
        std::construct_at(StorageAfter<reactive_internal::DependencyStorage>(object),
                          reactive_internal::DependencyStorage{
                              .owner = &owner,
                              .version = version,
                          });
        reactive_internal::DependencyStorage::Initialize(object, source, epoch, kind);
      });
}

}  // namespace vela::runtime
