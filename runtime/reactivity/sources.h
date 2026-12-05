#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <ranges>
#include <span>

#include "base/declaration.h"
#include "base/execution_status.h"

namespace vela::runtime {

class Heap;
struct HeapObject;
struct ReactiveDependency;

struct ReactiveVersion final {
  std::uint64_t identity = 0;
  std::uint64_t version = 0;
  bool operator==(const ReactiveVersion&) const = default;
};

struct ReactiveSubscriber final {
  HeapObject* consumer = nullptr;
  ReactiveDependency* record = nullptr;
};

// 连续存放传播所需的借用，不再逐边分配。稳定压实维持登记顺序，
// 删除后槽数至多为活跃项的两倍，遍历成本不随历史峰值保留。
class ReactiveSubscribers final {
 public:
  ReactiveSubscribers() = default;
  ~ReactiveSubscribers() = default;
  ReactiveSubscribers(const ReactiveSubscribers&) = delete;
  ReactiveSubscribers& operator=(const ReactiveSubscribers&) = delete;
  ReactiveSubscribers(ReactiveSubscribers&&) = delete;
  ReactiveSubscribers& operator=(ReactiveSubscribers&&) = delete;
  [[nodiscard]] bool IsEmpty() const noexcept { return count_ == 0; }
  [[nodiscard]] std::span<const ReactiveSubscriber> values() const noexcept {
    return {data_ == nullptr ? &single_ : data_, size_};
  }
  [[nodiscard]] auto live_values() const noexcept {
    return values() | std::views::filter([](const ReactiveSubscriber& entry) {
             return entry.consumer != nullptr;
           });
  }
  [[nodiscard]] std::expected<void, ExecutionStatus> Append(Heap& heap,
                                                            HeapObject& consumer,
                                                            ReactiveDependency& record) noexcept;
  void Remove(Heap& heap, ReactiveDependency& record) noexcept;
  void Release(Heap& heap) noexcept;

 private:
  void Compact() noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> Grow(Heap& heap) noexcept;
  ReactiveSubscriber single_;
  ReactiveSubscriber* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t count_ = 0;
  std::size_t capacity_ = 1;
};

struct ReactiveSourceRecord final {
  HeapObject* owner = nullptr;
  DeclarationId declaration;
  ReactiveVersion stamp;
  ReactiveSubscribers subscribers;
};

// 拥有者的一基句柄索引弱记录，不保活拥有者。GC 释放对象前必须注销该句柄，
// 同一地址的新对象取得新的 identity；字段身份使用声明编号而非布局偏移。
class ReactiveSources final {
 public:
  explicit ReactiveSources(Heap& heap) noexcept : heap_(&heap) {}
  ~ReactiveSources();
  ReactiveSources(const ReactiveSources&) = delete;
  ReactiveSources& operator=(const ReactiveSources&) = delete;
  ReactiveSources(ReactiveSources&&) = delete;
  ReactiveSources& operator=(ReactiveSources&&) = delete;

  // 只接收非 callable 的脚本实例或 ReactiveList；建立记录可分配并触发 GC，调用者须保根。
  [[nodiscard]] std::expected<ReactiveSourceRecord*, ExecutionStatus> Observe(
      HeapObject& owner,
      DeclarationId declaration) noexcept;
  [[nodiscard]] std::optional<ReactiveVersion> Find(const HeapObject& owner,
                                                    DeclarationId declaration) const noexcept;
  // 记录地址在 owner 寿命内稳定；字段插入、索引增长及 GC 均不移动仍存活的记录。
  [[nodiscard]] ReactiveSourceRecord* FindSource(const HeapObject& owner,
                                                 DeclarationId declaration) const noexcept;
  void Forget(const HeapObject& owner) noexcept;
  [[nodiscard]] static std::expected<void, ExecutionStatus>
  Link(Heap& heap, HeapObject& consumer, ReactiveDependency& record) noexcept;
  static void Unlink(Heap& heap, ReactiveDependency& record) noexcept;
  [[nodiscard]] static HeapObject& Consumer(const ReactiveDependency& record) noexcept;

  [[nodiscard]] std::size_t owner_count() const noexcept { return size_; }

 private:
  static constexpr std::uint32_t kOwnersPerPage = 32;

  struct Owner final {
    ReactiveSourceRecord first;
    ReactiveSourceRecord** fields = nullptr;
    std::size_t size = 0;
    std::size_t capacity = 0;
    std::uint32_t next_free = kOwnersPerPage;
  };
  struct OwnerPage final {
    std::array<Owner, kOwnersPerPage> owners;
    std::uint32_t index = 0;
    std::uint32_t used = 0;
    std::uint32_t live = 0;
    std::uint32_t free_slot = kOwnersPerPage;
    OwnerPage* next = nullptr;
    OwnerPage** previous = nullptr;
  };
  struct PageEntry final {
    OwnerPage* page = nullptr;
    std::uint32_t next_free = 0;
  };
  struct OwnerLocation final {
    OwnerPage* page;
    std::uint32_t slot;
    [[nodiscard]] Owner& owner() const noexcept { return page->owners[slot]; }
  };
  [[nodiscard]] static bool CanObserve(const HeapObject& owner) noexcept;
  [[nodiscard]] OwnerLocation LocateOwner(std::uint32_t handle) const noexcept;
  [[nodiscard]] Owner* FindOwner(std::uint32_t handle) const noexcept;
  [[nodiscard]] static ReactiveSourceRecord* FindField(Owner& record,
                                                       DeclarationId declaration) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> GrowDirectory() noexcept;
  [[nodiscard]] std::expected<OwnerPage*, ExecutionStatus> AddPage() noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> GrowFields(Owner& owner) noexcept;
  [[nodiscard]] std::expected<ReactiveSourceRecord*, ExecutionStatus> CreateOwner(
      HeapObject& owner,
      DeclarationId declaration) noexcept;
  [[nodiscard]] std::expected<ReactiveSourceRecord*, ExecutionStatus> CreateField(
      Owner& record,
      DeclarationId declaration) noexcept;
  void ReleaseRecords(Owner& owner) noexcept;
  void ReleasePage(OwnerPage& page) noexcept;

  Heap* heap_;
  PageEntry* pages_ = nullptr;
  std::size_t page_capacity_ = 0;
  std::uint32_t used_pages_ = 0;
  std::uint32_t free_page_ = 0;
  OwnerPage* available_ = nullptr;
  std::size_t size_ = 0;
  std::uint64_t next_identity_ = 0;
};

}  // namespace vela::runtime
