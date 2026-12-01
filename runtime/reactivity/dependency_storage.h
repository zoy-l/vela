#pragma once

#include <array>
#include <bit>
#include <cstdint>

#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
struct ReactiveEdge;
}

namespace vela::runtime::reactive_internal {

// 身份索引保活记录及 owner；其余链只借用非移动地址。GC 清扫前由弱图解除
// 所有不可达消费者的反向边，不能让它们借用已经释放的前向记录。
struct DependencyStorage final {
  DependencyStorage(HeapObject& source_owner, std::uint64_t observed_version) noexcept
      : owner(&source_owner), version(observed_version) {}

  HeapObject* owner;
  std::uint64_t version;
  HeapObject* next = nullptr;
  HeapObject* previous = nullptr;
  HeapObject* pending_next = nullptr;
  ReactiveEdge* active_edge = nullptr;

  // 此 kind 不含实例字段或数组长度；对象头元数据保存借用的源记录、收集世代和标记。
  static void Initialize(HeapObject& record,
                         ReactiveSourceRecord& source,
                         std::uint64_t seen,
                         ReactiveDependencyKind kind) noexcept {
    record.SetNativePayload(&source);
    SetSeen(record, seen);
    record.inline_field_offset = static_cast<std::uint8_t>(kind);
  }
  [[nodiscard]] static ReactiveSourceRecord& Source(const HeapObject& record) noexcept {
    return *static_cast<ReactiveSourceRecord*>(record.native_payload());
  }
  [[nodiscard]] static std::uint64_t Seen(const HeapObject& record) noexcept {
    return std::bit_cast<std::uint64_t>(std::array{record.length, record.auxiliary_length});
  }
  static void SetSeen(HeapObject& record, std::uint64_t seen) noexcept {
    const auto words = std::bit_cast<std::array<std::uint32_t, 2>>(seen);
    record.length = words[0];
    record.auxiliary_length = words[1];
  }
  [[nodiscard]] static ReactiveDependencyKind Kind(const HeapObject& record) noexcept {
    return static_cast<ReactiveDependencyKind>(record.inline_field_offset & kKindMask);
  }
  [[nodiscard]] static bool IsSuccessful(const HeapObject& record) noexcept {
    return (record.inline_field_offset & kSuccessful) != 0;
  }
  // 新成功读集会删除其余旧记录；一旦属于成功集，该标记在记录存活期间始终有效。
  static void MarkSuccessful(HeapObject& record) noexcept {
    record.inline_field_offset =
        static_cast<std::uint8_t>(record.inline_field_offset | kSuccessful);
  }

 private:
  static constexpr std::uint8_t kSuccessful = 1U << 7U;
  static constexpr std::uint8_t kKindMask = kSuccessful - 1U;
  static_assert(static_cast<std::uint8_t>(ReactiveDependencyKind::List) < kSuccessful);
};

inline DependencyStorage& Dependency(HeapObject& object) noexcept {
  return *StorageAfter<DependencyStorage>(object);
}

inline const DependencyStorage& Dependency(const HeapObject& object) noexcept {
  return *StorageAfter<DependencyStorage>(object);
}

inline bool IsSuccessfulDependency(Value successful_epoch, const HeapObject& record) noexcept {
  if (successful_epoch.IsNull()) {
    return false;
  }
  const auto epoch = std::bit_cast<std::uint64_t>(successful_epoch.AsInteger());
  return DependencyStorage::IsSuccessful(record) || DependencyStorage::Seen(record) == epoch;
}

}  // namespace vela::runtime::reactive_internal
