#pragma once

#include <cstddef>
#include <cstdint>

namespace vela::runtime::test {

inline constexpr std::uint8_t kFirstSentinelValue = 17;
inline constexpr std::uint8_t kLastSentinelValue = 31;
inline constexpr auto kFirstSentinelByte = std::byte{kFirstSentinelValue};
inline constexpr auto kLastSentinelByte = std::byte{kLastSentinelValue};

}  // namespace vela::runtime::test
