#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include <pcre2.h>

#include "base/regexp.h"
#include "runtime/strings/string.h"

namespace vela::runtime {

struct RegExpStorage final {
  StringObject* source{};
  pcre2_code* code{};
  RegExpOptions options;
  std::span<const PCRE2_UCHAR> names;
  std::uint32_t name_width = 0;
  // 每个槽只保留一个短捕获，跨同一模式的匹配复用不可变字符串。
  static constexpr std::size_t kCaptureSlots = 4;
  static constexpr std::size_t kCachedCaptureBytes = 32;
  std::array<StringObject*, kCaptureSlots> recent_captures{};
};

}  // namespace vela::runtime
