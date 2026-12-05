#include "runtime/reactivity/sources.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kInitialPageCapacity = 4;
constexpr std::size_t kInitialFieldCapacity = 4;
constexpr std::size_t kInitialSubscriberCapacity = 4;
constexpr std::size_t kGrowthFactor = 2;

}  // namespace

void ReactiveSubscribers::Compact() noexcept {
  const auto storage = data_ == nullptr ? std::span(&single_, 1) : std::span(data_, size_);
  std::size_t destination = 0;
  for (const auto entry : storage) {
    if (entry.consumer != nullptr) {
      entry.record->source_slot = destination;
      storage[destination++] = entry;
    }
  }
  std::ranges::fill(storage.subspan(destination), ReactiveSubscriber{});
  size_ = destination;
}

std::expected<void, ExecutionStatus> ReactiveSubscribers::Grow(Heap& heap) noexcept {
  constexpr auto kMaximumSubscribers =
      std::numeric_limits<std::size_t>::max() / sizeof(ReactiveSubscriber);
  if (capacity_ == kMaximumSubscribers) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto capacity = std::min(std::max(kInitialSubscriberCapacity, capacity_ * kGrowthFactor),
                                 kMaximumSubscribers);
  auto* prepared =
      static_cast<ReactiveSubscriber*>(heap.AllocateNative(capacity * sizeof(ReactiveSubscriber)));
  if (prepared == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  // 分配可能经 GC 退订并压实旧槽，必须复制返回后仍然存活的集合。
  if (IsEmpty()) {
    heap.FreeNative(prepared);
    return {};
  }
  const auto current = values();
  const auto destination = std::span(prepared, capacity);
  std::ranges::uninitialized_copy(current, destination);
  std::ranges::uninitialized_value_construct(destination.subspan(current.size()));
  heap.FreeNative(data_);
  data_ = prepared;
  capacity_ = capacity;
  single_ = {};
  Compact();
  return {};
}

std::expected<void, ExecutionStatus>
ReactiveSubscribers::Append(Heap& heap, HeapObject& consumer, ReactiveDependency& record) noexcept {
  if (size_ == capacity_ && count_ < size_) {
    Compact();
  }
  if (size_ == capacity_) {
    const auto grown = Grow(heap);
    if (!grown) {
      return grown;
    }
  }
  const auto storage = data_ == nullptr ? std::span(&single_, 1) : std::span(data_, capacity_);
  record.source_slot = size_;
  storage[size_++] = {.consumer = &consumer, .record = &record};
  ++count_;
  return {};
}

void ReactiveSubscribers::Remove(Heap& heap, ReactiveDependency& record) noexcept {
  const auto storage = data_ == nullptr ? std::span(&single_, 1) : std::span(data_, size_);
  storage[record.source_slot] = {};
  record.source_slot = ReactiveDependency::kUnlinked;
  if (--count_ == 0) {
    Release(heap);
  } else if (size_ - count_ > count_) {
    Compact();
  }
}

void ReactiveSubscribers::Release(Heap& heap) noexcept {
  heap.FreeNative(data_);
  single_ = {};
  data_ = nullptr;
  size_ = 0;
  count_ = 0;
  capacity_ = 1;
}

ReactiveSources::~ReactiveSources() {
  for (const auto& entry : std::span(pages_, used_pages_)) {
    if (auto* page = entry.page) {
      for (auto& owner : std::span(page->owners).first(page->used)) {
        if (owner.first.owner != nullptr) {
          ReleaseRecords(owner);
        }
      }
      std::destroy_at(page);
      heap_->FreeNative(page);
    }
  }
  heap_->FreeNative(pages_);
}

bool ReactiveSources::CanObserve(const HeapObject& owner) noexcept {
  return owner.kind == ObjectKind::ReactiveList ||
         (owner.kind == ObjectKind::Instance && owner.layout->callable() == nullptr);
}

ReactiveSources::Owner* ReactiveSources::FindOwner(std::uint32_t handle) const noexcept {
  if (handle == 0) {
    return nullptr;
  }
  const auto index = handle - 1;
  auto& page = *std::span(pages_, used_pages_)[index / kOwnersPerPage].page;
  return &page.owners[index % kOwnersPerPage];
}

std::expected<void, ExecutionStatus> ReactiveSources::GrowDirectory() noexcept {
  if (free_page_ != 0 || used_pages_ < page_capacity_) {
    return {};
  }
  constexpr auto kMaximumPages =
      std::min<std::size_t>(std::numeric_limits<std::uint32_t>::max() / kOwnersPerPage,
                            std::numeric_limits<std::size_t>::max() / sizeof(PageEntry));
  if (page_capacity_ == kMaximumPages) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto capacity = page_capacity_ == 0
                            ? kInitialPageCapacity
                            : std::min(page_capacity_ * kGrowthFactor, kMaximumPages);
  auto* prepared = static_cast<PageEntry*>(heap_->AllocateNative(capacity * sizeof(PageEntry)));
  if (prepared == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::uninitialized_value_construct_n(prepared, capacity);
  // 分配期间 GC 可退休旧页；仅复制返回后还存在的目录和空闲链。
  std::copy_n(pages_, used_pages_, prepared);
  heap_->FreeNative(pages_);
  pages_ = prepared;
  page_capacity_ = capacity;
  return {};
}

std::expected<ReactiveSources::OwnerPage*, ExecutionStatus> ReactiveSources::AddPage() noexcept {
  auto* memory = heap_->AllocateNative(sizeof(OwnerPage));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  if (available_ == nullptr) {
    if (const auto prepared = GrowDirectory(); !prepared) {
      heap_->FreeNative(memory);
      return std::unexpected(prepared.error());
    }
  }
  // 上面的分配可令满页重新出现空位；只在确有需要时发布新页。
  if (available_ != nullptr) {
    heap_->FreeNative(memory);
    return available_;
  }
  auto* page = std::construct_at(static_cast<OwnerPage*>(memory));
  const auto slot = free_page_ == 0 ? ++used_pages_ : free_page_;
  auto& entry = std::span(pages_, used_pages_)[slot - 1];
  free_page_ = entry.next_free;
  entry = {.page = page};
  page->index = slot - 1;
  internal::PrependIntrusive(*page, available_, &OwnerPage::next, &OwnerPage::previous);
  return page;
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
  if (owner.fields == nullptr) {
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
  auto* record = FindOwner(owner.length);
  if (record == nullptr) {
    return CreateOwner(owner, declaration);
  }
  if (auto* existing = FindField(*record, declaration)) [[likely]] {
    return existing;
  }
  return CreateField(*record, declaration);
}

std::expected<ReactiveSourceRecord*, ExecutionStatus> ReactiveSources::CreateOwner(
    HeapObject& owner,
    DeclarationId declaration) noexcept {
  auto* page = available_;
  if (page == nullptr) {
    const auto added = AddPage();
    if (!added) {
      return std::unexpected(added.error());
    }
    page = *added;
  }
  const auto slot = page->free_slot == kOwnersPerPage ? page->used++ : page->free_slot;
  auto& record = page->owners[slot];
  page->free_slot = record.next_free;
  record.first.owner = &owner;
  record.first.declaration = declaration;
  record.first.stamp = {.identity = ++next_identity_};
  record.size = 1;
  if (++page->live == kOwnersPerPage) {
    internal::UnlinkIntrusive(*page, &OwnerPage::next, &OwnerPage::previous);
  }
  owner.length = (page->index * kOwnersPerPage) + slot + 1;
  ++size_;
  return &record.first;
}

std::expected<ReactiveSourceRecord*, ExecutionStatus> ReactiveSources::CreateField(
    Owner& record,
    DeclarationId declaration) noexcept {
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
  auto* field = std::construct_at(static_cast<ReactiveSourceRecord*>(memory));
  field->owner = record.first.owner;
  field->declaration = declaration;
  field->stamp.identity = ++next_identity_;
  const auto storage = std::span(record.fields, record.capacity);
  // 排序表只移动指针；已有依赖借用的源记录地址和订阅者存储保持不变。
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
  auto* record = CanObserve(owner) ? FindOwner(owner.length) : nullptr;
  return record == nullptr ? nullptr : FindField(*record, declaration);
}

ReactiveSourceRecord* ReactiveSources::FindField(Owner& record,
                                                 DeclarationId declaration) noexcept {
  if (record.first.declaration == declaration) {
    return &record.first;
  }
  if (record.fields == nullptr) {
    return nullptr;
  }
  const auto fields = std::span(record.fields, record.size);
  const auto found = std::ranges::lower_bound(
      fields, declaration.value, {},
      [](const ReactiveSourceRecord* field) { return field->declaration.value; });
  return found != fields.end() && (*found)->declaration == declaration ? *found : nullptr;
}

std::expected<void, ExecutionStatus> ReactiveSources::Link(Heap& heap,
                                                           HeapObject& consumer,
                                                           ReactiveDependency& record) noexcept {
  return record.source->subscribers.Append(heap, consumer, record);
}

void ReactiveSources::Unlink(Heap& heap, ReactiveDependency& record) noexcept {
  record.source->subscribers.Remove(heap, record);
}

HeapObject& ReactiveSources::Consumer(const ReactiveDependency& record) noexcept {
  return *record.source->subscribers.values()[record.source_slot].consumer;
}

void ReactiveSources::ReleaseRecords(Owner& owner) noexcept {
  auto& source = owner.first;
  source.owner->length = 0;
  source.owner = nullptr;
  if (owner.fields != nullptr) {
    for (auto* field : std::span(owner.fields, owner.size)) {
      if (field != &source) {
        field->subscribers.Release(*heap_);
        std::destroy_at(field);
        heap_->FreeNative(field);
      }
    }
  }
  heap_->FreeNative(static_cast<void*>(owner.fields));
  owner.fields = nullptr;
  owner.capacity = 0;
  source.subscribers.Release(*heap_);
}

void ReactiveSources::ReleasePage(OwnerPage& page) noexcept {
  internal::UnlinkIntrusive(page, &OwnerPage::next, &OwnerPage::previous);
  std::span(pages_, used_pages_)[page.index] = {.next_free = free_page_};
  free_page_ = page.index + 1;
  std::destroy_at(&page);
  heap_->FreeNative(&page);
}

void ReactiveSources::Forget(const HeapObject& owner) noexcept {
  if (!CanObserve(owner) || owner.length == 0) {
    return;
  }
  const auto index = owner.length - 1;
  const auto slot = index % kOwnersPerPage;
  auto& page = *std::span(pages_, used_pages_)[index / kOwnersPerPage].page;
  auto& record = page.owners[slot];
  ReleaseRecords(record);
  record.next_free = std::exchange(page.free_slot, slot);
  const auto previous_live = page.live--;
  if (page.live == 0) {
    ReleasePage(page);
  } else if (previous_live == kOwnersPerPage) {
    internal::PrependIntrusive(page, available_, &OwnerPage::next, &OwnerPage::previous);
  }
  if (--size_ == 0) {
    heap_->FreeNative(std::exchange(pages_, nullptr));
    page_capacity_ = 0;
    used_pages_ = 0;
    free_page_ = 0;
  }
}

}  // namespace vela::runtime
