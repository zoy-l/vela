#pragma once

#include <bit>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "base/reactivity.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime::reactive_internal {

template <class Field>
Value Read(const HeapObject& object, Field field) noexcept {
  if constexpr (std::is_same_v<Field, ComputedStorageField>) {
    // 私有单元由无声明身份的固定布局创建，热重载不会迁移其字段。
    constexpr auto kCount = static_cast<std::uint32_t>(Field::Count);
    return FieldStorage::Load(InlineObjectFieldStorage(object), kCount,
                              static_cast<std::uint32_t>(field));
  } else {
    return Heap::LoadField(object, static_cast<std::uint32_t>(field));
  }
}

template <class Field>
void Store(Heap& heap, HeapObject& object, Field field, Value value) noexcept {
  if constexpr (std::is_same_v<Field, ComputedStorageField>) {
    // 私有固定布局已由分配边界保证槽位有效；只保留真正的引用写屏障。
    constexpr auto kCount = static_cast<std::uint32_t>(Field::Count);
    FieldStorage::Store(InlineObjectFieldStorage(object), kCount, static_cast<std::uint32_t>(field),
                        value);
    if (value.IsReference()) {
      heap.WriteBarrier(object, value);
    }
  } else {
    std::ignore = heap.SetField(object, static_cast<std::uint32_t>(field), value);
  }
}

inline Value EncodeCounter(std::uint64_t value) noexcept {
  return Value::Integer(std::bit_cast<std::int64_t>(value));
}

inline std::uint64_t DecodeCounter(Value value) noexcept {
  return std::bit_cast<std::uint64_t>(value.AsInteger());
}

template <class T>
Value EncodePointer(T* pointer) noexcept {
  return pointer == nullptr ? Value::Null() : EncodeCounter(std::bit_cast<std::uintptr_t>(pointer));
}

template <class T>
T* DecodePointer(Value value) noexcept {
  return value.IsNull() ? nullptr
                        : std::bit_cast<T*>(static_cast<std::uintptr_t>(DecodeCounter(value)));
}

// 首次读取或绑定准备时登记；GC 在拥有者退休前才释放该稳定源记录。
inline ReactiveSourceRecord& ComputationSource(const HeapObject& computation) noexcept {
  return *DecodePointer<ReactiveSourceRecord>(
      Read(computation, ComputedStorageField::SourceRecord));
}

}  // namespace vela::runtime::reactive_internal
