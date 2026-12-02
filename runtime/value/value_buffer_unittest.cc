#include "runtime/value/value_buffer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

TEST(ValueBufferTest, InitializesSmallAndLargeWindowsAndRetainsWrittenValues) {
  constexpr std::array<std::size_t, 5> kCounts{0, 1, 4, 5, 129};
  for (const auto count : kCounts) {
    SCOPED_TRACE(count);
    ValueBuffer buffer(count);
    ASSERT_TRUE(buffer.IsAllocated());
    const auto values = buffer.values();
    ASSERT_EQ(values.size(), count);
    for (std::size_t index = 0; index < count; ++index) {
      EXPECT_TRUE(values[index].IsNull());
      values[index] = Value::Integer(static_cast<std::int64_t>(index));
    }
    for (std::size_t index = 0; index < count; ++index) {
      EXPECT_EQ(values[index].AsInteger(), index);
    }
  }
}

TEST(ValueBufferTest, RejectsOverflowingWindowsWithoutTruncatingTheRequestedCount) {
  ValueBuffer buffer(std::numeric_limits<std::size_t>::max());
  EXPECT_FALSE(buffer.IsAllocated());
}

}  // namespace
}  // namespace vela::runtime
