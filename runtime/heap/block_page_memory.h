#pragma once

#include <cstddef>
#include <cstdint>

namespace vela::runtime::internal {

// 块页向自己的大小对齐。Windows 保留地址的粒度为 64 KiB；使用完整保留区，
// 避免小块页的起始地址总落在相同的页内索引上，并减少密集遍历的虚拟地址空洞。
// Darwin arm64 使用系统的 16 KiB 页。
#ifdef _WIN32
inline constexpr std::size_t kHeapBlockPageBytes = std::size_t{64} * 1024U;
inline constexpr std::size_t kHeapBlockCommitGranularity = std::size_t{4} * 1024U;
inline constexpr std::size_t kHeapLargeBlockReleaseBytes = std::size_t{512} * 1024U;
inline constexpr std::size_t kHeapLargeBlockReservationBytes = std::size_t{4} * 1024U * 1024U;
#else
inline constexpr std::size_t kHeapBlockPageBytes = std::size_t{16} * 1024U;
inline constexpr std::size_t kHeapBlockCommitGranularity = kHeapBlockPageBytes;
#endif

inline constexpr std::uintptr_t kHeapBlockPageMask = ~(kHeapBlockPageBytes - 1U);

enum class HeapPageCommit : std::uint8_t { Committed, OutOfMemory };

// 保留区尚不可访问；调用者按提交粒度开放实际需要的前缀，提交后才能构造页头和槽。
[[nodiscard]] void* ReserveHeapBlockPage() noexcept;
[[nodiscard]] HeapPageCommit CommitHeapBlockPage(void* memory, std::size_t bytes) noexcept;
// 调用者保证范围按提交粒度对齐，且不再包含活跃槽；保留地址随后仍可重新提交。
void DecommitHeapBlockPage(void* memory, std::size_t bytes) noexcept;
void ReleaseHeapBlockPage(void* memory) noexcept;

// 独立大块在 Windows 直接使用虚拟页，避免 CRT 堆为变长缓冲保留额外空闲段。
// committed bytes 与分配限额中的请求字节分开。Windows 大块由连续的独立保留区组成。
[[nodiscard]] std::size_t HeapLargeBlockCommittedBytes(std::size_t bytes) noexcept;
[[nodiscard]] void* AllocateHeapLargeBlock(std::size_t bytes) noexcept;
// bytes 为该分配的原始请求量，调用后所有保留区都已释放。
void ReleaseHeapLargeBlock(void* memory, std::size_t bytes) noexcept;
// 每次归还一段已提交页，返回剩余提交量；为零时整个保留区已释放。
// 非分页大块分配器在一次调用中完成释放。
[[nodiscard]] std::size_t ReleaseHeapLargeBlockStep(void* memory,
                                                    std::size_t committed_bytes) noexcept;

}  // namespace vela::runtime::internal
