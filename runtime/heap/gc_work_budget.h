#pragma once

#include <cstddef>

namespace vela::runtime::internal {

// GC 的单步工作和引用扫描上限；测试通过可见行为验证这些预算。
inline constexpr std::size_t kGcWorkUnitsPerStep = 16;
inline constexpr std::size_t kGcTraceBytesPerStep = 2048;

}  // namespace vela::runtime::internal
