#pragma once

#include <cstddef>
#include <cstdint>

namespace vela {

inline constexpr std::size_t kMaxCallFrames = 1024;
inline constexpr std::uint64_t kNativeMaximumUnpolledIterations = 1024;

}  // namespace vela
