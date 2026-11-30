#pragma once

#include <cstdint>

namespace vela {

enum class JsonReadOperation : std::uint8_t {
  CastArray,
  CastInteger,
  CastString,
  RequireObject,
  RootIndex,
  Index,
  Length,
  Field,
  CodePointLength,
  StringEqual,
  StringNotEqual,
  ScalarEqual,
  ScalarNotEqual,
};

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

}  // namespace vela
