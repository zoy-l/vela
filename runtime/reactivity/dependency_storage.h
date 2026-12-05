#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Heap;
struct ReactiveSourceRecord;
struct ReactiveDependencyBlock;

enum class ReactiveDependencyKind : std::uint8_t { Signal, Computed, List };

// 活跃记录的地址在所属计算的读集里保持稳定。反向订阅、游标和索引均只借用地址。
struct ReactiveDependency final {
  static constexpr auto kUnlinked = std::numeric_limits<std::size_t>::max();
  ReactiveSourceRecord* source = nullptr;
  ReactiveDependency* next = nullptr;
  ReactiveDependency* previous = nullptr;
  ReactiveDependency* pending_next = nullptr;
  ReactiveDependencyBlock* block = nullptr;
  std::uint64_t version = 0;
  std::uint64_t seen = 0;
  std::uint64_t activation = 0;
  std::size_t source_slot = kUnlinked;
  ReactiveDependencyKind kind = ReactiveDependencyKind::Signal;
  bool successful = false;

  [[nodiscard]] bool IsLinked() const noexcept { return source_slot != kUnlinked; }
};

// 计算单元和各块沿 next 拥有 GC 边。空块退出链表，每次扫描至多访问一块记录。
struct ReactiveDependencyBlock final {
  ReactiveDependencyBlock(HeapObject& header, std::uint32_t record_capacity) noexcept
      : object(&header), capacity(record_capacity) {}

  HeapObject* object;
  std::uint32_t capacity;
  std::uint32_t used = 0;
  std::uint32_t live = 0;
  ReactiveDependency* free = nullptr;
  ReactiveDependencyBlock* next = nullptr;
  ReactiveDependencyBlock** previous = nullptr;
  ReactiveDependencyBlock* next_available = nullptr;
  ReactiveDependencyBlock** previous_available = nullptr;

  [[nodiscard]] std::span<const ReactiveDependency> records() const noexcept {
    return {StorageAfter<ReactiveDependency>(*this), used};
  }
};

namespace reactive_internal {

struct DependencyArena final {
  ReactiveDependency first;
  ReactiveDependencyBlock* blocks = nullptr;
  ReactiveDependencyBlock* available = nullptr;
};

[[nodiscard]] std::size_t ComputationStorageSize() noexcept;
[[nodiscard]] DependencyArena& ComputationDependencies(HeapObject& cell) noexcept;
[[nodiscard]] const DependencyArena& ComputationDependencies(const HeapObject& cell) noexcept;
[[nodiscard]] ReactiveDependency* ReserveDependency(Heap& heap, HeapObject& cell) noexcept;
void ReleaseDependency(Heap& heap, HeapObject& cell, ReactiveDependency& record) noexcept;

inline bool IsSuccessfulDependency(Value successful_epoch, const ReactiveDependency& record) {
  return !successful_epoch.IsNull() &&
         (record.successful ||
          record.seen == std::bit_cast<std::uint64_t>(successful_epoch.AsInteger()));
}

}  // namespace reactive_internal
}  // namespace vela::runtime
