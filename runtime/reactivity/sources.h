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

// 弱索引只保存源版本，不保活拥有者。GC 释放对象前必须移除其记录，
// 同一地址的新对象取得新的 identity；字段身份使用声明编号而非布局偏移。
class ReactiveSources final {
 public:
  explicit ReactiveSources(Heap& heap) noexcept : heap_(&heap) {}
  ~ReactiveSources();
  ReactiveSources(const ReactiveSources&) = delete;
  ReactiveSources& operator=(const ReactiveSources&) = delete;
  ReactiveSources(ReactiveSources&&) = delete;
  ReactiveSources& operator=(ReactiveSources&&) = delete;

  // 建立版本记录时可以分配并触发 GC，调用者须先保根 owner。
  [[nodiscard]] std::expected<ReactiveVersion, ExecutionStatus> Observe(
      HeapObject& owner,
      DeclarationId declaration) noexcept;
  [[nodiscard]] std::optional<ReactiveVersion> Find(const HeapObject& owner,
                                                    DeclarationId declaration) const noexcept;
  // 未被观察的源不建立记录；成功写入后的版本推进和注销不分配。
  void Advance(const HeapObject& owner, DeclarationId declaration) noexcept;
  void Forget(const HeapObject& owner) noexcept;
  [[nodiscard]] ReactiveEdge* Subscribers(const HeapObject& owner,
                                          DeclarationId declaration) const noexcept;
  void Link(ReactiveEdge& edge) noexcept;
  void Unlink(ReactiveEdge& edge) noexcept;

  [[nodiscard]] std::size_t owner_count() const noexcept { return size_; }

 private:
  struct Field final {
    DeclarationId declaration;
    ReactiveVersion stamp;
    ReactiveEdge* subscribers = nullptr;
    ReactiveEdge* last_subscriber = nullptr;
  };
  struct Owner final {
    const HeapObject* object = nullptr;
    Field* fields = nullptr;
    std::size_t size = 0;
    std::size_t capacity = 0;
  };
  enum class State : std::uint8_t { Empty, Live, Removed };
  struct Entry final {
    Owner* owner = nullptr;
    State state = State::Empty;
  };
  [[nodiscard]] Entry* FindEntry(const HeapObject& owner) const noexcept;
  [[nodiscard]] Field* FindField(const HeapObject& owner, DeclarationId declaration) const noexcept;
  [[nodiscard]] static State InsertEntry(Entry* entries,
                                         std::size_t capacity,
                                         Owner& owner) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> PrepareInsert() noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> GrowFields(Owner& owner) noexcept;
  void ReleaseOwner(Owner& owner) noexcept;

  Heap* heap_;
  Entry* entries_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t size_ = 0;
  std::size_t removed_ = 0;
  std::uint64_t next_identity_ = 0;
};

}  // namespace vela::runtime
