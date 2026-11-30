#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <utility>

#include "runtime/value/value.h"

namespace vela::runtime {

// 两个值的 kind 已相同且为引用；字符串内容和结构体字段比较留在冷路径。
[[nodiscard]] bool IsSameReactiveReference(Value left, Value right) noexcept;

// 变化比较保留非 NaN 的位模式；标量直接比较，避免为 Value ABI 逐次构造调用暂存区。
[[nodiscard]] inline bool IsSameReactiveValue(Value left, Value right) noexcept {
  const auto kind = left.kind();
  if (kind != right.kind()) {
    return false;
  }
  switch (kind) {
    case ValueKind::Null:
      return true;
    case ValueKind::Boolean:
      return left.AsBoolean() == right.AsBoolean();
    case ValueKind::Integer:
      return left.AsInteger() == right.AsInteger();
    case ValueKind::Double: {
      const auto first = left.AsDouble();
      const auto second = right.AsDouble();
      return (std::isnan(first) && std::isnan(second)) ||
             std::bit_cast<std::uint64_t>(first) == std::bit_cast<std::uint64_t>(second);
    }
    case ValueKind::String:
    case ValueKind::Object:
      return IsSameReactiveReference(left, right);
  }
  std::unreachable();
}

}  // namespace vela::runtime
