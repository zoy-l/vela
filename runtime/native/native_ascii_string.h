#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string_view>

namespace vela::runtime {

enum class StringCase : std::uint8_t;
enum class NativeAsciiAffix : std::uint8_t { Prefix, Suffix, None, Both };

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
inline constexpr std::string_view kNativeAsciiParseSymbol = "vela_native_v1_ascii_parse";
inline constexpr std::string_view kNativeAsciiFindByteSymbol = "vela_native_v1_ascii_find_byte";
inline constexpr std::string_view kNativeAsciiCopySymbol = "vela_native_v1_ascii_copy";

extern "C" std::uint32_t vela_native_v1_ascii_format_integer(char* target,
                                                             std::int64_t integer) noexcept;
extern "C" void vela_native_v1_ascii_convert_case(NativeAsciiString* target,
                                                  const NativeAsciiString* source,
                                                  StringCase conversion) noexcept;
extern "C" std::uint8_t vela_native_v1_ascii_equal(const NativeAsciiString* left,
                                                   const NativeAsciiString* right) noexcept;
struct NativeValue;
class NativeExecution;
class StringObject;
extern "C" std::uint8_t vela_native_v1_ascii_parse(std::uint32_t operation,
                                                   const NativeAsciiString* source,
                                                   const NativeValue* radix,
                                                   NativeValue* result);
extern "C" std::int64_t vela_native_v1_ascii_find_byte(const NativeAsciiString* source,
                                                       char needle) noexcept;
extern "C" StringObject* vela_native_v1_ascii_copy(NativeExecution* execution,
                                                   const char* source,
                                                   std::uint32_t length) noexcept;

}  // namespace vela::runtime
