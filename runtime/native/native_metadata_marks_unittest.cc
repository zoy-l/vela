#include "runtime/native/native_metadata_marks.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <set>
#include <span>
#include <vector>

#include <gtest/gtest.h>

#include "runtime/isolate/layout_buffer_pool.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kSpan = 16ULL * 1024;
constexpr std::size_t kBitmapBits = 2048;
constexpr std::size_t kWordBits = 64;
constexpr std::size_t kSamplePrime = 7919;
constexpr std::size_t kSampleStride = 37;
constexpr std::size_t kProbeStride = 127;
constexpr std::size_t kCoverageBudget = 8;
constexpr std::size_t kSpanPointers = kSpan / sizeof(std::uintptr_t);

std::size_t FirstBitmapBoundary(const std::uintptr_t* address) {
  constexpr auto kAddressShift = static_cast<std::size_t>(std::countr_zero(sizeof(void*)));
  const auto bits = std::bit_cast<std::uintptr_t>(address) >> kAddressShift;
  return (kBitmapBits - (bits & (kBitmapBits - 1U))) & (kBitmapBits - 1U);
}

TEST(NativeMetadataMarksTest, PreservesPointerIdentitiesAndOrderedBoundsAcrossAddressRanges) {
  const std::array<std::uintptr_t, 4 * kBitmapBits> storage{};
  const auto addresses =
      std::span(storage).subspan(FirstBitmapBoundary(storage.data()), 3 * kSpanPointers);
  LayoutBufferPool buffers;
  NativeMetadataMarks marks(buffers);
  std::set<const void*, std::less<>> expected;
  std::vector<std::size_t> offsets{
      0,               1,                  kWordBits - 1, kWordBits, kWordBits + 1,
      kSpanPointers - 1, kSpanPointers, 2 * kSpanPointers, addresses.size() - 1,
  };
  for (std::size_t index = 0; index < kBitmapBits; ++index) {
    offsets.push_back((index * kSamplePrime) % addresses.size());
  }
  using Insertion = NativeMetadataMarks::Insertion;
  for (const auto offset : offsets) {
    const void* address = &addresses[offset];
    const auto inserted = expected.insert(address).second;
    EXPECT_EQ(marks.Insert(address), inserted ? Insertion::Inserted : Insertion::Present);
    EXPECT_EQ(marks.Insert(address), Insertion::Present);
    EXPECT_TRUE(marks.Has(address));
  }
  EXPECT_EQ(marks.size(), expected.size());
  std::vector<const void*> ordered;
  for (const auto* address : marks) {
    ordered.push_back(address);
  }
  EXPECT_EQ(ordered, (std::vector<const void*>(expected.begin(), expected.end())));
  for (std::size_t offset = 0; offset < addresses.size(); offset += kProbeStride) {
    const void* address = &addresses[offset];
    EXPECT_EQ(marks.Has(address), expected.contains(address));
    const auto actual = marks.UpperBound(address);
    const auto target = expected.upper_bound(address);
    ASSERT_EQ(actual == marks.end(), target == expected.end());
    if (target != expected.end()) {
      EXPECT_EQ(*actual, *target);
    }
  }
  EXPECT_EQ(marks.UpperBound(&addresses.back()), marks.end());
}

TEST(NativeMetadataMarksTest, BoundedClearingRemovesOnlyTheTailAndInvalidatesRetiredCache) {
  const std::array<std::uintptr_t, 4 * kBitmapBits> storage{};
  const auto addresses =
      std::span(storage).subspan(FirstBitmapBoundary(storage.data()), 3 * kSpanPointers);
  LayoutBufferPool buffers;
  NativeMetadataMarks marks(buffers);
  std::set<const void*, std::less<>> expected;
  for (std::size_t offset = 0; offset < addresses.size(); offset += kSampleStride) {
    const void* address = &addresses[offset];
    marks.Insert(address);
    expected.insert(address);
  }
  std::size_t empty_budget = 0;
  marks.ClearStep(empty_budget);
  EXPECT_EQ(marks.size(), expected.size());
  while (!expected.empty()) {
    constexpr std::size_t kBudget = 64;
    auto budget = kBudget;
    const auto count = std::min(kBudget, expected.size());
    for (std::size_t index = 0; index < count; ++index) {
      const auto last = std::prev(expected.end());
      EXPECT_TRUE(marks.Has(*last));
      expected.erase(last);
    }
    marks.ClearStep(budget);
    EXPECT_EQ(budget, kBudget - count);
    EXPECT_EQ(marks.size(), expected.size());
    for (std::size_t offset = 0; offset < addresses.size(); offset += kSampleStride) {
      const void* address = &addresses[offset];
      EXPECT_EQ(marks.Has(address), expected.contains(address));
    }
  }
  EXPECT_TRUE(marks.IsEmpty());
  EXPECT_EQ(marks.begin(), marks.end());
  for (const auto offset : {0U,
                            1U,
                            static_cast<unsigned>(kSpanPointers - 1),
                            static_cast<unsigned>(kSpanPointers),
                            static_cast<unsigned>((3 * kSpanPointers) - 1),
                           }) {
    EXPECT_EQ(marks.Insert(&addresses[offset]), NativeMetadataMarks::Insertion::Inserted);
  }
  auto budget = std::numeric_limits<std::size_t>::max();
  marks.ClearStep(budget);
  EXPECT_TRUE(marks.IsEmpty());
  EXPECT_EQ(budget, std::numeric_limits<std::size_t>::max() - 5);
}

