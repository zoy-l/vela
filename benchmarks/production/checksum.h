#pragma once

#include <cstdint>
#include <functional>
#include <ranges>

namespace vela::benchmarks::production {

template <std::ranges::input_range Range, class Projection = std::identity>
std::int64_t RankedChecksum(const Range& values, std::int64_t total, Projection project = {}) {
  std::int64_t rank = 0;
  for (const auto& value : values) {
    total += ++rank * project(value);
  }
  return total;
}

}  // namespace vela::benchmarks::production
