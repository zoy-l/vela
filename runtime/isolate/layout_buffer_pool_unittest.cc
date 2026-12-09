#include "runtime/isolate/layout_buffer_pool.h"

#include <array>
#include <cstddef>
#include <span>

#include "gtest/gtest.h"
#include "runtime/testing/heap_memory_test_support.h"

namespace vela::runtime {
namespace {

using test::kFirstSentinelByte;
using test::kLastSentinelByte;
constexpr std::size_t kScalarSentinel = 42;

TEST(LayoutBufferPoolTest, LargeBuffersRetireInSlicesWithoutChangingLiveStorage) {
  constexpr std::size_t kBytes = 1024ULL * 1024;
  LayoutBufferPool pool;
  auto* retired = static_cast<std::byte*>(pool.Allocate(kBytes));
  auto* kept = static_cast<std::byte*>(pool.Allocate(kBytes));
  const auto live = std::span(kept, kBytes);
  live.front() = kFirstSentinelByte;
  live.back() = kLastSentinelByte;
  pool.Release(retired, kBytes);
  EXPECT_TRUE(pool.HasRetiredBuffers());
  pool.ReleaseStep();
#ifdef _WIN32
  EXPECT_TRUE(pool.HasRetiredBuffers());
#endif
  while (pool.HasRetiredBuffers()) {
    pool.ReleaseStep();
  }
  EXPECT_EQ(live.front(), kFirstSentinelByte);
  EXPECT_EQ(live.back(), kLastSentinelByte);
  pool.Release(kept, kBytes);
  EXPECT_TRUE(pool.HasRetiredBuffers());
  // pool 析构排空剩余退休链，覆盖 Isolate 销毁时仍有大签名的路径。
}

TEST(LayoutBufferPoolTest, SubminimumBuffersReleaseDirectly) {
  constexpr std::size_t kCount = 1;
  LayoutBufferPool pool;
  LayoutBufferAllocator<std::size_t> allocator(pool);
  auto* memory = allocator.allocate(kCount);
  std::span(memory, kCount).back() = kScalarSentinel;
  allocator.deallocate(memory, kCount);
  EXPECT_FALSE(pool.HasRetiredBuffers());
}

TEST(LayoutBufferPoolTest, SmallPageRetirementReleasesItsReservationInOneStep) {
  constexpr std::size_t kBytes = 4096;
  LayoutBufferPool pool;
  std::array<void*, 2> buffers{};
  for (auto& buffer : buffers) {
    buffer = pool.Allocate(kBytes);
    const auto bytes = std::span(static_cast<std::byte*>(buffer), kBytes);
    bytes.front() = kFirstSentinelByte;
    bytes.back() = kLastSentinelByte;
  }
  for (auto* buffer : buffers) {
    pool.Release(buffer, kBytes);
  }
  ASSERT_TRUE(pool.HasRetiredBuffers());
  pool.ReleaseStep();
  EXPECT_FALSE(pool.HasRetiredBuffers());
}

TEST(LayoutBufferPoolTest, SmallBuffersReuseSlotsAndRetirePagesWithoutReleasingLiveStorage) {
  constexpr std::size_t kCount = 512;
  constexpr std::size_t kBytes = 256;
  LayoutBufferPool pool;
  std::array<void*, kCount> buffers{};
  for (auto& buffer : buffers) {
    buffer = pool.Allocate(kBytes);
  }
  const auto first = std::span(static_cast<std::byte*>(buffers.front()), kBytes);
  first.front() = kFirstSentinelByte;
  first.back() = kLastSentinelByte;
  auto* reused = buffers.back();
  pool.Release(reused, kBytes);
  buffers.back() = pool.Allocate(kBytes);
  EXPECT_EQ(buffers.back(), reused);
  for (std::size_t index = 1; index < kCount; ++index) {
    pool.Release(buffers[index], kBytes);
  }
  EXPECT_TRUE(pool.HasRetiredBuffers());
  while (pool.HasRetiredBuffers()) {
    pool.ReleaseStep();
  }
  EXPECT_EQ(first.front(), kFirstSentinelByte);
  EXPECT_EQ(first.back(), kLastSentinelByte);
  pool.Release(buffers.front(), kBytes);
  EXPECT_TRUE(pool.HasRetiredBuffers());
  while (pool.HasRetiredBuffers()) {
    pool.ReleaseStep();
  }
}

}  // namespace
}  // namespace vela::runtime