TEST(NativeMetadataMarksTest, PointerGranularityPreservesNeighborsAndUnalignedSearchBounds) {
  const std::array<std::uintptr_t, 4096> addresses{};
  LayoutBufferPool buffers;
  NativeMetadataMarks marks(buffers);
  for (std::size_t index = 0; index < addresses.size(); index += 2) {
    EXPECT_EQ(marks.Insert(&addresses[index]), NativeMetadataMarks::Insertion::Inserted);
  }
  EXPECT_EQ(marks.size(), addresses.size() / 2);
  for (std::size_t index = 0; index < addresses.size(); ++index) {
    EXPECT_EQ(marks.Has(&addresses[index]), index % 2 == 0);
    const auto* inside =
        std::as_bytes(std::span(addresses)).subspan((index * sizeof(std::uintptr_t)) + 1).data();
    const auto next = marks.UpperBound(inside);
    const auto target = index + (index % 2 == 0 ? 2 : 1);
    if (target < addresses.size()) {
      ASSERT_NE(next, marks.end());
      EXPECT_EQ(*next, &addresses[target]);
    } else {
      EXPECT_EQ(next, marks.end());
    }
  }
  auto budget = marks.size();
  marks.ClearStep(budget);
  EXPECT_EQ(budget, 0U);
  EXPECT_TRUE(marks.IsEmpty());
}

TEST(NativeMetadataMarksTest, IndividualRemovalAndAddressReusePreserveTheOtherMembers) {
  const std::array<std::uintptr_t, 3 * kSpanPointers> addresses{};
  LayoutBufferPool buffers;
  NativeMetadataMarks marks(buffers);
  std::set<const void*, std::less<>> expected;
  std::vector<const void*> entries;
  for (std::size_t index = 0; index < kBitmapBits; ++index) {
    const void* address = &addresses[(index * kSamplePrime) % addresses.size()];
    marks.Insert(address);
    expected.insert(address);
    entries.push_back(address);
  }
  for (const auto* address : entries) {
    EXPECT_EQ(marks.Erase(address), expected.erase(address));
    EXPECT_EQ(marks.Erase(address), 0U);
    EXPECT_FALSE(marks.Has(address));
    EXPECT_EQ(marks.size(), expected.size());
    if (!expected.empty()) {
      EXPECT_EQ(*marks.begin(), *expected.begin());
    }
    EXPECT_EQ(marks.Insert(address), NativeMetadataMarks::Insertion::Inserted);
    EXPECT_TRUE(marks.Has(address));
    EXPECT_EQ(marks.Erase(address), 1U);
  }
  EXPECT_TRUE(marks.IsEmpty());
  EXPECT_EQ(marks.Erase(&addresses.front()), 0U);
  EXPECT_EQ(marks.begin(), marks.end());
}

TEST(NativeMetadataMarksTest, CoverageRespectsTheBudgetAndResumesAfterItsRangeIsRemoved) {
  const std::array<std::uintptr_t, 3 * kBitmapBits> storage{};
  const auto addresses = std::span(storage).subspan(FirstBitmapBoundary(storage.data()),
                                                    2 * kBitmapBits);
  LayoutBufferPool buffers;
  NativeMetadataMarks collectible(buffers);
  NativeMetadataMarks reached(buffers);
  for (const auto index :
       {std::size_t{0}, std::size_t{1}, std::size_t{2}, kBitmapBits, addresses.size() - 1}) {
    collectible.Insert(&addresses[index]);
  }
  reached.Insert(addresses.data());
  reached.Insert(&addresses[2]);
  reached.Insert(&addresses[kBitmapBits]);
  reached.Insert(&addresses.back());
  const void* last = nullptr;
  using Coverage = NativeMetadataMarks::Coverage;
  std::size_t budget = 1;
  EXPECT_EQ(collectible.CheckCoveredStep(reached, last, budget), Coverage::Pending);
  EXPECT_EQ(last, addresses.data());
  EXPECT_EQ(budget, 0U);
  budget = 1;
  EXPECT_EQ(collectible.CheckCoveredStep(reached, last, budget), Coverage::Incomplete);
  reached.Insert(&addresses[1]);
  budget = 2;
  EXPECT_EQ(collectible.CheckCoveredStep(reached, last, budget), Coverage::Pending);
  EXPECT_EQ(last, &addresses[2]);
  // 永久提升会清空游标原先所在的范围，恢复时必须进入下一个实际范围。
  for (const auto index : {0U, 1U, 2U}) {
    EXPECT_EQ(collectible.Erase(&addresses[index]), 1U);
  }
  budget = kCoverageBudget;
  EXPECT_EQ(collectible.CheckCoveredStep(reached, last, budget), Coverage::Complete);
  EXPECT_EQ(last, &addresses.back());
  EXPECT_EQ(budget, 6U);
}

}  // namespace
}  // namespace vela::runtime
