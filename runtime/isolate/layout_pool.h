#pragma once

#include <array>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <utility>

#include "runtime/heap/block_page_memory.h"
#include "runtime/heap/intrusive_link_internal.h"

namespace vela::runtime {

// 描述符由 Isolate 或一个原生程序独占，两者可交换所有权。槽位在析构前地址固定。
// Owner 的页句柄覆盖转移后的对象寿命，末项析构立即释放页；LayoutBufferPool 按尺寸
// 回收裸缓冲并延迟退休。Heap 页还连着托管对象遍历和 Heap 字节核算，因此三种页各自
// 保留所有权与释放策略，只共享侵入式链操作。
template <class T>
class LayoutPool final {
 private:
  union Slot {
    T value;
    Slot* next;
    Slot() noexcept {}
    ~Slot() noexcept {}
    Slot(const Slot&) = delete;
    Slot& operator=(const Slot&) = delete;
    Slot(Slot&&) = delete;
    Slot& operator=(Slot&&) = delete;
  };
  static constexpr auto kPageBytes = internal::kHeapBlockPageBytes;
  static constexpr std::size_t kSlots = (kPageBytes / sizeof(Slot)) - 1;
  static_assert(kSlots > 1);

  struct Page final {
    explicit Page(LayoutPool& owner) noexcept : pool(&owner) {}
    LayoutPool* pool;
    Page* next = nullptr;
    Page** previous = nullptr;
    Slot* free = nullptr;
    std::size_t initialized = 0;
    std::size_t live = 0;
    std::array<Slot, kSlots> slots;
  };
  static_assert(sizeof(Page) <= kPageBytes);

  struct Deleter final {
    Page* page = nullptr;
    void operator()(T* value) const noexcept {
      void* storage = value;
      std::destroy_at(value);
      auto* slot = static_cast<Slot*>(storage);
      if (page->live == kSlots) {
        internal::PrependIntrusive(*page, page->pool->available_, &Page::next, &Page::previous);
      }
      if (--page->live == 0) {
        internal::UnlinkIntrusive(*page, &Page::next, &Page::previous);
        std::destroy_at(page);
        internal::ReleaseHeapLargeBlock(page, kPageBytes);
        return;
      }
      slot->next = page->free;
      page->free = slot;
    }
  };

 public:
  using Owner = std::unique_ptr<T, Deleter>;
  LayoutPool() = default;
  ~LayoutPool() = default;
  LayoutPool(const LayoutPool&) = delete;
  LayoutPool& operator=(const LayoutPool&) = delete;
  LayoutPool(LayoutPool&&) = delete;
  LayoutPool& operator=(LayoutPool&&) = delete;

  template <class... Args>
  [[nodiscard]] Owner Create(Args&&... args) {
    if (available_ == nullptr) {
      auto* memory = internal::AllocateHeapLargeBlock(kPageBytes);
      if (memory == nullptr) {
        std::abort();
      }
      auto* page = std::construct_at(static_cast<Page*>(memory), *this);
      internal::PrependIntrusive(*page, available_, &Page::next, &Page::previous);
    }
    auto& page = *available_;
    auto* slot = page.free;
    if (slot != nullptr) {
      page.free = slot->next;
    } else {
      slot = &page.slots[page.initialized++];
    }
    Owner result(::new (static_cast<void*>(&slot->value)) T(std::forward<Args>(args)...),
                 Deleter{.page = &page});
    if (++page.live == kSlots) {
      internal::UnlinkIntrusive(page, &Page::next, &Page::previous);
    }
    return result;
  }

 private:
  Page* available_ = nullptr;
};

}  // namespace vela::runtime
