#include "runtime/value/value_io.h"

#include <array>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <ostream>
#include <span>
#include <string_view>
#include <utility>

#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr int kMinimumFixedExponent = -6;
constexpr int kMaximumFixedExponent = 21;
constexpr auto kDecimalPowers = [] {
  constexpr std::size_t kDecimalWidths = 20;
  constexpr std::uint64_t kDecimalBase = 10;
  std::array<std::uint64_t, kDecimalWidths> powers{1};
  for (std::size_t index = 1; index < powers.size(); ++index) {
    powers[index] = powers[index - 1] * kDecimalBase;
  }
  return powers;
}();

std::uint64_t IntegerMagnitude(std::int64_t value) {
  const auto bits = static_cast<std::uint64_t>(value);
  return value < 0 ? std::uint64_t{0} - bits : bits;
}

std::size_t DecimalDigits(std::uint64_t magnitude) {
  // bit_width * log10(2) 给出相邻的两个候选位数，再用十进制边界决定精确长度。
  constexpr std::uint64_t kLog10TwoNumerator = 1233;
  constexpr std::uint64_t kLog10TwoDenominator = 4096;
  const auto bits = static_cast<std::uint64_t>(std::bit_width(magnitude));
  const auto estimate = bits * kLog10TwoNumerator / kLog10TwoDenominator;
  return estimate +
         static_cast<std::size_t>(magnitude >= kDecimalPowers[estimate] || magnitude == 0);
}

template <class T>
std::string_view FormatNumber(T value, std::span<char, kScalarTextCapacity> buffer) {
  const auto converted = std::to_chars(buffer.data(), std::to_address(buffer.end()), value);
  return {buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())};
}

template <class T>
std::size_t NumberTextLength(T value) {
  std::array<char, kScalarTextCapacity> buffer{};
  return FormatNumber(value, buffer).size();
}

std::span<char> WriteArrayNumberDigits(std::span<const char> digits,
                                       int exponent,
                                       std::span<char> output) {
  const auto append = [&](char character) -> void {
    output.front() = character;
    output = output.subspan(1);
  };
  if (exponent >= kMinimumFixedExponent && exponent < kMaximumFixedExponent) {
    if (exponent < 0) {
      append('0');
      append('.');
      for (int index = -1; index > exponent; --index) {
        append('0');
      }
    }
    for (std::size_t index = 0; index < digits.size(); ++index) {
      if (exponent >= 0 && std::cmp_equal(index, exponent + 1)) {
        append('.');
      }
      append(digits.subspan(index).front());
    }
    for (auto index = static_cast<int>(digits.size()); index <= exponent; ++index) {
      append('0');
    }
    return output;
  }
  append(digits.front());
  if (digits.size() > 1) {
    append('.');
    for (const auto digit : digits.subspan(1)) {
      append(digit);
    }
  }
  append('e');
  append(exponent < 0 ? '-' : '+');
  const auto result =
      std::to_chars(output.data(), std::to_address(output.end()), std::abs(exponent));
  return output.subspan(static_cast<std::size_t>(result.ptr - output.data()));
}

}  // namespace

bool CanFormatArrayElement(const TypeConstraint& type) noexcept {
  return type.nominal == nullptr &&
         (type.IsDynamic() || type.kind == ValueKind::Integer || type.kind == ValueKind::Double ||
          type.kind == ValueKind::Boolean || type.kind == ValueKind::String);
}

std::string_view FormatArrayValue(Value value, std::span<char, kScalarTextCapacity> buffer) {
  if (value.IsString()) {
    return value.AsString()->value();
  }
  if (value.IsNull()) {
    return "null";
  }
  if (!value.IsDouble()) {
    return FormatScalar(value, buffer);
  }
  const auto number = value.AsDouble();
  if (std::isnan(number)) {
    return "NaN";
  }
  if (std::isinf(number)) {
    return number < 0 ? "-Infinity" : "Infinity";
  }
  if (number == 0) {
    return "0";
  }
  const auto converted = std::to_chars(buffer.data(), std::to_address(buffer.end()), number,
                                       std::chars_format::general);
  const std::string_view text(buffer.data(),
                              static_cast<std::size_t>(converted.ptr - buffer.data()));
  const auto marker = text.find('e');
  if (marker == std::string_view::npos) {
    return text;
  }
  auto exponent_text = text.substr(marker + 1);
  if (exponent_text.front() == '+') {
    exponent_text.remove_prefix(1);
  }
  int exponent = 0;
  static_cast<void>(std::from_chars(std::to_address(exponent_text.begin()),
                                    std::to_address(exponent_text.end()), exponent));
  std::array<char, kScalarTextCapacity> digits{};
  std::size_t count = 0;
  const auto sign = number < 0 ? 1U : 0U;
  for (const auto digit : text.substr(sign, marker - sign)) {
    if (digit != '.') {
      digits.at(count++) = digit;
    }
  }
  std::span<char> remaining = buffer;
  if (number < 0) {
    remaining.front() = '-';
    remaining = remaining.subspan(1);
  }
  remaining = WriteArrayNumberDigits(std::span(digits).first(count), exponent, remaining);
  return {buffer.data(), buffer.size() - remaining.size()};
}

std::string_view FormatScalar(Value value, std::span<char, kScalarTextCapacity> buffer) {
  if (value.IsBoolean()) {
    return value.AsBoolean() ? "true" : "false";
  }
  return value.IsInteger() ? FormatNumber(value.AsInteger(), buffer)
                           : FormatNumber(value.AsDouble(), buffer);
}

std::size_t ScalarTextLength(std::int64_t value) {
  return DecimalDigits(IntegerMagnitude(value)) + static_cast<std::size_t>(value < 0);
}

std::uint64_t IntegerTextPrefix(std::int64_t value) {
  constexpr auto kPrefixDigits = std::numeric_limits<std::int64_t>::digits10;
  constexpr unsigned kSignBit = std::numeric_limits<std::int64_t>::digits;
  constexpr auto kNonnegative = std::uint64_t{1} << kSignBit;
  const auto magnitude = IntegerMagnitude(value);
  const auto digits = DecimalDigits(magnitude);
  const auto prefix = digits > kPrefixDigits ? magnitude / kDecimalPowers[1]
                                             : magnitude * kDecimalPowers[kPrefixDigits - digits];
  return (value < 0 ? 0 : kNonnegative) | prefix;
}

std::size_t ScalarTextLength(double value) {
  return NumberTextLength(value);
}

void WriteValue(std::ostream& output, Value value) {
  if (value.IsInteger() || value.IsDouble() || value.IsBoolean()) {
    std::array<char, kScalarTextCapacity> buffer{};
    output << FormatScalar(value, buffer);
  } else if (value.IsString()) {
    output << value.AsString()->value();
  } else if (value.IsNull()) {
    output << "null";
  } else {
    output << "object";
  }
}

std::string_view FormatJsonScalar(Value value, std::span<char, kScalarTextCapacity> buffer) {
  const auto text = FormatScalar(value, buffer);
  if (!value.IsDouble() || text.find_first_of(".eE") != std::string_view::npos) {
    return text;
  }
  auto remaining = buffer.subspan(text.size());
  remaining.front() = '.';
  remaining.subspan(1).front() = '0';
  return {buffer.data(), text.size() + 2};
}

}  // namespace vela::runtime
