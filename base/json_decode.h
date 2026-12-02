#pragma once

#include <cstdint>
#include <string_view>

#include "base/type_kind.h"

namespace vela {

[[nodiscard]] constexpr std::uint32_t JSONFieldHash(std::string_view name) noexcept {
  constexpr std::uint32_t kFnvOffsetBasis = 2166136261U;
  constexpr std::uint32_t kFnvPrime = 16777619U;
  std::uint32_t hash = kFnvOffsetBasis;
  for (const auto byte : name) {
    hash = (hash ^ static_cast<std::uint8_t>(byte)) * kFnvPrime;
  }
  return hash;
}

enum class JsonReadOperation : std::uint8_t {
  CastArray,
  CastInteger,
  CastString,
  RequireObject,
  RootIndex,
  Index,
  InlineIndex,  // rhs 为已知的非负下标。
  Length,
  Field,
  CodePointLength,
  StringEqual,
  StringNotEqual,
  ScalarEqual,
  ScalarNotEqual,
};

inline constexpr std::int64_t kMaximumInlineJsonIndex = 3;

[[nodiscard]] constexpr bool JsonReadHasArgument(JsonReadOperation operation) noexcept {
  switch (operation) {
    case JsonReadOperation::RootIndex:
    case JsonReadOperation::Index:
    case JsonReadOperation::Field:
    case JsonReadOperation::StringEqual:
    case JsonReadOperation::StringNotEqual:
    case JsonReadOperation::ScalarEqual:
    case JsonReadOperation::ScalarNotEqual:
      return true;
    default:
      return false;
  }
}

enum class JsonScalarKind : std::uint8_t { Unsupported, Null, Bool, Int, Double };

[[nodiscard]] constexpr JsonScalarKind JsonComparableScalar(LanguageTypeKind kind,
                                                            bool nullable) noexcept {
  if (kind == LanguageTypeKind::Null) {
    return JsonScalarKind::Null;
  }
  if (!nullable) {
    switch (kind) {
      case LanguageTypeKind::Bool:
        return JsonScalarKind::Bool;
      case LanguageTypeKind::Int:
        return JsonScalarKind::Int;
      case LanguageTypeKind::Double:
        return JsonScalarKind::Double;
      default:
        break;
    }
  }
  return JsonScalarKind::Unsupported;
}

enum class JSONDecodeKind : std::uint8_t {
  Dynamic,
  Bool,
  Int,
  Double,
  String,
  Nullable,
  Array,
  Map,
  Class,
};

enum class JsonResultRead : std::uint8_t {
  Result,
  Success,
  Value,
  Error,
  Code,
  Path,
  Expected,
  Actual,
  Offset,
  Message,
};

}  // namespace vela
