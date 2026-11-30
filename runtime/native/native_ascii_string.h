#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace vela::runtime {

enum class StringCase : std::uint8_t;
enum class NativeAsciiAffix : std::uint8_t { Prefix, Suffix };

// 此存储归原生帧所有。内容不进入脚本 Value、堆根或宿主参数。
struct NativeAsciiString final {
  static constexpr auto kIntegerBytes =
      static_cast<std::size_t>(std::numeric_limits<std::int64_t>::digits10) + 2;
  static constexpr std::size_t kCapacity = 32;
  std::array<char, kCapacity> bytes;
  std::uint32_t length;

  [[nodiscard]] std::string_view value() const noexcept { return {bytes.data(), length}; }
};

inline constexpr std::string_view kNativeAsciiFormatIntegerSymbol =
    "vela_native_v1_ascii_format_integer";
inline constexpr std::string_view kNativeAsciiConvertCaseSymbol =
    "vela_native_v1_ascii_convert_case";
inline constexpr std::string_view kNativeAsciiEqualSymbol = "vela_native_v1_ascii_equal";

extern "C" std::uint32_t vela_native_v1_ascii_format_integer(char* target,
                                                             std::int64_t integer) noexcept;
extern "C" void vela_native_v1_ascii_convert_case(NativeAsciiString* target,
                                                  const NativeAsciiString* source,
                                                  StringCase conversion) noexcept;
extern "C" std::uint8_t vela_native_v1_ascii_equal(const NativeAsciiString* left,
                                                   const NativeAsciiString* right) noexcept;

}  // namespace vela::runtime
