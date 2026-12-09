#include "runtime/heap/host_index.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <span>

#include <absl/hash/hash.h>

#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kInitialCapacity = 16;
constexpr std::size_t kLoadFactorDivisor = 2;
static_assert(alignof(HeapObject) > 1);

std::uint32_t Hash(const NominalType* type, const void* pointer) noexcept {
  return static_cast<std::uint32_t>(absl::HashOf(type, pointer));
}

}  // namespace

HostIndex::~HostIndex() {
  CancelCompaction();
  heap_->ReleaseExternalStorage(entries_, capacity_ * sizeof(Entry));
}

HostIndex::Entry* HostIndex::FindEntry(const NominalType& type, const void* pointer) noexcept {
  if (capacity_ == 0) {
    return nullptr;
  }
  const auto entries = std::span(entries_, capacity_);
  const auto hash = Hash(&type, pointer);
  auto index = static_cast<std::size_t>(hash) & (capacity_ - 1);
  while (true) {
    auto& entry = entries[index];
    const auto state = entry.state();
    if (state == State::Empty) {
      return nullptr;
    }
    // Live 条目借用尚未释放的包装；类型和 native pointer 只有对象自身这一份真值。
    if (state == State::Live) {
      const auto* object = entry.object();
      if (object->length == hash && &Heap::ClassOf(*object)->nominal_type() == &type &&
          HostObjectPointer(*object) == pointer) {
        return &entry;
      }
    }
    index = (index + 1) & (capacity_ - 1);
  }
}

HeapObject* HostIndex::Find(const NominalType& type, const void* pointer) noexcept {
  const auto* entry = FindEntry(type, pointer);
  return entry != nullptr ? entry->object() : nullptr;
}

HostIndex::State HostIndex::InsertEntry(Entry* entries,
                                        std::size_t capacity,
                                        Entry value) noexcept {
  const auto slots = std::span(entries, capacity);
  auto index = static_cast<std::size_t>(value.object()->length) & (capacity - 1);
  while (slots[index].state() == State::Live) {
    index = (index + 1) & (capacity - 1);
  }
  const auto previous = slots[index].state();
  slots[index] = value;
  return previous;
}

std::expected<void, ExecutionStatus> HostIndex::PrepareInsert() noexcept {
  if (compact_entries_ != nullptr) {
    CancelCompaction();
  }
  if (capacity_ != 0 && size_ + removed_ + 1 <= capacity_ / kLoadFactorDivisor) {
    return {};
  }
  auto capacity = capacity_ == 0 ? kInitialCapacity : capacity_;
  if (size_ + 1 > capacity / kLoadFactorDivisor) {
    if (capacity > std::numeric_limits<std::size_t>::max() / kLoadFactorDivisor) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    capacity *= kLoadFactorDivisor;
  }
  if (capacity > std::numeric_limits<std::size_t>::max() / sizeof(Entry)) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  return Rehash(capacity);
}

