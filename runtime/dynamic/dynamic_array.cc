#include "runtime/dynamic/dynamic_array.h"
#include <optional>

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <tuple>
#include <utility>

#include "base/array_algorithm.h"
#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/list.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

using OperationResult = std::expected<void, ExecutionStatus>;

constexpr std::size_t kReceiver = 0;
constexpr std::size_t kCallback = 1;
constexpr std::size_t kArguments = 2;
constexpr std::size_t kOutput = 3;
constexpr std::size_t kAlgorithm = 4;
constexpr std::size_t kThunk = 5;
constexpr std::size_t kSlotCount = 6;

std::expected<std::int64_t, ExecutionStatus> ComparatorSign(Value value) {
  if (value.IsInteger()) {
    const auto number = value.AsInteger();
    return static_cast<std::int64_t>(number > 0) - static_cast<std::int64_t>(number < 0);
  }
  if (value.IsDouble()) {
    const auto number = value.AsDouble();
    return static_cast<std::int64_t>(number > 0) - static_cast<std::int64_t>(number < 0);
  }
  return std::unexpected(ExecutionStatus::TypeError);
}

OperationResult CheckCallback(const TypeSignature& callback,
                              ArrayAlgorithm algorithm,
                              Value receiver,
                              const TypeConstraint& accumulator) {
  const auto* layout = Heap::TypeOf(receiver).array;
  const auto element = layout->value_type();
  const TypeConstraint integer{.kind = ValueKind::Integer};
  const auto array = Heap::TypeOf(receiver);
  auto arguments = std::array{element, integer, array, accumulator};
  std::size_t count = 3;
  if (algorithm == ArrayAlgorithm::Sort) {
    arguments.at(1) = element;
    count = 2;
  }
  if (algorithm == ArrayAlgorithm::Reduce) {
    arguments = {accumulator, element, integer, array};
    count = arguments.size();
  }
  if (callback.parameters.size() > count) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  for (std::size_t index = 0; index < callback.parameters.size(); ++index) {
    const auto& parameter = callback.parameters.at(index);
    const auto& actual = arguments.at(index);
    if (parameter.optional || parameter.rest ||
        (!actual.IsDynamic() && !actual.IsSubtypeOf(parameter.type))) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
  }
  if (algorithm == ArrayAlgorithm::ForEach) {
    return {};
  }
  if (!callback.result) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto result = *callback.result;
  if (algorithm == ArrayAlgorithm::Map) {
    return {};
  }
  if (algorithm == ArrayAlgorithm::Sort) {
    if (result.IsNever() || (!result.nullable && (result.kind == ValueKind::Integer ||
                                                  result.kind == ValueKind::Double))) {
      return {};
    }
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto expected = algorithm == ArrayAlgorithm::Reduce
                            ? accumulator
                            : TypeConstraint{.kind = ValueKind::Boolean};
  return result.IsDynamic() || result.IsSubtypeOf(expected)
             ? OperationResult{}
             : std::unexpected(ExecutionStatus::TypeError);
}

std::expected<HeapObject*, ExecutionStatus> AllocateOutput(Isolate& isolate,
                                                           TypeConstraint type,
                                                           std::uint32_t length) {
  if (type.nominal != nullptr && type.nominal->IsEnum()) {
    type.kind = ValueKind::Integer;
  }
  const auto* layout = type.IsDynamic() ? &isolate.dynamic_array_layout()
                                        : isolate.CreateArrayLayout({.element = type});
  auto* output = isolate.heap().AllocateArray(*layout, length);
  return output == nullptr ? std::expected<HeapObject*, ExecutionStatus>{std::unexpected(
                                 ExecutionStatus::OutOfMemory)}
                           : output;
}

std::expected<TypeConstraint, ExecutionStatus> AccumulatorType(Value initial,
                                                               ArrayAlgorithm algorithm,
                                                               const TypeSignature& callback) {
  if (algorithm != ArrayAlgorithm::Reduce || !initial.IsNull()) {
    return Heap::TypeOf(initial);
  }
  const auto result = callback.result;
  if (!result) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto type = callback.parameters.empty() ? *result : callback.parameters.front().type;
  if (!Heap::IsValueOfType(initial, type)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return type;
}

OperationResult InitializeArguments(Isolate& isolate, HeapObject& plan, std::uint32_t count) {
  auto& heap = isolate.heap();
  const auto* values = &isolate.dynamic_array_layout();
  auto* arguments = heap.AllocateArray(*values, count);
  if (arguments == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  heap.SetValueSlot(plan, kArguments, Value::Object(arguments));
  return {};
}

OperationResult InitializeOutput(Isolate& isolate,
                                 HeapObject& plan,
                                 const TypeSignature& signature,
                                 ArrayAlgorithm algorithm,
                                 std::uint32_t length,
                                 const TypeConstraint& accumulator) {
  std::optional<TypeConstraint> type;
  if (algorithm == ArrayAlgorithm::Filter) {
    const auto receiver = Heap::ValueSlots(plan)[kReceiver];
    const auto* layout = Heap::TypeOf(receiver).array;
    auto selected = layout->value_type();
    const auto narrowed = signature.narrowed_parameter;
    if (narrowed && (selected.IsDynamic() || narrowed->IsSubtypeOf(selected))) {
      selected = *narrowed;
    }
    type = selected;
  } else if (algorithm == ArrayAlgorithm::Map) {
    type = signature.result;
  } else if (algorithm == ArrayAlgorithm::Reduce) {
    type = accumulator;
  }
  if (!type) {
    return {};
  }
  const auto count = algorithm == ArrayAlgorithm::Map ? length : 0;
  const auto output = AllocateOutput(isolate, *type, count);
  if (!output) {
    return std::unexpected(output.error());
  }
  isolate.heap().SetValueSlot(plan, kOutput, Value::Object(*output));
  return {};
}

}  // namespace

std::expected<DynamicArrayPreparation, ExecutionStatus> PrepareDynamicArray(
    Isolate& isolate,
    std::span<const Value> input,
    std::span<ClassLayout* const> classes,
    const TypeSignature& callback_type) {
  const auto receiver = input.front();
  const auto callback = input.subspan(1).front();
  const auto initial = input.subspan(2).front();
  const auto selector = input.subspan(3).front();
  const auto wrapper = input.subspan(4).front();
  const auto decoded = DecodeOperation<ArrayAlgorithm::Find>(selector);
  if (!receiver.IsObject() || !decoded) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto length = Heap::KindOf(*receiver.AsObject()) == ObjectKind::ReactiveList
                          ? ReactiveList::Length(isolate, *receiver.AsObject())
                          : Heap::ArrayLength(*receiver.AsObject()).transform_error(ArrayExecutionStatus);
  if (!length) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto* closure = classes.subspan(static_cast<std::size_t>(wrapper.AsInteger())).front();
  const auto algorithm = *decoded;
  const auto type = AccumulatorType(initial, algorithm, callback_type);
  if (!type) {
    return std::unexpected(type.error());
  }
  const auto accumulator = *type;
  if (auto checked = CheckCallback(callback_type, algorithm, receiver, accumulator); !checked) {
    return std::unexpected(checked.error());
  }
  auto& heap = isolate.heap();
  auto* plan = heap.AllocateValueSlots(kSlotCount);
  if (plan == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto owner = Value::Object(plan);
  const RootRange root(heap, &owner, 1, std::nullopt);
  heap.SetValueSlot(*plan, kReceiver, receiver);
  heap.SetValueSlot(*plan, kCallback, callback);
  heap.SetValueSlot(*plan, kAlgorithm, selector);
  const auto count = static_cast<std::uint32_t>(callback_type.parameters.size());
  if (auto initialized = InitializeArguments(isolate, *plan, count); !initialized) {
    return std::unexpected(initialized.error());
  }
  if (auto initialized =
          InitializeOutput(isolate, *plan, callback_type, algorithm, *length, accumulator);
      !initialized) {
    return std::unexpected(initialized.error());
  }
  const auto context = Value::Object(plan);
  auto* thunk = heap.AllocateInstance(*closure, std::span(&context, 1));
  if (thunk == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  heap.SetValueSlot(*plan, kThunk, Value::Object(thunk));
  return DynamicArrayPreparation{.plan = owner, .thunk = thunk};
}

std::expected<DynamicArrayInvocation, ExecutionStatus> PrepareDynamicArrayInvocation(
    Heap& heap,
    std::span<const Value> input) {
  const auto slots = Heap::ValueSlots(*input.front().AsObject());
  const auto algorithm = static_cast<ArrayAlgorithm>(slots.subspan(kAlgorithm).front().AsInteger());
  const auto callback = slots.subspan(kCallback).front();
  const auto* source = Heap::TypeOf(slots[kReceiver]).array;
  auto& arguments = *slots.subspan(kArguments).front().AsObject();
  const auto count = *Heap::ArrayLength(arguments);
  for (std::uint32_t index = 0; index < count; ++index) {
    auto value = input.subspan(index + 1).front();
    const bool element = algorithm == ArrayAlgorithm::Sort ||
                         index == (algorithm == ArrayAlgorithm::Reduce ? 1U : 0U);
    if (element) {
      const auto boxed = BoxDynamicValue(heap, value, source->element);
      if (!boxed) {
        return std::unexpected(boxed.error());
      }
      value = *boxed;
    }
    std::ignore = heap.SetElement(arguments, index, value);
  }
  return DynamicArrayInvocation{
      .callback = callback,
      .arguments = &arguments,
  };
}

std::expected<Value, ExecutionStatus> ReadDynamicArrayOperation(Builtin builtin,
                                                                std::span<const Value> input) {
  const auto slots = Heap::ValueSlots(*input.front().AsObject());
  if (builtin == Builtin::DynamicArrayCallback || builtin == Builtin::DynamicArrayOutput) {
    return slots.subspan(builtin == Builtin::DynamicArrayCallback ? kThunk : kOutput).front();
  }
  const auto value = input.subspan(1).front();
  const auto algorithm = static_cast<ArrayAlgorithm>(slots.subspan(kAlgorithm).front().AsInteger());
  if (algorithm == ArrayAlgorithm::Sort) {
    const auto result = ComparatorSign(value);
    if (!result) {
      return std::unexpected(result.error());
    }
    return Value::Integer(*result);
  }
  if (algorithm == ArrayAlgorithm::Reduce) {
    const auto type = Heap::ArrayTypeOf(*slots.subspan(kOutput).front().AsObject())->value_type();
    if (!Heap::IsValueOfType(value, type)) {
      return std::unexpected(ExecutionStatus::InvalidCast);
    }
    return value;
  }
  if (algorithm != ArrayAlgorithm::Map && algorithm != ArrayAlgorithm::ForEach &&
      !value.IsBoolean()) {
    return std::unexpected(ExecutionStatus::InvalidCast);
  }
  return value;
}

std::expected<Value, ExecutionStatus> AppendDynamicArrayValue(Heap& heap,
                                                              std::span<const Value> input) {
  const auto slots = Heap::ValueSlots(*input.front().AsObject());
  auto& output = *slots[kOutput].AsObject();
  const auto* source = Heap::TypeOf(slots[kReceiver]).array;
  auto value = input[1];
  if (source->element.IsDynamic()) {
    value = UnboxDynamicValue(value, Heap::ArrayTypeOf(output)->element);
  }
  const auto appended = heap.PushArray(output, value);
  return appended ? std::expected<Value, ExecutionStatus>{Value::Null()}
                  : std::unexpected(ArrayExecutionStatus(appended.error()));
}

}  // namespace vela::runtime
