#include "runtime/reactivity/sources.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/graph.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kInitialOwnerCapacity = 16;
constexpr std::size_t kInitialFieldCapacity = 4;
constexpr std::size_t kGrowthFactor = 2;

}  // namespace

ReactiveSources::~ReactiveSources() {
  for (const auto& entry : std::span(entries_, used_)) {
    if (auto* owner = entry.owner) {
      ReleaseOwner(*owner);
    }
  }
  heap_->FreeNative(entries_);
}

bool ReactiveSources::CanObserve(const HeapObject& owner) noexcept {
  return owner.kind == ObjectKind::ReactiveList ||
         (owner.kind == ObjectKind::Instance && owner.layout->callable() == nullptr);
}

ReactiveSources::Owner* ReactiveSources::FindOwner(const HeapObject& owner) const noexcept {
  if (!CanObserve(owner)) {
    return nullptr;
  }
  const auto slot = owner.length;
  return slot == 0 ? nullptr : std::span(entries_, used_)[slot - 1].owner;
}

std::expected<void, ExecutionStatus> ReactiveSources::PrepareInsert() noexcept {
  if (free_slot_ != 0 || used_ < capacity_) {
    return {};
  }
  constexpr auto kMaximumOwners =
      std::min<std::size_t>(std::numeric_limits<std::uint32_t>::max(),
                            std::numeric_limits<std::size_t>::max() / sizeof(Entry));
  if (capacity_ == kMaximumOwners) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto capacity =
      capacity_ == 0 ? kInitialOwnerCapacity : std::min(capacity_ * kGrowthFactor, kMaximumOwners);
  auto* prepared = static_cast<Entry*>(heap_->AllocateNative(capacity * sizeof(Entry)));
  if (prepared == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::uninitialized_value_construct_n(prepared, capacity);
  // 分配可能回收旧拥有者；只复制返回后仍存在的槽和空闲链，句柄编号不随增长改变。
  std::copy_n(entries_, used_, prepared);
  heap_->FreeNative(entries_);
  entries_ = prepared;
  capacity_ = capacity;
  return {};
}

std::expected<void, ExecutionStatus> ReactiveSources::GrowFields(Owner& owner) noexcept {
  if (owner.capacity > std::numeric_limits<std::size_t>::max() / kGrowthFactor) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto capacity =
      owner.capacity == 0 ? kInitialFieldCapacity : owner.capacity * kGrowthFactor;
  if (capacity > std::numeric_limits<std::size_t>::max() / sizeof(ReactiveSourceRecord*)) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto** prepared = static_cast<ReactiveSourceRecord**>(
      heap_->AllocateNative(capacity * sizeof(ReactiveSourceRecord*)));
  if (prepared == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::uninitialized_value_construct_n(prepared, capacity);
  if (owner.fields == nullptr && owner.size != 0) {
    *prepared = &owner.first;
  } else {
    std::copy_n(owner.fields, owner.size, prepared);
  }
  heap_->FreeNative(static_cast<void*>(owner.fields));
  owner.fields = prepared;
  owner.capacity = capacity;
  return {};
}

std::expected<ReactiveSourceRecord*, ExecutionStatus> ReactiveSources::Observe(
    HeapObject& owner,
    DeclarationId declaration) noexcept {
  if (!CanObserve(owner)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (auto* existing = FindSource(owner, declaration)) [[likely]] {
    return existing;
  }
  return CreateField(owner, declaration);
}

std::expected<ReactiveSourceRecord*, ExecutionStatus> ReactiveSources::CreateField(
    HeapObject& owner,
    DeclarationId declaration) noexcept {
  auto* existing = FindOwner(owner);
  if (existing == nullptr) {
    auto* memory = heap_->AllocateNative(sizeof(Owner));
    if (memory == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    auto* record = std::construct_at(static_cast<Owner*>(memory));
    record->object = &owner;
    const auto prepared = PrepareInsert();
    if (!prepared) {
      std::destroy_at(record);
      heap_->FreeNative(record);
      return std::unexpected(prepared.error());
    }
    const auto slot = free_slot_ == 0 ? static_cast<std::uint32_t>(++used_) : free_slot_;
    auto& entry = std::span(entries_, used_)[slot - 1];
    if (free_slot_ != 0) {
      free_slot_ = entry.next_free;
    }
    entry = {.owner = record};
    owner.length = slot;
    ++size_;
    existing = record;
  }
  auto& record = *existing;
  if (record.size == 0) {
    record.first = {.declaration = declaration, .stamp = {.identity = ++next_identity_}};
    record.size = 1;
    return &record.first;
  }
  if (record.size >= record.capacity) {
    const auto grown = GrowFields(record);
    if (!grown) {
      return std::unexpected(grown.error());
    }
  }
  const auto fields = std::span(record.fields, record.size);
  const auto found = std::ranges::lower_bound(
      fields, declaration.value, {},
      [](const ReactiveSourceRecord* field) { return field->declaration.value; });
  const auto offset = static_cast<std::size_t>(found - fields.begin());
  auto* memory = heap_->AllocateNative(sizeof(ReactiveSourceRecord));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* field = std::construct_at(static_cast<ReactiveSourceRecord*>(memory),
                                  ReactiveSourceRecord{
                                      .declaration = declaration,
                                      .stamp = {.identity = ++next_identity_},
                                  });
  const auto storage = std::span(record.fields, record.capacity);
  // 排序表只移动指针；已有依赖借用的源记录地址和订阅者链头保持不变。
  for (auto index = record.size; index > offset; --index) {
    storage[index] = storage[index - 1];
  }
  storage[offset] = field;
  ++record.size;
  return field;
}

std::optional<ReactiveVersion> ReactiveSources::Find(const HeapObject& owner,
                                                     DeclarationId declaration) const noexcept {
  const auto* field = FindSource(owner, declaration);
  return field == nullptr ? std::nullopt : std::optional(field->stamp);
}

ReactiveSourceRecord* ReactiveSources::FindSource(const HeapObject& owner,
                                                  DeclarationId declaration) const noexcept {
  auto* storage = FindOwner(owner);
  if (storage == nullptr) {
    return nullptr;
  }
  const auto& record = *storage;
  if (record.fields == nullptr) {
    return record.size != 0 && record.first.declaration == declaration ? &storage->first : nullptr;
  }
  const auto fields = std::span(record.fields, record.size);
  const auto found = std::ranges::lower_bound(
      fields, declaration.value, {},
      [](const ReactiveSourceRecord* field) { return field->declaration.value; });
  return found != fields.end() && (*found)->declaration == declaration ? *found : nullptr;
}

void ReactiveSources::Advance(const HeapObject& owner, DeclarationId declaration) const noexcept {
  if (auto* field = FindSource(owner, declaration)) {
    ++field->stamp.version;
  }
}

ReactiveEdge* ReactiveSources::Subscribers(const HeapObject& owner,
                                           DeclarationId declaration) const noexcept {
  const auto* field = FindSource(owner, declaration);
  return field == nullptr ? nullptr : field->subscribers;
}

ReactiveSourceRecord& ReactiveSources::EdgeSource(const ReactiveEdge& edge) noexcept {
  // 前向记录保活源 owner，稳定源记录的借用覆盖反向边的完整寿命。
  return reactive_internal::DependencyStorage::Source(*edge.record);
}

void ReactiveSources::Link(ReactiveEdge& edge) noexcept {
  auto& field = EdgeSource(edge);
  edge.source_previous = field.last_subscriber;
  if (field.last_subscriber == nullptr) {
    field.subscribers = &edge;
  } else {
    field.last_subscriber->source_next = &edge;
  }
  field.last_subscriber = &edge;
}

void ReactiveSources::Unlink(ReactiveEdge& edge) noexcept {
  auto& field = EdgeSource(edge);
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
  auto& object = *owner.object;
  const auto slot = object.length;
  object.length = 0;
  std::span(entries_, used_)[slot - 1] = {.next_free = free_slot_};
  free_slot_ = slot;
  if (owner.fields != nullptr) {
    for (auto* field : std::span(owner.fields, owner.size)) {
      if (field != &owner.first) {
        std::destroy_at(field);
        heap_->FreeNative(field);
      }
    }
  }
  heap_->FreeNative(static_cast<void*>(owner.fields));
  std::destroy_at(&owner);
  heap_->FreeNative(&owner);
  --size_;
}

void ReactiveSources::Forget(const HeapObject& owner) noexcept {
  if (auto* record = FindOwner(owner)) {
    ReleaseOwner(*record);
    if (size_ == 0) {
      heap_->FreeNative(entries_);
      entries_ = nullptr;
      capacity_ = 0;
      used_ = 0;
      free_slot_ = 0;
    }
  }
}

}  // namespace vela::runtime
