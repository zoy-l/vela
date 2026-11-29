#pragma once

#include "runtime/value/value.h"

namespace vela::runtime {

// 变化比较保留非 NaN 的位模式；不改变语言相等、集合键或存储的数值。
[[nodiscard]] bool IsSameReactiveValue(Value left, Value right) noexcept;

}  // namespace vela::runtime
