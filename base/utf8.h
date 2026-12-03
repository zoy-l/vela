#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vela {

inline constexpr std::uint32_t kUnicodeMaximum = 0x10FFFF;
inline constexpr std::uint32_t kHighSurrogateFirst = 0xD800;
inline constexpr std::uint32_t kHighSurrogateLast = 0xDBFF;
inline constexpr std::uint32_t kLowSurrogateFirst = 0xDC00;
inline constexpr std::uint32_t kLowSurrogateLast = 0xDFFF;
inline constexpr std::uint32_t kSupplementaryFirst = 0x10000;
inline constexpr unsigned kSurrogatePayloadBits = 10;
inline constexpr std::uint32_t kContinuationTag = 0x80;
inline constexpr std::uint32_t kContinuationMask = 0xC0;
inline constexpr std::uint32_t kContinuationPayload = 0x3F;
inline constexpr unsigned kContinuationBits = 6;

[[nodiscard]] constexpr bool IsUnicodeScalar(std::uint64_t point) noexcept {
  return point <= kUnicodeMaximum && (point < kHighSurrogateFirst || point > kLowSurrogateLast);
}

namespace internal {
inline constexpr std::uint32_t kUtf8ThreeByteLead = 0xe0;
inline constexpr std::uint32_t kUtf8FourByteLead = 0xf0;

// 多字节首字节由 width 个 1 和一个 0 开头，剩下的低位为载荷。
[[nodiscard]] constexpr std::uint32_t Utf8LeadPayload(std::uint32_t width) noexcept {
  constexpr std::uint32_t kByteMask = 0xff;
  return kByteMask >> (width + 1U);
}

[[nodiscard]] constexpr std::uint32_t AccumulateUtf8Payload(std::uint32_t point,
                                                            char byte) noexcept {
  return (point << kContinuationBits) | (static_cast<std::uint8_t>(byte) & kContinuationPayload);
}
}  // namespace internal

[[nodiscard]] constexpr bool IsContinuationByte(char byte) noexcept {
  return (static_cast<std::uint8_t>(byte) & kContinuationMask) == kContinuationTag;
}

// 输入边界已保证合法 UTF-8；只分类首字节，不解码后续载荷。
[[nodiscard]] constexpr std::uint32_t Utf8SequenceWidth(char byte) noexcept {
  constexpr std::uint8_t kTwoByteLead = 0xc0;
  const auto first = static_cast<std::uint8_t>(byte);
  return 1U + static_cast<std::uint32_t>(first >= kTwoByteLead) +
         static_cast<std::uint32_t>(first >= internal::kUtf8ThreeByteLead) +
         static_cast<std::uint32_t>(first >= internal::kUtf8FourByteLead);
}

struct Utf8Point final {
  std::uint32_t value;
  std::size_t width;
};

// 内部文本已通过输入边界验证；Decode 输入非空，Encode 输出至少有编码宽度个字节。
[[nodiscard]] inline Utf8Point DecodeUtf8Prefix(std::string_view text) noexcept {
  const auto lead = text.front();
  const auto first = static_cast<std::uint8_t>(lead);
  if (first < kContinuationTag) {
    return {.value = first, .width = 1};
  }
  const auto width = Utf8SequenceWidth(lead);
  auto point = first & internal::Utf8LeadPayload(width);
  for (std::size_t index = 1; index < width; ++index) {
    point = internal::AccumulateUtf8Payload(point, text[index]);
  }
  return {.value = point, .width = width};
}

// 按顺序遍历已验证文本的 Unicode 码点。输出存储由调用方管理。
template <class Visitor>
void ForEachUtf8CodePoint(std::string_view text, const Visitor& visit) {
  while (!text.empty()) {
    const auto point = DecodeUtf8Prefix(text);
    visit(point.value);
    text.remove_prefix(point.width);
  }
}

[[nodiscard]] constexpr std::size_t Utf8EncodedWidth(std::uint32_t point) noexcept {
  constexpr std::uint32_t kAsciiLimit = 0x80;
  constexpr std::uint32_t kTwoByteLimit = 0x800;
  if (point < kAsciiLimit) {
    return 1;
  }
  if (point < kTwoByteLimit) {
    return 2;
  }
  return point < kSupplementaryFirst ? 3U : 4U;
}
[[nodiscard]] std::size_t EncodeUtf8(std::uint32_t point, std::span<char> output) noexcept;

// 输入边界验证返回首个非法字节的位置；内部字符串操作依赖合法 UTF-8 契约。
// 单点读取只验证首个编码，错误位置相对输入；空输入返回位置 0。
[[nodiscard]] std::expected<Utf8Point, std::size_t> ReadUtf8Prefix(std::string_view text) noexcept;
[[nodiscard]] std::optional<std::size_t> InvalidUtf8Offset(std::string_view text) noexcept;
void AppendUtf8(std::uint32_t point, std::string& text);
[[nodiscard]] std::size_t Utf8Length(std::string_view text) noexcept;
[[nodiscard]] std::optional<std::size_t> Utf8Offset(std::string_view text,
                                                    std::size_t index) noexcept;

}  // namespace vela
