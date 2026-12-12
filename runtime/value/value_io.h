#pragma once

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <span>
#include <string_view>

#include "runtime/value/value.h"

namespace vela::runtime {

struct TypeConstraint;

[[nodiscard]] bool CanFormatArrayElement(const TypeConstraint& type) noexcept;

// binary64 最短往返格式及 int64 十进制格式均不超过 32 个 ASCII 字节。
inline constexpr std::size_t kScalarTextCapacity = 32;
[[nodiscard]] std::string_view FormatScalar(Value value,
                                            std::span<char, kScalarTextCapacity> buffer);
[[nodiscard]] std::size_t ScalarTextLength(std::int64_t value);
[[nodiscard]] std::size_t ScalarTextLength(double value);
// 按符号和右侧补零后的前 18 位十进制数字排序；前缀相等时绝对值小的文本在先。
[[nodiscard]] std::uint64_t IntegerTextPrefix(std::int64_t value);
// 输入为有限标量；JSON 的 double 保留 .0 或指数，避免解码后退化为 int。
[[nodiscard]] std::string_view FormatJsonScalar(Value value,
                                                std::span<char, kScalarTextCapacity> buffer);
// 输入为 string/int/double/bool/null；join 与 sort 共用 JS 数值文本，null 为 "null"。
[[nodiscard]] std::string_view FormatArrayValue(Value value,
                                                std::span<char, kScalarTextCapacity> buffer);

void WriteValue(std::ostream& output, Value value);

}  // namespace vela::runtime
