#include "runtime/heap/block_page_memory.h"

#include <windows.h>  // IWYU pragma: keep

#include <memoryapi.h>
#include <winnt.h>
#include <algorithm>
#include <cstddef>
#include <span>

#include "base/inline_layout.h"

// 独立 AOT 链接也必须从运行时静态库取得 VirtualAlloc2 的系统库依赖。
#pragma comment(lib, "onecore.lib")

namespace vela::runtime::internal {

static_assert(kHeapLargeBlockReservationBytes % kHeapLargeBlockReleaseBytes == 0);

namespace {

std::size_t LastReservationOffset(std::size_t bytes) noexcept {
  return (bytes - 1U) & ~(kHeapLargeBlockReservationBytes - 1U);
}

}  // namespace

void* ReserveHeapBlockPage() noexcept {
  // Windows 的保留地址按 64 KiB allocation granularity 对齐。
  return VirtualAlloc(nullptr, kHeapBlockPageBytes, MEM_RESERVE, PAGE_NOACCESS);
}

HeapPageCommit CommitHeapBlockPage(void* memory, std::size_t bytes) noexcept {
  return VirtualAlloc(memory, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr
             ? HeapPageCommit::Committed
             : HeapPageCommit::OutOfMemory;
}

void DecommitHeapBlockPage(void* memory, std::size_t bytes) noexcept {
  VirtualFree(memory, bytes, MEM_DECOMMIT);
}

void ReleaseHeapBlockPage(void* memory) noexcept {
  VirtualFree(memory, 0, MEM_RELEASE);
}

std::size_t HeapLargeBlockCommittedBytes(std::size_t bytes) noexcept {
  return AlignInline(bytes, kHeapBlockCommitGranularity);
}

void* AllocateHeapLargeBlock(std::size_t bytes) noexcept {
  if (bytes <= kHeapLargeBlockReservationBytes) {
    return VirtualAlloc(nullptr, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  }
  const auto committed = HeapLargeBlockCommittedBytes(bytes);
  auto* memory = static_cast<std::byte*>(VirtualAlloc2(
      nullptr, nullptr, committed, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
  if (memory == nullptr) {
    return nullptr;
  }
  const auto storage = std::span(memory, committed);
  for (std::size_t offset = 0; offset < committed;) {
    const auto remaining = committed - offset;
    const auto count = std::min(kHeapLargeBlockReservationBytes, remaining);
    auto* address = storage.subspan(offset).data();
    // 分配时拆分连续保留区，退休末片就不再遍历整块历史地址范围。
    if (count < remaining &&
        VirtualFree(address, count, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) == 0) {
      ReleaseHeapLargeBlock(memory, offset);
      VirtualFree(address, 0, MEM_RELEASE);
      return nullptr;
    }
    if (VirtualAlloc2(nullptr, address, count, MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER,
                      PAGE_READWRITE, nullptr, 0) == nullptr) {
      ReleaseHeapLargeBlock(memory, offset + count);
      if (count < remaining) {
        VirtualFree(storage.subspan(offset + count).data(), 0, MEM_RELEASE);
      }
      return nullptr;
    }
    offset += count;
  }
  return memory;
}

void ReleaseHeapLargeBlock(void* memory, std::size_t bytes) noexcept {
  const auto storage = std::span(static_cast<std::byte*>(memory), bytes);
  while (bytes != 0) {
    const auto offset = LastReservationOffset(bytes);
    VirtualFree(storage.subspan(offset).data(), 0, MEM_RELEASE);
    bytes = offset;
  }
}

std::size_t ReleaseHeapLargeBlockStep(void* memory, std::size_t committed_bytes) noexcept {
  // 保留首个提交页中的退休链节点，先从尾部分批归还物理页。
  // 每片至多 512 KiB，减少页表系统调用；Heap 在一次大块归还后立即让出。
  const auto offset = LastReservationOffset(committed_bytes);
  const auto region_bytes = committed_bytes - offset;
  const auto bytes = std::span(static_cast<std::byte*>(memory), committed_bytes);
  if (region_bytes <= kHeapLargeBlockReleaseBytes) {
    // 最后一片直接释放保留区，避免先取消提交、再以第二次系统调用释放相同的页。
    VirtualFree(bytes.subspan(offset).data(), 0, MEM_RELEASE);
    return offset;
  }
  const auto count = kHeapLargeBlockReleaseBytes;
  const auto remaining = committed_bytes - count;
  DecommitHeapBlockPage(bytes.subspan(remaining, count).data(), count);
  return remaining;
}

}  // namespace vela::runtime::internal
