#include "runtime/heap/block_page_memory.h"

#include <windows.h>  // IWYU pragma: keep

#include <memoryapi.h>
#include <winnt.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <span>

#include <gtest/gtest.h>

#include "runtime/testing/heap_memory_test_support.h"

namespace vela::runtime::internal {
namespace {

constexpr auto kPageSentinel = std::byte{49};

TEST(HeapBlockMemoryTest, DirectReleaseReturnsEveryContiguousReservation) {
  constexpr auto kRegion = kHeapLargeBlockReservationBytes;
  constexpr auto kPage = kHeapBlockCommitGranularity;
  const std::array sizes{kPage, kRegion - 1U, kRegion, kRegion + 1U, (3U * kRegion) + kPage};
  for (const auto size : sizes) {
    auto* memory = static_cast<std::byte*>(AllocateHeapLargeBlock(size));
    ASSERT_NE(memory, nullptr);
    const auto committed = HeapLargeBlockCommittedBytes(size);
    const std::span storage(memory, committed);
    for (std::size_t offset = 0; offset < committed; offset += kRegion) {
      const auto region = storage.subspan(offset, std::min(kRegion, committed - offset));
      region.front() = test::kFirstSentinelByte;
      region.back() = test::kLastSentinelByte;
      MEMORY_BASIC_INFORMATION information{};
      ASSERT_NE(VirtualQuery(region.data(), &information, sizeof(information)), 0U);
      EXPECT_EQ(information.State, MEM_COMMIT);
      EXPECT_EQ(information.AllocationBase, region.data());
      EXPECT_EQ(region.front(), test::kFirstSentinelByte);
      EXPECT_EQ(region.back(), test::kLastSentinelByte);
    }
    ReleaseHeapLargeBlock(memory, size);
    for (std::size_t offset = 0; offset < committed; offset += kRegion) {
      MEMORY_BASIC_INFORMATION information{};
      ASSERT_NE(VirtualQuery(storage.subspan(offset).data(), &information, sizeof(information)),
                0U);
      EXPECT_EQ(information.State, MEM_FREE);
    }
  }
}

TEST(HeapBlockMemoryTest, IncrementalReleaseReturnsTailReservationsAndPreservesTheLivePrefix) {
  constexpr auto kRegion = kHeapLargeBlockReservationBytes;
  constexpr auto kPage = kHeapBlockCommitGranularity;
  constexpr auto kSlice = kHeapLargeBlockReleaseBytes;
  const std::array sizes{
      kPage,
      kPage + 1U,
      kSlice - 1U,
      kSlice,
      kSlice + 1U,
      2U * kSlice,
      (3U * kSlice) + kPage + 1U,
      kRegion - 1U,
      kRegion,
      kRegion + 1U,
      (2U * kRegion) + kPage,
      (3U * kRegion) + kPage,
  };
  for (const auto size : sizes) {
    SCOPED_TRACE(size);
    auto* memory = static_cast<std::byte*>(AllocateHeapLargeBlock(size));
    ASSERT_NE(memory, nullptr);
    auto remaining = HeapLargeBlockCommittedBytes(size);
    const std::span storage(memory, remaining);
    std::ranges::fill(storage, test::kLastSentinelByte);
    storage.front() = test::kFirstSentinelByte;
    storage[kPage - 1U] = kPageSentinel;
    while (remaining != 0) {
      const auto previous = remaining;
      remaining = ReleaseHeapLargeBlockStep(memory, previous);
      ASSERT_LT(remaining, previous);
      EXPECT_LE(previous - remaining, kSlice);
      EXPECT_EQ(remaining % kPage, 0U);
      if (previous <= kSlice) {
        EXPECT_EQ(remaining, 0U);
      }
      MEMORY_BASIC_INFORMATION released{};
      ASSERT_NE(VirtualQuery(storage.subspan(previous - 1U).data(), &released, sizeof(released)),
                0U);
      EXPECT_EQ(released.State, remaining % kRegion == 0 ? MEM_FREE : MEM_RESERVE);
      if (remaining != 0) {
        EXPECT_EQ(storage.front(), test::kFirstSentinelByte);
        EXPECT_EQ(storage[kPage - 1U], kPageSentinel);
        if (remaining > kPage) {
          EXPECT_EQ(storage[remaining - 1U], test::kLastSentinelByte);
        }
        MEMORY_BASIC_INFORMATION prefix{};
        ASSERT_NE(VirtualQuery(memory, &prefix, sizeof(prefix)), 0U);
        EXPECT_EQ(prefix.State, MEM_COMMIT);
      }
    }
  }
}

}  // namespace
}  // namespace vela::runtime::internal
