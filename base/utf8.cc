#include "base/utf8.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vela {

namespace {
constexpr std::uint32_t kTwoByteFirst = 0xC2;
constexpr std::uint32_t kThreeByteMinimum = 0x800;
constexpr std::uint32_t kFourByteLast = 0xF4;
}  // namespace

std::expected<Utf8Point, std::size_t> ReadUtf8Prefix(std::string_view text) noexcept {
  if (text.empty()) {
    return std::unexpected(0U);
  }
  const auto lead = text.front();
  const auto first = static_cast<std::uint8_t>(lead);
  if (first < kContinuationTag) {
    return Utf8Point{.value = first, .width = 1};
  }
  if (first < kTwoByteFirst || first > kFourByteLast) {
    return std::unexpected(0U);
  }
  const auto width = Utf8SequenceWidth(lead);
  if (width > text.size()) {
    return std::unexpected(0U);
  }
  auto point = first & internal::Utf8LeadPayload(width);
  for (std::size_t index = 1; index < width; ++index) {
    const auto next = text[index];
    if (!IsContinuationByte(next)) {
      return std::unexpected(index);
    }
    point = internal::AccumulateUtf8Payload(point, next);
  }
  constexpr std::array kMinimumByWidth{
      0U, 0U, kContinuationTag, kThreeByteMinimum, kSupplementaryFirst,
  };
  const auto minimum = kMinimumByWidth[width];
  if (point < minimum || point > kUnicodeMaximum ||
      (point >= kHighSurrogateFirst && point <= kLowSurrogateLast)) {
    return std::unexpected(0U);
  }
  return Utf8Point{.value = point, .width = width};
}

std::optional<std::size_t> InvalidUtf8Offset(std::string_view text) noexcept {
  for (std::size_t index = 0; index < text.size();) {
    const auto point = ReadUtf8Prefix(text.substr(index));
    if (!point) {
      return index + point.error();
    }
    index += point->width;
  }
  return std::nullopt;
}

std::size_t EncodeUtf8(std::uint32_t point, std::span<char> output) noexcept {
  const auto put = [&output](std::size_t index, std::uint32_t byte) {
    output.subspan(index).front() = static_cast<char>(byte);
  };
  if (point < kContinuationTag) {
    put(0, point);
  } else if (point < kThreeByteMinimum) {
    put(0, kContinuationMask | (point >> kContinuationBits));
    put(1, kContinuationTag | (point & kContinuationPayload));
  } else if (point < kSupplementaryFirst) {
    put(0, internal::kUtf8ThreeByteLead | (point >> (2 * kContinuationBits)));
    put(1, kContinuationTag | ((point >> kContinuationBits) & kContinuationPayload));
    put(2, kContinuationTag | (point & kContinuationPayload));
  } else {
    put(0, internal::kUtf8FourByteLead | (point >> (3 * kContinuationBits)));
    put(1, kContinuationTag | ((point >> (2 * kContinuationBits)) & kContinuationPayload));
    put(2, kContinuationTag | ((point >> kContinuationBits) & kContinuationPayload));
    put(3, kContinuationTag | (point & kContinuationPayload));
  }
  return Utf8EncodedWidth(point);
}

void AppendUtf8(std::uint32_t point, std::string& text) {
  std::array<char, 4> buffer{};
  const auto width = EncodeUtf8(point, buffer);
  text.append(buffer.data(), width);
}

std::size_t Utf8Length(std::string_view text) noexcept {
  std::size_t length = 0;
  for (const auto byte : text) {
    length += static_cast<std::size_t>(!IsContinuationByte(byte));
  }
  return length;
}

std::optional<std::size_t> Utf8Offset(std::string_view text, std::size_t index) noexcept {
  std::size_t offset = 0;
  while (index != 0 && offset < text.size()) {
    offset += Utf8SequenceWidth(text[offset]);
    --index;
  }
  return index == 0 ? std::optional(offset) : std::nullopt;
}

}  // namespace vela
