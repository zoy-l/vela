#pragma once

#include <cstddef>
#include <cstdint>

#include "runtime/value/object.h"

namespace vela::runtime::reactive_internal {

struct ListBatch;
struct ListConsumer;

// backing 不向脚本、反射或宿主公开。版本只由列表的受控写入口生产。
struct ListStorage final {
  HeapObject* backing = nullptr;
  std::uint64_t version = 0;
  std::uint64_t structure = 0;
  std::size_t readers = 0;
  std::size_t consumers = 0;
  ListBatch* current = nullptr;
  ListBatch* first = nullptr;
  ListBatch* last = nullptr;
  ListConsumer* subscriptions = nullptr;
};

inline ListStorage& List(HeapObject& object) noexcept {
  return *StorageAfter<ListStorage>(object);
}

inline const ListStorage& List(const HeapObject& object) noexcept {
  return *StorageAfter<ListStorage>(object);
}

}  // namespace vela::runtime::reactive_internal
