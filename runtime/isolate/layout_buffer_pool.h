#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace vela::runtime {

// Isolate 内布局和元数据索引的存储。小缓冲使用固定页槽，大缓冲和空页分段退休。
// pool 必须覆盖使用其 allocator 的容器及其借用副本的寿命。
// 标准容器 allocator 遵循不可恢复的元数据 OOM 契约；Heap 的脚本分配独立返回失败。
class LayoutBufferPool final {
 public:
  LayoutBufferPool() = default;
  ~LayoutBufferPool();
  LayoutBufferPool(const LayoutBufferPool&) = delete;
  LayoutBufferPool& operator=(const LayoutBufferPool&) = delete;
  LayoutBufferPool(LayoutBufferPool&&) = delete;
  LayoutBufferPool& operator=(LayoutBufferPool&&) = delete;

  [[nodiscard]] void* Allocate(std::size_t bytes);
  void Release(void* memory, std::size_t bytes) noexcept;
  [[nodiscard]] bool HasRetiredBuffers() const noexcept { return retired_ != nullptr; }
  void ReleaseStep() noexcept;

 private:
  enum class BufferSource : std::uint8_t { Large, Page };
  static constexpr std::size_t kSmallClasses = 8;
  struct SmallBufferPage;
  struct RetiredBuffer;
  [[nodiscard]] void* AllocateSmall(std::size_t bytes);
  void ReleaseSmall(void* memory, std::size_t bytes) noexcept;
  void Retire(void* memory, std::size_t committed, BufferSource source) noexcept;
  std::array<SmallBufferPage*, kSmallClasses> available_{};
  RetiredBuffer* retired_ = nullptr;
};

template <class T>
class LayoutBufferAllocator final {
 public:
  static_assert(alignof(T) <= alignof(std::max_align_t));
  using value_type = T;
  LayoutBufferAllocator() = default;
  explicit LayoutBufferAllocator(LayoutBufferPool& pool) noexcept : pool_(&pool) {}
  template <class U>
  explicit LayoutBufferAllocator(const LayoutBufferAllocator<U>& other) noexcept
      : pool_(other.pool_) {}

  [[nodiscard]] T* allocate(std::size_t count) {
    return pool_ == nullptr ? std::allocator<T>{}.allocate(count)
                            : static_cast<T*>(pool_->Allocate(count * sizeof(T)));
  }
  void deallocate(T* memory, std::size_t count) noexcept {
    if (pool_ == nullptr) {
      std::allocator<T>{}.deallocate(memory, count);
    } else {
      pool_->Release(memory, count * sizeof(T));
    }
  }
  template <class U>
  bool operator==(const LayoutBufferAllocator<U>& other) const noexcept {
    return pool_ == other.pool_;
  }

 private:
  template <class U>
  friend class LayoutBufferAllocator;
  LayoutBufferPool* pool_ = nullptr;
};

}  // namespace vela::runtime
