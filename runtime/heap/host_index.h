#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>

#include "base/execution_status.h"

namespace vela::runtime {

class Heap;
class NominalType;
struct HeapObject;

// 弱索引不保根。GC 在释放宿主所有权前移除条目；扩容可能 GC，只能在输入已保根时准备。
class HostIndex final {
 public:
  explicit HostIndex(Heap& heap) noexcept : heap_(&heap) {}
  ~HostIndex();
  HostIndex(const HostIndex&) = delete;
  HostIndex& operator=(const HostIndex&) = delete;
  HostIndex(HostIndex&&) = delete;
  HostIndex& operator=(HostIndex&&) = delete;

  [[nodiscard]] HeapObject* Find(const NominalType& type, const void* pointer) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> PrepareInsert() noexcept;
  void Insert(HeapObject& object) noexcept;
  void Erase(HeapObject& object) noexcept;
  void ReleaseEmpty() noexcept;
  void BeginCollection() noexcept { compaction_cancelled_ = false; }
  enum class Compaction : std::uint8_t { Pending, Complete };
  Compaction CompactStep() noexcept;

 private:
  enum class State : std::uint8_t { Empty, Live, Removed };
  struct Entry final {
    // HeapObject 至少按双字节对齐；0 表示空，1 表示墓碑，其余是活对象的地址位。
    static constexpr std::uintptr_t kRemoved = 1;
    std::uintptr_t bits = 0;
    [[nodiscard]] State state() const noexcept {
      if (bits == 0) {
        return State::Empty;
      }
      return bits == kRemoved ? State::Removed : State::Live;
    }
    [[nodiscard]] HeapObject* object() const noexcept { return std::bit_cast<HeapObject*>(bits); }
  };
  static_assert(sizeof(Entry) == sizeof(HeapObject*));
  [[nodiscard]] Entry* FindEntry(const NominalType& type, const void* pointer) noexcept;
  static State InsertEntry(Entry* entries, std::size_t capacity, Entry value) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> Rehash(std::size_t capacity) noexcept;
  void CancelCompaction() noexcept;

  Heap* heap_;
  Entry* entries_ = nullptr;
  std::size_t capacity_ = 0;
  std::size_t size_ = 0;
  std::size_t removed_ = 0;
  Entry* compact_entries_ = nullptr;
  std::size_t compact_capacity_ = 0;
  std::size_t compact_index_ = 0;
  enum class CompactPhase : std::uint8_t { Initialize, Copy };
  CompactPhase compact_phase_ = CompactPhase::Initialize;
  bool compaction_cancelled_ = false;
};

}  // namespace vela::runtime
