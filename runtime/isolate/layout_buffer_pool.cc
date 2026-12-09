#include "runtime/isolate/layout_buffer_pool.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <span>

#include "base/inline_layout.h"
#include "runtime/heap/block_page_memory.h"
#include "runtime/heap/intrusive_link_internal.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kLargeLayoutBufferBytes = 64ULL * 1024;
constexpr std::size_t kSmallMinimumBytes = 32;
constexpr std::size_t kSmallMaximumBytes = 4096;

std::size_t SmallClass(std::size_t bytes) noexcept {
  return static_cast<std::size_t>(std::bit_width(std::bit_ceil(bytes)) -
                                  std::bit_width(kSmallMinimumBytes));
}

struct FreeBuffer final {
  FreeBuffer* next;
};

}  // namespace

struct LayoutBufferPool::RetiredBuffer final {
  RetiredBuffer* next;
  std::size_t committed;
  BufferSource source;
};

struct alignas(std::max_align_t) LayoutBufferPool::SmallBufferPage final {
  SmallBufferPage* next = nullptr;
  SmallBufferPage** previous = nullptr;
  FreeBuffer* free = nullptr;
  std::size_t initialized = 0;
  std::size_t used = 0;
  std::size_t committed = 0;
};

LayoutBufferPool::~LayoutBufferPool() {
  while (HasRetiredBuffers()) {
    ReleaseStep();
  }
}

void* LayoutBufferPool::Allocate(std::size_t bytes) {
  if (bytes >= kSmallMinimumBytes && bytes <= kSmallMaximumBytes) {
    return AllocateSmall(bytes);
  }
  if (bytes < kLargeLayoutBufferBytes) {
    return ::operator new(bytes);
  }
  auto* memory = internal::AllocateHeapLargeBlock(bytes);
  if (memory == nullptr) {
    std::abort();
  }
  return memory;
}

void* LayoutBufferPool::AllocateSmall(std::size_t bytes) {
  const auto class_index = SmallClass(bytes);
  const auto block_bytes = kSmallMinimumBytes << class_index;
  auto* page = available_[class_index];
  if (page == nullptr) {
    auto* memory = internal::ReserveHeapBlockPage();
    const auto committed =
        AlignInline(sizeof(SmallBufferPage) + block_bytes, internal::kHeapBlockCommitGranularity);
    if (memory == nullptr ||
        internal::CommitHeapBlockPage(memory, committed) != internal::HeapPageCommit::Committed) {
      std::abort();
    }
    page = std::construct_at(static_cast<SmallBufferPage*>(memory));
    page->committed = committed;
    internal::PrependIntrusive(*page, available_[class_index], &SmallBufferPage::next,
                               &SmallBufferPage::previous);
  }
  void* result = page->free;
  if (page->free != nullptr) {
    auto* buffer = page->free;
    page->free = buffer->next;
    std::destroy_at(buffer);
  } else {
    const auto offset = sizeof(SmallBufferPage) + (page->initialized * block_bytes);
    const auto required =
        AlignInline(offset + block_bytes, internal::kHeapBlockCommitGranularity);
    void* memory = page;
    const auto storage = std::span(static_cast<std::byte*>(memory), internal::kHeapBlockPageBytes);
    if (required > page->committed) {
      const auto committed =
          std::max(required, std::min(page->committed * 2U, internal::kHeapBlockPageBytes));
      const auto tail = storage.subspan(page->committed, committed - page->committed);
      if (internal::CommitHeapBlockPage(tail.data(), tail.size()) !=
          internal::HeapPageCommit::Committed) {
        std::abort();
      }
      page->committed = committed;
    }
    result = storage.subspan(offset).data();
    ++page->initialized;
  }
  const auto capacity = (internal::kHeapBlockPageBytes - sizeof(SmallBufferPage)) / block_bytes;
  if (++page->used == capacity) {
    internal::UnlinkIntrusive(*page, &SmallBufferPage::next, &SmallBufferPage::previous);
  }
  return result;
}

void LayoutBufferPool::Release(void* memory, std::size_t bytes) noexcept {
  if (bytes >= kSmallMinimumBytes && bytes <= kSmallMaximumBytes) {
    ReleaseSmall(memory, bytes);
    return;
  }
  if (bytes < kLargeLayoutBufferBytes) {
    ::operator delete(memory);
    return;
  }
  Retire(memory, internal::HeapLargeBlockCommittedBytes(bytes), BufferSource::Large);
}

void LayoutBufferPool::ReleaseSmall(void* memory, std::size_t bytes) noexcept {
  const auto class_index = SmallClass(bytes);
  const auto block_bytes = kSmallMinimumBytes << class_index;
  const auto address =
      std::bit_cast<std::uintptr_t>(memory) & internal::kHeapBlockPageMask;
  auto& page = *std::bit_cast<SmallBufferPage*>(address);
  const auto capacity = (internal::kHeapBlockPageBytes - sizeof(SmallBufferPage)) / block_bytes;
  if (page.used == capacity) {
    internal::PrependIntrusive(page, available_[class_index], &SmallBufferPage::next,
                               &SmallBufferPage::previous);
  }
  if (--page.used == 0) {
    const auto committed = page.committed;
    internal::UnlinkIntrusive(page, &SmallBufferPage::next, &SmallBufferPage::previous);
    std::destroy_at(&page);
    Retire(&page, committed, BufferSource::Page);
    return;
  }
  page.free = std::construct_at(static_cast<FreeBuffer*>(memory), FreeBuffer{page.free});
}

void LayoutBufferPool::Retire(void* memory, std::size_t committed, BufferSource source) noexcept {
  retired_ =
      std::construct_at(static_cast<RetiredBuffer*>(memory),
                        RetiredBuffer{.next = retired_, .committed = committed, .source = source});
}

void LayoutBufferPool::ReleaseStep() noexcept {
  auto* buffer = retired_;
  auto* next = buffer->next;
  if (buffer->source == BufferSource::Page) {
    internal::ReleaseHeapBlockPage(buffer);
    retired_ = next;
    return;
  }
  const auto remaining = internal::ReleaseHeapLargeBlockStep(buffer, buffer->committed);
  if (remaining == 0) {
    retired_ = next;
  } else {
    buffer->committed = remaining;
  }
}

}  // namespace vela::runtime
