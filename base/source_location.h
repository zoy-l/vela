#pragma once

#include <cstdint>
#include <utility>

namespace vela {

struct SourceLocation final {
  std::uint32_t line = 1;
  std::uint32_t column = 1;
  std::uint32_t source_id = 0;

  bool operator==(const SourceLocation&) const = default;
  template <typename H>
  friend H AbslHashValue(H hash, const SourceLocation& location) {
    return H::combine(std::move(hash), location.source_id, location.line, location.column);
  }
};

}  // namespace vela
