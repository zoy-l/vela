#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <expected>
#include <utility>

#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

// 分配 API 的空指针表示 OOM；在值边界统一转换为显式错误。
[[nodiscard]] std::expected<Value, ExecutionStatus> AllocatedValue(HeapObject* object) noexcept;
[[nodiscard]] std::expected<Value, ExecutionStatus> AllocatedValue(StringObject* string) noexcept;
// 调用方已确认对象属于枚举，序号由字段 0 的整型存储定义。
[[nodiscard]] std::int64_t EnumOrdinal(const HeapObject& object) noexcept;

// 私有 SDK 操作号必须属于声明为从零连续编号的枚举区间。
template <auto Last>
[[nodiscard]] std::expected<decltype(Last), ExecutionStatus> DecodeOperation(Value value) noexcept {
  if (!value.IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto number = value.AsInteger();
  if (number < 0 || number > static_cast<std::int64_t>(Last)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return static_cast<decltype(Last)>(number);
}

namespace internal {

enum class ValueEquality : std::uint8_t { Language, SameValueZero, Reactive };

// 对象递归留在实现文件；标量分派在调用点展开，避免逐字段经过通用擦除调用。
[[nodiscard]] bool IsEqualObject(const HeapObject& left,
                                 const HeapObject& right,
                                 ValueEquality equality) noexcept;

[[nodiscard]] inline bool IsEqualValue(Value left, Value right, ValueEquality equality) noexcept {
  const auto kind = left.kind();
  if (kind != right.kind()) {
    return false;
  }
  switch (kind) {
    case ValueKind::Null:
      return true;
    case ValueKind::Boolean:
      return left.AsBoolean() == right.AsBoolean();
    case ValueKind::Integer:
      return left.AsInteger() == right.AsInteger();
    case ValueKind::Double: {
      const auto first = left.AsDouble();
      const auto second = right.AsDouble();
      if (equality == ValueEquality::Reactive) {
        return std::bit_cast<std::uint64_t>(first) == std::bit_cast<std::uint64_t>(second) ||
               (std::isnan(first) && std::isnan(second));
      }
      return first == second ||
             (equality == ValueEquality::SameValueZero && std::isnan(first) && std::isnan(second));
    }
    case ValueKind::String:
      return IsEqualString(*left.AsString(), *right.AsString());
    case ValueKind::Object:
      return IsEqualObject(*left.AsObject(), *right.AsObject(), equality);
  }
  std::unreachable();
}

}  // namespace internal

[[nodiscard]] inline bool IsEqualValue(Value left, Value right) noexcept {
  return internal::IsEqualValue(left, right, internal::ValueEquality::Language);
}
[[nodiscard]] bool IsEqualObject(const HeapObject& left, const HeapObject& right) noexcept;
// 数组 includes 与集合键共用 SameValueZero；普通语言相等仍不匹配 NaN。
[[nodiscard]] inline bool IsSameValueZero(Value left, Value right) noexcept {
  return internal::IsEqualValue(left, right, internal::ValueEquality::SameValueZero);
}
// 变化比较匹配 NaN，保留其他浮点值的位模式与普通对象身份。
[[nodiscard]] inline bool IsSameReactiveValue(Value left, Value right) noexcept {
  return internal::IsEqualValue(left, right, internal::ValueEquality::Reactive);
}
[[nodiscard]] std::expected<Value, ExecutionStatus> ConcatenateValues(Heap& heap,
                                                                      Value left,
                                                                      Value right);
[[nodiscard]] std::expected<Value, ExecutionStatus> ReadIndex(Heap& heap,
                                                              HeapObject& object,
                                                              std::int64_t index);
[[nodiscard]] std::expected<void, ExecutionStatus> WriteIndex(Heap& heap,
                                                              HeapObject& object,
                                                              std::int64_t index,
                                                              Value value);
[[nodiscard]] std::expected<Value, ExecutionStatus> BindValueType(
    Value value,
    const TypeConstraint& type) noexcept;
[[nodiscard]] std::expected<Value, ExecutionStatus> CheckFuturePayload(
    Value value,
    const TypeConstraint& type) noexcept;

[[nodiscard]] std::expected<Value, ExecutionStatus> BoxDynamicValue(Heap& heap,
                                                                    Value value,
                                                                    const TypeConstraint& type);
// 调用方已验证值满足 type；仅将非空枚举装箱值转换为其存储表示。
[[nodiscard]] Value UnboxDynamicValue(Value value, const TypeConstraint& type) noexcept;

}  // namespace vela::runtime
