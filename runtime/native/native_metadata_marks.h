#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>

#include <absl/container/btree_map.h>

#include "runtime/isolate/layout_buffer_pool.h"

namespace vela::runtime {

// 只记录按指针对齐的固定地址图成员。
// 小树索引按地址范围增长；同范围中的描述符共享位图，不逐节点分配索引项。
class NativeMetadataMarks final {
 private:
  static constexpr std::size_t kBitmapBits = 2048;
  static constexpr std::size_t kWordBits = 64;
  struct Bitmap final {
    std::array<std::uint64_t, kBitmapBits / kWordBits> words{};
    std::size_t count = 0;
  };
  struct Deleter final {
    LayoutBufferPool* buffers = nullptr;
    void operator()(Bitmap* bitmap) const noexcept;
  };
  using Owner = std::unique_ptr<Bitmap, Deleter>;
  using Pages = absl::btree_map<std::uintptr_t,
                                Owner,
                                std::less<>,
                                LayoutBufferAllocator<std::pair<const std::uintptr_t, Owner>>>;
  static std::size_t NextBit(const Bitmap& bitmap, std::size_t first) noexcept;

 public:
  explicit NativeMetadataMarks(LayoutBufferPool& buffers);
  NativeMetadataMarks(const NativeMetadataMarks&) = delete;
  NativeMetadataMarks& operator=(const NativeMetadataMarks&) = delete;
  ~NativeMetadataMarks() = default;
  NativeMetadataMarks(NativeMetadataMarks&&) = delete;
  NativeMetadataMarks& operator=(NativeMetadataMarks&&) = delete;
  enum class Insertion : std::uint8_t { Present, Inserted };
  enum class Coverage : std::uint8_t { Pending, Complete, Incomplete };
  Insertion Insert(const void* address);
  std::size_t Erase(const void* address);
  [[nodiscard]] bool Has(const void* address) const noexcept;
  [[nodiscard]] bool IsEmpty() const noexcept { return size_ == 0; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  void ClearStep(std::size_t& work_budget);
  [[nodiscard]] Coverage CheckCoveredStep(const NativeMetadataMarks& reached,
                                          const void*& last,
                                          std::size_t& work_budget) const noexcept;

  class Iterator final {
   public:
    Iterator() = default;
    [[nodiscard]] const void* operator*() const noexcept;
    Iterator& operator++();
    bool operator==(const Iterator&) const = default;

   private:
    friend class NativeMetadataMarks;
    Iterator(const NativeMetadataMarks& owner,
             Pages::const_iterator page,
             std::size_t bit) noexcept;
    const NativeMetadataMarks* owner_ = nullptr;
    Pages::const_iterator page_;
    std::size_t bit_ = 0;
  };
  [[nodiscard]] Iterator begin() const noexcept;
  [[nodiscard]] Iterator end() const noexcept;
  [[nodiscard]] Iterator UpperBound(const void* address) const noexcept;

 private:
  static Coverage CheckPageCoveredStep(Iterator cursor,
                                       const NativeMetadataMarks& reached,
                                       const void*& last,
                                       std::size_t& work_budget) noexcept;
  LayoutBufferPool* buffers_;
  Pages pages_;
  // B-tree 插入会移动节点内的 Owner，缓存只借用独立分配且地址固定的 Bitmap。
  mutable Bitmap* cached_ = nullptr;
  mutable std::uintptr_t cached_page_ = 0;
  std::size_t size_ = 0;
  enum class PageAccess : std::uint8_t { Existing, Create };
  [[nodiscard]] Bitmap* ResolvePage(std::uintptr_t page, PageAccess access);
  [[nodiscard]] Bitmap* ResolvePage(std::uintptr_t page) const noexcept;
};

}  // namespace vela::runtime
