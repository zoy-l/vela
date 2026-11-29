#include "runtime/reactivity/sources.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include <absl/hash/hash.h>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/reactivity/graph.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kInitialOwnerCapacity = 16;
constexpr std::size_t kInitialFieldCapacity = 4;
constexpr std::size_t kGrowthFactor = 2;

std::size_t Bucket(const HeapObject& owner, std::size_t capacity) noexcept {
  return absl::HashOf(&owner) & (capacity - 1);
}

}  // namespace

ReactiveSources::~ReactiveSources() {
  for (const auto& entry : std::span(entries_, capacity_)) {
    if (entry.state == State::Live) {
      ReleaseOwner(*entry.owner);
    }
  }
  heap_->FreeNative(entries_);
}

ReactiveSources::Entry* ReactiveSources::FindEntry(const HeapObject& owner) const noexcept {
  if (capacity_ == 0) {
    return nullptr;
  }
  const auto entries = std::span(entries_, capacity_);
  auto index = Bucket(owner, capacity_);
  while (true) {
    auto& entry = entries[index];
    if (entry.state == State::Empty) {
      return nullptr;
    }
    if (entry.state == State::Live && entry.owner->object == &owner) {
      return &entry;
    }
    index = (index + 1) & (capacity_ - 1);
  }
}

ReactiveSources::State ReactiveSources::InsertEntry(Entry* entries,
                                                    std::size_t capacity,
                                                    Owner& owner) noexcept {
  const auto slots = std::span(entries, capacity);
  auto index = Bucket(*owner.object, capacity);
  while (slots[index].state == State::Live) {
    index = (index + 1) & (capacity - 1);
  }
  const auto previous = slots[index].state;
  slots[index] = {.owner = &owner, .state = State::Live};
  return previous;
}

