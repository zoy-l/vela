#pragma once

#include <bit>
#include <cstdint>
#include <span>
#include <type_traits>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
struct ReactiveObserver;
}  // namespace vela::runtime

namespace vela::runtime::reactive_internal {

template <class Field>
Value Read(const HeapObject& object, Field field) noexcept {
  if constexpr (std::is_same_v<Field, ComputedStorageField>) {
    // 私有单元始终是无声明身份、非 callable 的固定布局；不读取通用实例的动态字段偏移。
    constexpr auto kCount = static_cast<std::uint32_t>(Field::Count);
    const auto header = std::as_bytes(std::span(&object, 1));
    const auto storage = std::span(header.subspan(NativeMemoryLayout::kInlineObjectFields).data(),
                                   FieldStorage::Size(kCount));
    if (IsComputedPayloadField(field)) {
      return Value::Integer(std::bit_cast<std::int64_t>(
          FieldStorage::LoadPayload(storage, static_cast<std::uint32_t>(field))));
    }
    return FieldStorage::Load(storage, kCount, static_cast<std::uint32_t>(field));
  } else {
    return Heap::LoadField(object, static_cast<std::uint32_t>(field));
  }
}

template <class Field>
void Store(Heap& heap, HeapObject& object, Field field, Value value) noexcept {
  if constexpr (std::is_same_v<Field, ComputedStorageField>) {
    // 私有固定布局已由分配边界保证槽位有效；只保留真正的引用写屏障。
    constexpr auto kCount = static_cast<std::uint32_t>(Field::Count);
    const auto header = std::as_writable_bytes(std::span(&object, 1));
    const auto storage = std::span(header.subspan(NativeMemoryLayout::kInlineObjectFields).data(),
                                   FieldStorage::Size(kCount));
    if (IsComputedPayloadField(field)) {
      // 借用地址与计数器不含托管引用；其值不依赖独立标签区。
      FieldStorage::StorePayload(storage, static_cast<std::uint32_t>(field),
                                 std::bit_cast<std::uint64_t>(value.AsInteger()));
      return;
    }
    FieldStorage::Store(storage, kCount, static_cast<std::uint32_t>(field), value);
    if (value.IsReference()) {
      heap.WriteBarrier(object, value);
    }
  } else {
    heap.StoreField(object, static_cast<std::uint32_t>(field), value);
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
  // EncodePointer 的空值和新分配单元的 Null 均为零载荷；借用地址无需读取 Value 标签。
  return std::bit_cast<T*>(static_cast<std::uintptr_t>(DecodeCounter(value)));
}

enum class DependencyEpochTracking : std::uint8_t { Deferred, Precise };

struct DependencyCursor final {
  ReactiveDependency* record;
  DependencyEpochTracking tracking;
};

inline constexpr auto kDependencyEpochTrackingMask =
    static_cast<std::uintptr_t>(DependencyEpochTracking::Precise);
static_assert(alignof(ReactiveDependency) > kDependencyEpochTrackingMask);

inline ReactiveDependency* DependencyHead(const HeapObject& cell) noexcept {
  return DecodePointer<ReactiveDependency>(Read(cell, ComputedStorageField::DependencyHead));
}

inline ReactiveObserver* ComputationObserver(const HeapObject& cell) noexcept {
  return DecodePointer<ReactiveObserver>(Read(cell, ComputedStorageField::Observer));
}

// 仅活跃单元可查询段头，休眠单元在同一槽保存校验世代。
inline ReactiveObserver* ValidationSegmentHead(const HeapObject& active_cell) noexcept {
  return DecodePointer<ReactiveObserver>(Read(active_cell, ComputedStorageField::ValidationData));
}

inline DependencyCursor ReadDependencyCursor(const HeapObject& cell) noexcept {
  const auto bits = static_cast<std::uintptr_t>(
      DecodeCounter(Read(cell, ComputedStorageField::DependencyCursor)));
  return {
      .record = std::bit_cast<ReactiveDependency*>(bits & ~kDependencyEpochTrackingMask),
      .tracking = static_cast<DependencyEpochTracking>(bits & kDependencyEpochTrackingMask),
  };
}

inline void StoreDependencyCursor(Heap& heap, HeapObject& cell, DependencyCursor cursor) noexcept {
  // 游标只借用对齐地址；低位表示本轮是否已物化精确读集世代，不增加 GC 边。
  const auto bits =
      std::bit_cast<std::uintptr_t>(cursor.record) | static_cast<std::uintptr_t>(cursor.tracking);
  Store(heap, cell, ComputedStorageField::DependencyCursor,
        bits == 0 ? Value::Null() : EncodeCounter(bits));
}

inline ComputedState ReadComputedState(const HeapObject& cell) noexcept {
  return ComputedState(DecodeCounter(Read(cell, ComputedStorageField::State)));
}

inline void StoreComputedState(Heap& heap, HeapObject& cell, ComputedState state) noexcept {
  Store(heap, cell, ComputedStorageField::State, EncodeCounter(state.bits()));
}

inline void SetComputedFlag(Heap& heap, HeapObject& cell, ComputedState::Flag flag) noexcept {
  auto state = ReadComputedState(cell);
  state.SetFlag(flag);
  StoreComputedState(heap, cell, state);
}

inline void ClearComputedFlag(Heap& heap, HeapObject& cell, ComputedState::Flag flag) noexcept {
  auto state = ReadComputedState(cell);
  state.ClearFlag(flag);
  StoreComputedState(heap, cell, state);
}

inline void CacheComputedStatus(Heap& heap, HeapObject& cell, ExecutionStatus status) noexcept {
  auto state = ReadComputedState(cell);
  state.Cache(status);
  StoreComputedState(heap, cell, state);
}

inline void ClearComputedCache(Heap& heap, HeapObject& cell) noexcept {
  auto state = ReadComputedState(cell);
  state.ClearCache();
  StoreComputedState(heap, cell, state);
}

// 首次读取或绑定准备时登记；GC 在拥有者退休前才释放该稳定源记录。
inline ReactiveSourceRecord& ComputationSource(const HeapObject& computation) noexcept {
  return *DecodePointer<ReactiveSourceRecord>(
      Read(computation, ComputedStorageField::SourceRecord));
}

}  // namespace vela::runtime::reactive_internal
