#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>

#include "base/declaration.h"
#include "base/execution_status.h"

namespace vela::runtime {

class Heap;
struct HeapObject;
struct ReactiveEdge;

struct ReactiveVersion final {
  std::uint64_t identity = 0;
  std::uint64_t version = 0;
  bool operator==(const ReactiveVersion&) const = default;
};

struct ReactiveSourceRecord final {
  DeclarationId declaration;
  ReactiveVersion stamp;
  ReactiveEdge* subscribers = nullptr;
  ReactiveEdge* last_subscriber = nullptr;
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
  // 未被观察的源不建立记录；成功写入后的版本推进和注销不分配。
  void Advance(const HeapObject& owner, DeclarationId declaration) const noexcept;
  void Forget(const HeapObject& owner) noexcept;
  [[nodiscard]] ReactiveEdge* Subscribers(const HeapObject& owner,
                                          DeclarationId declaration) const noexcept;
  static void Link(ReactiveEdge& edge) noexcept;
  static void Unlink(ReactiveEdge& edge) noexcept;

  [[nodiscard]] std::size_t owner_count() const noexcept { return size_; }

 private:
  struct Owner final {
    HeapObject* object = nullptr;
    ReactiveSourceRecord first;
    ReactiveSourceRecord** fields = nullptr;
    std::size_t size = 0;
    std::size_t capacity = 0;
  };
  struct Entry final {
    Owner* owner = nullptr;
    std::uint32_t next_free = 0;
  };
  [[nodiscard]] static bool CanObserve(const HeapObject& owner) noexcept;
  [[nodiscard]] Owner* FindOwner(const HeapObject& owner) const noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> PrepareInsert() noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> GrowFields(Owner& owner) noexcept;
  [[nodiscard]] std::expected<ReactiveSourceRecord*, ExecutionStatus> CreateField(
      HeapObject& owner,
      DeclarationId declaration) noexcept;
  void ReleaseOwner(Owner& owner) noexcept;
  [[nodiscard]] static ReactiveSourceRecord& EdgeSource(const ReactiveEdge& edge) noexcept;

  Heap* heap_;
  Entry* entries_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t used_ = 0;
  std::uint32_t free_slot_ = 0;
  std::size_t size_ = 0;
  std::uint64_t next_identity_ = 0;
};

}  // namespace vela::runtime