std::expected<void, ExecutionStatus> ReactiveSources::PrepareInsert() noexcept {
  if (capacity_ != 0 && size_ + removed_ + 1 <= capacity_ / kGrowthFactor) {
    return {};
  }
  auto capacity = capacity_ == 0 ? kInitialOwnerCapacity : capacity_;
  if (size_ + 1 > capacity / kGrowthFactor) {
    if (capacity > std::numeric_limits<std::size_t>::max() / kGrowthFactor) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    capacity *= kGrowthFactor;
  }
  if (capacity > std::numeric_limits<std::size_t>::max() / sizeof(Entry)) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* prepared = static_cast<Entry*>(heap_->AllocateNative(capacity * sizeof(Entry)));
  if (prepared == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::uninitialized_value_construct_n(prepared, capacity);
  // 分配可能触发回收；只迁移返回后仍存在的弱记录。
  for (const auto& entry : std::span(entries_, capacity_)) {
    if (entry.state == State::Live) {
      std::ignore = InsertEntry(prepared, capacity, *entry.owner);
    }
  }
  heap_->FreeNative(entries_);
  entries_ = prepared;
  capacity_ = capacity;
  removed_ = 0;
  return {};
}

std::expected<void, ExecutionStatus> ReactiveSources::GrowFields(Owner& owner) noexcept {
  if (owner.capacity > std::numeric_limits<std::size_t>::max() / kGrowthFactor) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto capacity =
      owner.capacity == 0 ? kInitialFieldCapacity : owner.capacity * kGrowthFactor;
  if (capacity > std::numeric_limits<std::size_t>::max() / sizeof(Field)) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* prepared = static_cast<Field*>(heap_->AllocateNative(capacity * sizeof(Field)));
  if (prepared == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::uninitialized_value_construct_n(prepared, capacity);
  std::copy_n(owner.fields, owner.size, prepared);
  heap_->FreeNative(owner.fields);
  owner.fields = prepared;
  owner.capacity = capacity;
  return {};
}

std::expected<ReactiveVersion, ExecutionStatus> ReactiveSources::Observe(
    HeapObject& owner,
    DeclarationId declaration) noexcept {
  auto* entry = FindEntry(owner);
  if (entry == nullptr) {
    auto* memory = heap_->AllocateNative(sizeof(Owner));
    if (memory == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    auto* record = std::construct_at(static_cast<Owner*>(memory));
    record->object = &owner;
    const auto prepared = PrepareInsert();
    if (!prepared) {
      ReleaseOwner(*record);
      return std::unexpected(prepared.error());
    }
    const auto previous = InsertEntry(entries_, capacity_, *record);
    if (previous == State::Removed) {
      --removed_;
    }
    ++size_;
    entry = FindEntry(owner);
  }
  auto& record = *entry->owner;
  const auto fields = std::span(record.fields, record.size);
  const auto found = std::ranges::lower_bound(
      fields, declaration.value, {}, [](const Field& field) { return field.declaration.value; });
  const auto offset = fields.empty() ? 0U : static_cast<std::size_t>(found - fields.begin());
  if (found != fields.end() && found->declaration == declaration) {
    return found->stamp;
  }
  if (record.size == record.capacity) {
    const auto grown = GrowFields(record);
    if (!grown) {
      return std::unexpected(grown.error());
    }
  }
  const auto storage = std::span(record.fields, record.capacity);
  // 源字段按稳定声明身份排序；插入位置之前的版本不会被重排或重建。
  for (auto index = record.size; index > offset; --index) {
    storage[index] = storage[index - 1];
  }
  const ReactiveVersion stamp{.identity = ++next_identity_};
  storage[offset] = {.declaration = declaration, .stamp = stamp};
  ++record.size;
  return stamp;
}

std::optional<ReactiveVersion> ReactiveSources::Find(const HeapObject& owner,
                                                     DeclarationId declaration) const noexcept {
  const auto* field = FindField(owner, declaration);
  return field == nullptr ? std::nullopt : std::optional(field->stamp);
}

ReactiveSources::Field* ReactiveSources::FindField(const HeapObject& owner,
                                                   DeclarationId declaration) const noexcept {
  const auto* entry = FindEntry(owner);
  if (entry == nullptr) {
    return nullptr;
  }
  const auto& record = *entry->owner;
  const auto fields = std::span(record.fields, record.size);
  const auto found = std::ranges::lower_bound(
      fields, declaration.value, {}, [](const Field& field) { return field.declaration.value; });
  return found != fields.end() && found->declaration == declaration ? &*found : nullptr;
}

void ReactiveSources::Advance(const HeapObject& owner, DeclarationId declaration) noexcept {
  if (auto* field = FindField(owner, declaration)) {
    ++field->stamp.version;
  }
}

ReactiveEdge* ReactiveSources::Subscribers(const HeapObject& owner,
                                           DeclarationId declaration) const noexcept {
  const auto* field = FindField(owner, declaration);
  return field == nullptr ? nullptr : field->subscribers;
}

void ReactiveSources::Link(ReactiveEdge& edge) noexcept {
  auto& field = *FindField(*edge.source, edge.declaration);
  edge.source_previous = field.last_subscriber;
  if (field.last_subscriber == nullptr) {
    field.subscribers = &edge;
  } else {
    field.last_subscriber->source_next = &edge;
  }
  field.last_subscriber = &edge;
}

void ReactiveSources::Unlink(ReactiveEdge& edge) noexcept {
  auto& field = *FindField(*edge.source, edge.declaration);
  if (edge.source_previous == nullptr) {
    field.subscribers = edge.source_next;
  } else {
    edge.source_previous->source_next = edge.source_next;
  }
  if (edge.source_next == nullptr) {
    field.last_subscriber = edge.source_previous;
  } else {
    edge.source_next->source_previous = edge.source_previous;
  }
}

void ReactiveSources::ReleaseOwner(Owner& owner) noexcept {
  heap_->FreeNative(owner.fields);
  std::destroy_at(&owner);
  heap_->FreeNative(&owner);
}

void ReactiveSources::Forget(const HeapObject& owner) noexcept {
  auto* entry = FindEntry(owner);
  if (entry == nullptr) {
    return;
  }
  ReleaseOwner(*entry->owner);
  entry->owner = nullptr;
  entry->state = State::Removed;
  --size_;
  ++removed_;
  if (size_ == 0) {
    heap_->FreeNative(entries_);
    entries_ = nullptr;
    capacity_ = 0;
    removed_ = 0;
  }
}

}  // namespace vela::runtime
