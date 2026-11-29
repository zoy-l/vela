#pragma once

#include <bit>
#include <cstdint>
#include <utility>

#include "runtime/heap/heap.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime::reactive_internal {

enum class DependencyField : std::uint8_t {
  Owner,
  Declaration,
  Identity,
  Version,
  Kind,
  Seen,
  Successful,
  ActiveEdge,
  Next,
  Count,
};

template <class Field>
Value Read(const HeapObject& object, Field field) noexcept {
  return Heap::LoadField(object, static_cast<std::uint32_t>(field));
}

template <class Field>
void Store(Heap& heap, HeapObject& object, Field field, Value value) noexcept {
  std::ignore = heap.SetField(object, static_cast<std::uint32_t>(field), value);
}

inline Value EncodeCounter(std::uint64_t value) noexcept {
  return Value::Integer(std::bit_cast<std::int64_t>(value));
}

inline std::uint64_t DecodeCounter(Value value) noexcept {
  return std::bit_cast<std::uint64_t>(value.AsInteger());
}

template <class T>
Value EncodePointer(T* pointer) noexcept {
  return pointer == nullptr ? Value::Null()
                            : EncodeCounter(std::bit_cast<std::uintptr_t>(pointer));
}

template <class T>
T* DecodePointer(Value value) noexcept {
  return value.IsNull() ? nullptr
                        : std::bit_cast<T*>(static_cast<std::uintptr_t>(DecodeCounter(value)));
}

}  // namespace vela::runtime::reactive_internal
