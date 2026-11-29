#include "runtime/native/dynamic_place.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/dynamic/dynamic_value.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_dynamic.h"
#include "runtime/native/native_instance.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

bool IsStruct(Value value) noexcept {
  const auto* object = value.AsObjectOrNull();
  const auto* layout = object == nullptr ? nullptr : Heap::ClassOf(*object);
  return layout != nullptr && layout->IsStruct();
}

std::expected<Value, ExecutionStatus> Receiver(NativeExecution& execution,
                                               std::span<const Value> slots) {
  const auto owner = slots[0];
  const auto parent = slots[2];
  if (parent.IsNull()) {
    return owner;
  }
  const auto current = ReadDynamicPlace(execution, parent);
  if (!current) {
    return current;
  }
  if (!IsStruct(*current) ||
      Heap::ClassOf(*current->AsObject()) != Heap::ClassOf(*owner.AsObject())) {
    return std::unexpected(ExecutionStatus::InvalidCast);
  }
  return current;
}

std::uint8_t ReadStruct(NativeExecution* execution, void* context, std::byte* output) noexcept {
  const auto& receiver = *static_cast<DynamicStructReceiver*>(context);
  const auto value = ReadDynamicPlace(*execution, receiver.place);
  if (!value) {
    return ToNativeStatus(value.error());
  }
  if (!IsStruct(*value) || Heap::ClassOf(*value->AsObject()) != receiver.layout) {
    return ToNativeStatus(ExecutionStatus::InvalidCast);
  }
  const auto& shape = receiver.layout->value_layout();
  const auto storage = std::span(output, shape.size());
  std::uint32_t index = 0;
  for (const auto& slot : shape.slots()) {
    StoreInlineSlot(slot.kind, storage.subspan(slot.offset),
                    Heap::LoadField(*value->AsObject(), index++));
  }
  return ToNativeStatus(ExecutionStatus::Returned);
}

std::uint8_t WriteStruct(NativeExecution* execution, void* context, std::byte* input) noexcept {
  const auto& receiver = *static_cast<DynamicStructReceiver*>(context);
  auto& heap = execution->isolate().heap();
  const auto& layout = *receiver.layout;
  const auto& shape = layout.value_layout();
  constexpr std::size_t kInlineFields = 8;
  NativeBuffer<Value, kInlineFields> retained(heap, layout.field_count());
  if (!retained.IsAllocated()) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  const auto fields = retained.values();
  const auto storage = std::span<const std::byte>(input, shape.size());
  std::size_t index = 0;
  for (const auto& slot : shape.slots()) {
    fields[index++] = LoadInlineSlot(slot.kind, storage.subspan(slot.offset));
  }
  const RootRange roots(heap, fields.data(), fields.size(), std::nullopt);
  auto* box = heap.AllocateInstance(layout, fields);
  if (box == nullptr) {
    return ToNativeStatus(ExecutionStatus::OutOfMemory);
  }
  const auto stored = WriteDynamicPlace(*execution, receiver.place, Value::Object(box));
  return ToNativeStatus(stored ? ExecutionStatus::Returned : stored.error());
}

}  // namespace

std::expected<Value, ExecutionStatus> CreateDynamicPlace(NativeExecution& execution,
                                                         Builtin operation,
                                                         std::span<const Value> arguments) {
  auto& heap = execution.isolate().heap();
  std::array retained{
      arguments[0],
      arguments[1],
      Value::Null(),
      Value::Boolean(operation == Builtin::DynamicIndexPlace),
  };
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  if (operation == Builtin::DynamicProjectPlace) {
    const auto receiver = ReadDynamicPlace(execution, retained[0]);
    if (!receiver) {
      return receiver;
    }
    retained[2] = IsStruct(*receiver) && IsMutableDynamicPlace(execution, retained[0])
                      ? retained[0]
                      : Value::Null();
    retained[0] = *receiver;
    heap.WriteRootBarrier(retained);
  }
  auto* place = heap.AllocateValueSlots(retained.size());
  if (place == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  for (std::uint32_t index = 0; index < retained.size(); ++index) {
    heap.SetValueSlot(*place, index, retained[index]);
  }
  return Value::Object(place);
}

bool IsMutableDynamicPlace(NativeExecution& execution, Value place) {
  const auto slots = Heap::ValueSlots(*place.AsObject());
  return slots[3].AsBoolean() ||
         IsNativeMutableField(execution, slots[0], slots[1].AsString()->value());
}

std::expected<Value, ExecutionStatus> ReadDynamicPlace(NativeExecution& execution, Value place) {
  auto& heap = execution.isolate().heap();
  const RootRange root(heap, &place, 1, std::nullopt);
  const auto slots = Heap::ValueSlots(*place.AsObject());
  const auto receiver = Receiver(execution, slots);
  if (!receiver) {
    return receiver;
  }
  const RootRange receiver_root(heap, &*receiver, 1, std::nullopt);
  const auto key = slots[1];
  if (!slots[3].AsBoolean()) {
    return ReadNativeMember(execution, *receiver, key.AsString()->value(), {}, slots[2]);
  }
  const std::array arguments{*receiver, key};
  return ExecuteDynamicValue(Builtin::DynamicIndexRead, arguments, execution.isolate());
}

std::expected<void, ExecutionStatus> WriteDynamicPlace(NativeExecution& execution,
                                                       Value place,
                                                       Value value) {
  auto& heap = execution.isolate().heap();
  const std::array retained{place, value};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  const auto slots = Heap::ValueSlots(*place.AsObject());
  const auto receiver = Receiver(execution, slots);
  if (!receiver) {
    return std::unexpected(receiver.error());
  }
  const RootRange receiver_root(heap, &*receiver, 1, std::nullopt);
  const auto key = slots[1];
  if (!slots[3].AsBoolean()) {
    return WriteNativeMember(execution, *receiver, key.AsString()->value(), value, {}, slots[2]);
  }
  const std::array arguments{*receiver, key, value};
  return ExecuteDynamicValue(Builtin::DynamicIndexWrite, arguments, execution.isolate())
      .transform([](Value) {});
}

NativeStructPlace BindDynamicStructReceiver(DynamicStructReceiver& receiver) noexcept {
  return {.read = ReadStruct, .write = WriteStruct, .context = &receiver};
}

}  // namespace vela::runtime
