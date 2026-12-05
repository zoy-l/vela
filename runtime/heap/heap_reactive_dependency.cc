#include "runtime/reactivity/dependency_storage.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

#include "base/inline_layout.h"
#include "base/reactivity.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/native/native_memory_layout.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

ReactiveDependencyBlock* Heap::AllocateReactiveDependencyBlock(std::uint32_t capacity) noexcept {
  const auto size = sizeof(HeapObject) + sizeof(ReactiveDependencyBlock) +
                    (sizeof(ReactiveDependency) * capacity);
  auto* object = AllocateObject(ObjectKind::ReactiveDependencyBlock, size, [&](HeapObject& header) {
    std::construct_at(StorageAfter<ReactiveDependencyBlock>(header), header, capacity);
  });
  return object == nullptr ? nullptr : StorageAfter<ReactiveDependencyBlock>(*object);
}

void Heap::TraceReactiveComputation(const HeapObject& object) noexcept {
  const auto& arena = reactive_internal::ComputationDependencies(object);
  if (arena.first.source != nullptr) {
    MarkObject(*arena.first.source->owner);
  }
  if (arena.blocks != nullptr) {
    MarkObject(*arena.blocks->object);
  }
}

void Heap::TraceReactiveDependencyBlock(const HeapObject& object) noexcept {
  const auto& block = *StorageAfter<ReactiveDependencyBlock>(object);
  for (const auto& dependency : block.records()) {
    if (dependency.source != nullptr) {
      MarkObject(*dependency.source->owner);
    }
  }
  if (block.next != nullptr) {
    MarkObject(*block.next->object);
  }
}

namespace reactive_internal {
namespace {

constexpr auto kArenaOffset = AlignInline(
    NativeMemoryLayout::kInlineObjectFields + FieldStorage::Size(kComputedStorageFieldCount),
    alignof(DependencyArena));
constexpr std::uint32_t kFirstBlockRecords = 3;
constexpr std::uint32_t kBlockRecords = 32;

template <class Cell>
auto& Arena(Cell& cell) noexcept {
  using Storage = std::conditional_t<std::is_const_v<Cell>, const DependencyArena, DependencyArena>;
  const auto bytes = std::span(StorageAfter<std::byte>(cell), kArenaOffset - sizeof(HeapObject));
  using Pointer = std::conditional_t<std::is_const_v<Cell>, const void*, void*>;
  return *static_cast<Storage*>(static_cast<Pointer>(bytes.last(0).data()));
}

ReactiveDependencyBlock* AddDependencyBlock(Heap& heap,
                                            HeapObject& cell,
                                            DependencyArena& arena) noexcept {
  auto* block = heap.AllocateReactiveDependencyBlock(arena.blocks == nullptr ? kFirstBlockRecords
                                                                             : kBlockRecords);
  if (block == nullptr) {
    return nullptr;
  }
  const auto* previous = arena.blocks;
  internal::PrependIntrusive(*block, arena.blocks, &ReactiveDependencyBlock::next,
                             &ReactiveDependencyBlock::previous);
  internal::PrependIntrusive(*block, arena.available, &ReactiveDependencyBlock::next_available,
                             &ReactiveDependencyBlock::previous_available);
  if (previous != nullptr) {
    heap.WriteBarrier(*block->object, Value::Object(previous->object));
  }
  heap.WriteBarrier(cell, Value::Object(block->object));
  return block;
}

}  // namespace

std::size_t ComputationStorageSize() noexcept {
  return kArenaOffset + sizeof(DependencyArena);
}

DependencyArena& ComputationDependencies(HeapObject& cell) noexcept {
  return Arena(cell);
}

const DependencyArena& ComputationDependencies(const HeapObject& cell) noexcept {
  return Arena(cell);
}

ReactiveDependency* ReserveDependency(Heap& heap, HeapObject& cell) noexcept {
  auto& arena = ComputationDependencies(cell);
  if (arena.first.source == nullptr) {
    return &arena.first;
  }
  auto* block = arena.available;
  if (block == nullptr) {
    block = AddDependencyBlock(heap, cell, arena);
    if (block == nullptr) {
      return nullptr;
    }
  }
  auto* record = block->free;
  if (record != nullptr) {
    block->free = record->next;
  } else {
    const auto slots = std::span(StorageAfter<ReactiveDependency>(*block), block->capacity);
    record = std::construct_at(&slots[block->used++]);
    record->block = block;
  }
  if (++block->live == block->capacity) {
    internal::UnlinkIntrusive(*block, &ReactiveDependencyBlock::next_available,
                              &ReactiveDependencyBlock::previous_available);
  }
  return record;
}

void ReleaseDependency(Heap& heap, HeapObject& cell, ReactiveDependency& record) noexcept {
  record.source = nullptr;
  auto* block = record.block;
  if (block == nullptr) {
    return;
  }
  record.next = std::exchange(block->free, &record);
  const auto previous_live = block->live--;
  if (block->live == 0) {
    auto* next = block->next;
    internal::UnlinkIntrusive(*block, &ReactiveDependencyBlock::next,
                              &ReactiveDependencyBlock::previous);
    internal::UnlinkIntrusive(*block, &ReactiveDependencyBlock::next_available,
                              &ReactiveDependencyBlock::previous_available);
    if (next != nullptr) {
      // 被移走的块可能尚在灰链中。断开它的后继前后通过单元的屏障保留后继。
      heap.WriteBarrier(cell, Value::Object(next->object));
    }
  } else if (previous_live == block->capacity) {
    auto& arena = ComputationDependencies(cell);
    internal::PrependIntrusive(*block, arena.available, &ReactiveDependencyBlock::next_available,
                               &ReactiveDependencyBlock::previous_available);
  }
}

}  // namespace reactive_internal
}  // namespace vela::runtime
