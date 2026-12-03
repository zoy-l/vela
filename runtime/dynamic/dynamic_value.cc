#include "runtime/dynamic/dynamic_value.h"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/integer_arithmetic.h"
#include "base/opcode.h"
#include "runtime/collections/byte_operations.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/library/builtins.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/native_list.h"
#include "runtime/regexp/regexp.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

using Result = std::expected<Value, ExecutionStatus>;

// 动态数值操作复用静态整数算术的检查与错误类别。
struct NumericOperands final {
  Value left;
  Value right;
};

std::expected<Value, ExecutionStatus> IntegerArithmetic(Opcode opcode,
                                                        std::int64_t left,
                                                        std::int64_t right) noexcept {
  const auto result = EvaluateIntegerArithmetic(opcode, left, right);
  if (!result) {
    return std::unexpected(result.error());
  }
  return Value::Integer(*result);
}

std::expected<Value, ExecutionStatus> IntegerOperation(Opcode opcode,
                                                       NumericOperands operands) noexcept {
  const auto& [left_value, right_value] = operands;
  if (!left_value.IsInteger() || !right_value.IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto left = left_value.AsInteger();
  const auto right = right_value.AsInteger();
  bool result = false;
  switch (opcode) {
    case Opcode::LessInt:
      result = left < right;
      break;
    case Opcode::LessEqualInt:
      result = left <= right;
      break;
    case Opcode::GreaterInt:
      result = left > right;
      break;
    case Opcode::GreaterEqualInt:
      result = left >= right;
      break;
    default:
      return IntegerArithmetic(opcode, left, right);
  }
  return Value::Boolean(result);
}

std::expected<Value, ExecutionStatus> DoubleOperation(Opcode opcode,
                                                      NumericOperands operands) noexcept {
  const auto& [left_value, right_value] = operands;
  if (!left_value.IsDouble() || !right_value.IsDouble()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const double left = left_value.AsDouble();
  const double right = right_value.AsDouble();
  switch (opcode) {
    case Opcode::AddDouble:
      return Value::Double(left + right);
    case Opcode::SubDouble:
      return Value::Double(left - right);
    case Opcode::MulDouble:
      return Value::Double(left * right);
    case Opcode::DivDouble:
      if (right == 0.0) {
        return std::unexpected(ExecutionStatus::DivisionByZero);
      }
      return Value::Double(left / right);
    case Opcode::LessDouble:
      return Value::Boolean(left < right);
    case Opcode::LessEqualDouble:
      return Value::Boolean(left <= right);
    case Opcode::GreaterDouble:
      return Value::Boolean(left > right);
    case Opcode::GreaterEqualDouble:
      return Value::Boolean(left >= right);
    default:
      std::unreachable();
  }
}

Result Equality(Opcode operation, NumericOperands operands) {
  const auto& [left, right] = operands;
  if (!left.IsNull() && !right.IsNull()) {
    if (left.kind() != right.kind()) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
    const auto has_identity_comparison = [](const HeapObject& object) {
      const auto* layout = Heap::ClassOf(object);
      return Heap::KindOf(object) != ObjectKind::MutableString &&
             (layout == nullptr || layout->callable() == nullptr);
    };
    if (left.IsObject() && (!has_identity_comparison(*left.AsObject()) ||
                            !has_identity_comparison(*right.AsObject()))) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
  }
  const auto equal = IsEqualValue(left, right);
  return Value::Boolean(operation == Opcode::EqualInt ? equal : !equal);
}

Result Binary(std::span<const Value> arguments, Heap& heap) {
  const auto selector = arguments.front();
  const auto decoded = DecodeOperation<Opcode::Return>(selector);
  if (!decoded) {
    return std::unexpected(decoded.error());
  }
  const auto operation = *decoded;
  const auto left = arguments.subspan(1).front();
  const auto right = arguments.subspan(2).front();
  if (operation == Opcode::EqualInt || operation == Opcode::NotEqualInt) {
    return Equality(operation, {.left = left, .right = right});
  }
  if (operation == Opcode::AddInt && (left.IsString() || right.IsString())) {
    return ConcatenateValues(heap, left, right);
  }
  std::optional<Opcode> floating;
  switch (operation) {
    case Opcode::AddInt:
      floating = Opcode::AddDouble;
      break;
    case Opcode::SubInt:
      floating = Opcode::SubDouble;
      break;
    case Opcode::MulInt:
      floating = Opcode::MulDouble;
      break;
    case Opcode::DivInt:
      floating = Opcode::DivDouble;
      break;
    case Opcode::LessInt:
      floating = Opcode::LessDouble;
      break;
    case Opcode::LessEqualInt:
      floating = Opcode::LessEqualDouble;
      break;
    case Opcode::GreaterInt:
      floating = Opcode::GreaterDouble;
      break;
    case Opcode::GreaterEqualInt:
      floating = Opcode::GreaterEqualDouble;
      break;
    case Opcode::ModInt:
    case Opcode::BitAndInt:
    case Opcode::BitOrInt:
    case Opcode::BitXorInt:
    case Opcode::ShiftLeftInt:
    case Opcode::ShiftRightInt:
    case Opcode::ShiftUnsignedRightInt:
      break;
    default:
      return std::unexpected(ExecutionStatus::TypeError);
  }
  const NumericOperands operands{.left = left, .right = right};
  return left.IsDouble() && right.IsDouble() && floating ? DoubleOperation(*floating, operands)
                                                         : IntegerOperation(operation, operands);
}

Result ArrayIndex(Builtin builtin, std::span<const Value> arguments, Heap& heap) {
  const auto receiver = arguments.front();
  const auto index = arguments.subspan(1).front();
  if (!index.IsInteger()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& object = *receiver.AsObject();
  const auto& layout = *Heap::ArrayTypeOf(object);
  if (builtin == Builtin::DynamicIndexWrite) {
    const auto original = arguments.subspan(2).front();
    if (!Heap::IsValueOfType(original, layout.value_type())) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
    const auto value = UnboxDynamicValue(original, layout.element);
    const auto written = WriteIndex(heap, object, index.AsInteger(), value);
    return written ? Result(original) : std::unexpected(written.error());
  }
  const auto value = ReadIndex(heap, object, index.AsInteger());
  return value ? BoxDynamicValue(heap, *value, layout.element) : value;
}

Result Index(Builtin builtin, std::span<const Value> arguments, Heap& heap) {
  const auto receiver = arguments.front();
  if (builtin == Builtin::DynamicIndexRead && receiver.IsString()) {
    return ExecuteBuiltin(Builtin::StringIndex, arguments, heap);
  }
  if (!receiver.IsObject()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto kind = Heap::KindOf(*receiver.AsObject());
  if (kind == ObjectKind::ByteArray) {
    const auto writing = builtin == Builtin::DynamicIndexWrite;
    const auto value = ExecuteByteBuiltin(
        writing ? Builtin::ByteArraySetIndex : Builtin::ByteArrayGetIndex, arguments, heap);
    return value && writing ? Result(arguments.subspan(2).front()) : value;
  }
  if (kind == ObjectKind::RegExpMatch && builtin == Builtin::DynamicIndexRead) {
    const auto value = ExecuteRegExpBuiltin(Builtin::RegExpMatchGroup, arguments, heap);
    return value ? Result(*value) : std::unexpected(value.error().status);
  }
  return kind == ObjectKind::Array ? ArrayIndex(builtin, arguments, heap)
                                   : std::unexpected(ExecutionStatus::TypeError);
}

}  // namespace

std::expected<Value, ExecutionStatus> ExecuteDynamicValue(Builtin builtin,
                                                          std::span<const Value> arguments,
                                                          Isolate& isolate) {
  auto& heap = isolate.heap();
  const RootRange roots(heap, arguments.data(), arguments.size(), std::nullopt);
  const auto receiver = arguments.front();
  if ((builtin == Builtin::DynamicIndexRead || builtin == Builtin::DynamicIndexWrite) &&
      receiver.IsObject() && Heap::KindOf(*receiver.AsObject()) == ObjectKind::ReactiveList) {
    const auto& layout = *Heap::TypeOf(receiver).array;
    if (builtin == Builtin::DynamicIndexRead) {
      const auto result = ExecuteReactiveListBuiltin(isolate, Builtin::ReactiveListGet, arguments);
      return result ? BoxDynamicValue(heap, *result, layout.element) : result;
    }
    const auto permission = ReactiveList::CheckWrite(isolate, *receiver.AsObject());
    if (!permission) {
      return std::unexpected(permission.error());
    }
    const auto original = arguments[2];
    if (!Heap::IsValueOfType(original, layout.value_type())) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
    const std::array stored{receiver, arguments[1], UnboxDynamicValue(original, layout.element)};
    const auto result = ExecuteReactiveListBuiltin(isolate, Builtin::ReactiveListSet, stored);
    return result ? Result(original) : result;
  }
  if (builtin == Builtin::DynamicBinary) {
    return Binary(arguments, heap);
  }
  if (builtin == Builtin::DynamicNegate) {
    const auto operand = arguments.front();
    if (operand.IsInteger()) {
      return IntegerArithmetic(Opcode::SubInt, 0, operand.AsInteger());
    }
    return operand.IsDouble() ? Result(Value::Double(-operand.AsDouble()))
                              : std::unexpected(ExecutionStatus::TypeError);
  }
  return Index(builtin, arguments, heap);
}

}  // namespace vela::runtime
