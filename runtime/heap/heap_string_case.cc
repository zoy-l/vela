#include "runtime/heap/heap.h"
#include "runtime/value/object.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include <utf8proc.h>

#include "base/utf8.h"

#include "runtime/native/native_ascii_string.h"
#include "runtime/strings/string.h"
#include "runtime/unicode_case_data.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr std::int32_t kCapitalSigma = 0x3a3;
constexpr std::int32_t kFinalSigma = 0x3c2;

bool IsAsciiCaseInput(char byte, char first) noexcept {
  return static_cast<unsigned int>(byte - first) <= static_cast<unsigned int>('Z' - 'A');
}

void WriteAsciiCase(std::string_view text, std::span<char> output, char first) noexcept {
  constexpr auto kAsciiCaseBit = static_cast<unsigned>('a') ^ static_cast<unsigned>('A');
  std::ranges::transform(text, output.begin(), [first](char byte) {
    return IsAsciiCaseInput(byte, first)
               ? static_cast<char>(static_cast<unsigned>(byte) ^ kAsciiCaseBit)
               : byte;
  });
}

std::int32_t NextPoint(std::string_view& remaining) {
  const auto point = DecodeUtf8Prefix(remaining);
  remaining.remove_prefix(point.width);
  return static_cast<std::int32_t>(point.value);
}

bool HasProperty(std::int32_t point, std::span<const internal::CaseRange> ranges) {
  const auto found = std::ranges::lower_bound(ranges, point, {}, &internal::CaseRange::last);
  return found != ranges.end() && found->first <= point;
}

bool IsCased(std::int32_t point) {
  return HasProperty(point, internal::kCasedRanges);
}

bool IsCaseIgnorable(std::int32_t point) {
  return HasProperty(point, internal::kCaseIgnorableRanges);
}

bool HasFollowingCased(std::string_view remaining) {
  while (!remaining.empty()) {
    const auto point = NextPoint(remaining);
    if (!IsCaseIgnorable(point)) {
      return IsCased(point);
    }
  }
  return false;
}

template <typename Visitor>
void WalkCase(std::string_view text, StringCase conversion, const Visitor& visitor) {
  bool preceding_cased = false;
  while (!text.empty()) {
    const auto point = NextPoint(text);
    std::array<std::int32_t, 1> simple{
        conversion == StringCase::Lower ? utf8proc_tolower(point) : utf8proc_toupper(point),
    };
    std::span<const std::int32_t> mapping = simple;
    const auto mappings = std::span(internal::kFullCaseMappings);
    const auto full = std::ranges::lower_bound(mappings, point, {}, &internal::CaseMapping::point);
    if (full != mappings.end() && full->point == point) {
      mapping = conversion == StringCase::Lower ? std::span(full->lower).first(full->lower_size)
                                                : std::span(full->upper).first(full->upper_size);
    }
    // Σ 自身非 Case_Ignorable，相邻 Σ 的前视区间不重叠，整串仍为线性扫描。
    if (conversion == StringCase::Lower && point == kCapitalSigma && preceding_cased &&
        !HasFollowingCased(text)) {
      simple.front() = kFinalSigma;
      mapping = simple;
    }
    visitor(point, mapping);
    if (conversion == StringCase::Lower && !IsCaseIgnorable(point)) {
      preceding_cased = IsCased(point);
    }
  }
}

}  // namespace

extern "C" std::uint32_t vela_native_v1_ascii_format_integer(char* target,
                                                             std::int64_t integer) noexcept {
  const std::span buffer(target, NativeAsciiString::kIntegerBytes);
  const auto formatted = std::to_chars(buffer.data(), std::to_address(buffer.end()), integer);
  return static_cast<std::uint32_t>(formatted.ptr - target);
}

extern "C" void vela_native_v1_ascii_convert_case(NativeAsciiString* target,
                                                  const NativeAsciiString* source,
                                                  StringCase conversion) noexcept {
  const auto text = source->value();
  WriteAsciiCase(text, target->bytes, conversion == StringCase::Lower ? 'A' : 'a');
  target->length = source->length;
}

extern "C" std::uint8_t vela_native_v1_ascii_equal(const NativeAsciiString* left,
                                                   const NativeAsciiString* right) noexcept {
  return static_cast<std::uint8_t>(left->value() == right->value());
}

StringObject* Heap::ConvertStringCase(StringObject& source, StringCase conversion) noexcept {
  const auto text = source.value();
  // 合法 UTF-8 的字节数等于码点数时，每个字符都在 ASCII 范围内。
  if (text.size() == source.length()) {
    const auto first = conversion == StringCase::Lower ? 'A' : 'a';
    if (std::ranges::none_of(text, [first](char byte) { return IsAsciiCaseInput(byte, first); })) {
      return &source;
    }
    const auto value = Value::String(&source);
    RootRange root(*this, &value, 1, std::nullopt);
    const auto length = text.size();
    auto* output = AllocateStringStorage({.bytes = length, .code_points = length});
    if (output != nullptr) {
      WriteAsciiCase(text, std::span(StorageAfter<char>(*output), length), first);
    }
    return output;
  }
  std::optional<std::size_t> length = 0;
  std::size_t code_points = 0;
  bool changed = false;
  WalkCase(text, conversion, [&](std::int32_t point, std::span<const std::int32_t> mapping) {
    changed = changed || mapping.size() != 1 || mapping.front() != point;
    code_points += mapping.size();
    for (const auto result : mapping) {
      const auto width = Utf8EncodedWidth(static_cast<std::uint32_t>(result));
      if (length && width <= kMaximumStringLength - *length) {
        *length += width;
      } else {
        length.reset();
      }
    }
  });
  if (!length) {
    return nullptr;
  }
  if (!changed) {
    return &source;
  }
  const auto value = Value::String(&source);
  RootRange root(*this, &value, 1, std::nullopt);
  auto* output = AllocateStringStorage({.bytes = *length, .code_points = code_points});
  if (output == nullptr) {
    return nullptr;
  }
  void* storage = StorageAfter<char>(*output);
  auto remaining = std::span(static_cast<char*>(storage), *length);
  WalkCase(text, conversion, [&](std::int32_t, std::span<const std::int32_t> mapping) {
    for (const auto result : mapping) {
      const auto width = EncodeUtf8(static_cast<std::uint32_t>(result), remaining);
      remaining = remaining.subspan(width);
    }
  });
  return output;
}

}  // namespace vela::runtime
