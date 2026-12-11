#pragma once

#include <cstdint>
#include <limits>
#include <span>

#include "runtime/value/object.h"

namespace vela::runtime {

class StringObject;

struct RegExpCapture final {
  // 所有合法字节边界均不超过 kMaximumStringLength。
  static constexpr auto kAbsent = std::numeric_limits<std::uint32_t>::max();
  std::uint32_t byte_start;
  std::uint32_t byte_end;
};

struct RegExpMatchStorage final {
  HeapObject* pattern;
  StringObject* input;
  std::uint32_t capture_count;

  [[nodiscard]] std::span<RegExpCapture> captures() noexcept {
    return {StorageAfter<RegExpCapture>(*this), capture_count};
  }
};

}  // namespace vela::runtime