std::expected<void, ExecutionStatus> HostIndex::Rehash(std::size_t capacity) noexcept {
  const auto bytes = capacity * sizeof(Entry);
  heap_->MaybeCollect(bytes);
  if (compact_entries_ != nullptr) {
    CancelCompaction();
  }
  auto* prepared = static_cast<Entry*>(heap_->AllocateExternal(bytes));
  if (prepared == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::uninitialized_value_construct_n(prepared, capacity);
  // 分配边界可能已经回收并移除了旧条目；只迁移分配返回后仍存活的记录。
  for (const auto& entry : std::span(entries_, capacity_)) {
    if (entry.state() == State::Live) {
      InsertEntry(prepared, capacity, entry);
    }
  }
  heap_->ReleaseExternalStorage(entries_, capacity_ * sizeof(Entry));
  entries_ = prepared;
  capacity_ = capacity;
  removed_ = 0;
  return {};
}

void HostIndex::Insert(HeapObject& object) noexcept {
  compaction_cancelled_ = true;
  // Host 的 length 不含脚本字段；缓存不可变键的哈希，缩表和删除都复用。
  object.length = Hash(&Heap::ClassOf(object)->nominal_type(), HostObjectPointer(object));
  const auto previous =
      InsertEntry(entries_, capacity_, {.bits = std::bit_cast<std::uintptr_t>(&object)});
  if (previous == State::Removed) {
    --removed_;
  }
  ++size_;
}

void HostIndex::Erase(HeapObject& object) noexcept {
  if (compact_entries_ != nullptr) {
    CancelCompaction();
  }
  const auto entries = std::span(entries_, capacity_);
  auto index = static_cast<std::size_t>(object.length) & (capacity_ - 1);
  // 已发布的包装必定持有此索引项；只比较对象身份，不再次解引用碰撞对象的键。
  const auto bits = std::bit_cast<std::uintptr_t>(&object);
  while (entries[index].bits != bits) {
    index = (index + 1) & (capacity_ - 1);
  }
  auto& entry = entries[index];
  entry.bits = Entry::kRemoved;
  --size_;
  ++removed_;
  ReleaseEmpty();
}

void HostIndex::ReleaseEmpty() noexcept {
  if (size_ == 0) {
    heap_->ReleaseExternalStorage(entries_, capacity_ * sizeof(Entry));
    entries_ = nullptr;
    capacity_ = 0;
    removed_ = 0;
  }
}

void HostIndex::CancelCompaction() noexcept {
  compaction_cancelled_ = true;
  heap_->ReleaseExternalStorage(compact_entries_, compact_capacity_ * sizeof(Entry));
  compact_entries_ = nullptr;
  compact_capacity_ = 0;
  compact_index_ = 0;
  compact_phase_ = CompactPhase::Initialize;
}

HostIndex::Compaction HostIndex::CompactStep() noexcept {
  constexpr std::size_t kSlotsPerStep = 128;
  if (compaction_cancelled_) {
    return Compaction::Complete;
  }
  if (compact_entries_ == nullptr) {
    auto capacity = kInitialCapacity;
    while (size_ > capacity / kLoadFactorDivisor) {
      capacity *= kLoadFactorDivisor;
    }
    if (capacity >= capacity_) {
      return Compaction::Complete;
    }
    // 当前正在清扫，直接使用已核算的块分配，不能从 GC 内再次触发分配回收。
    compact_entries_ = static_cast<Entry*>(heap_->AllocateExternal(capacity * sizeof(Entry)));
    if (compact_entries_ == nullptr) {
      compaction_cancelled_ = true;
      return Compaction::Complete;
    }
    compact_capacity_ = capacity;
    return Compaction::Pending;
  }
  if (compact_phase_ == CompactPhase::Initialize) {
    const auto count = std::min(kSlotsPerStep, compact_capacity_ - compact_index_);
    std::uninitialized_value_construct_n(
        std::span(compact_entries_, compact_capacity_).subspan(compact_index_, count).data(),
        count);
    compact_index_ += count;
    if (compact_index_ == compact_capacity_) {
      compact_phase_ = CompactPhase::Copy;
      compact_index_ = 0;
    }
    return Compaction::Pending;
  }
  const auto end = compact_index_ + std::min(kSlotsPerStep, capacity_ - compact_index_);
  const auto entries = std::span(entries_, capacity_);
  for (; compact_index_ < end; ++compact_index_) {
    const auto entry = entries[compact_index_];
    if (entry.state() == State::Live) {
      InsertEntry(compact_entries_, compact_capacity_, entry);
    }
  }
  if (compact_index_ != capacity_) {
    return Compaction::Pending;
  }
  heap_->ReleaseExternalStorage(entries_, capacity_ * sizeof(Entry));
  entries_ = compact_entries_;
  capacity_ = compact_capacity_;
  compact_entries_ = nullptr;
  compact_capacity_ = 0;
  compact_index_ = 0;
  compact_phase_ = CompactPhase::Initialize;
  removed_ = 0;
  return Compaction::Complete;
}

}  // namespace vela::runtime
