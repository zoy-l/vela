#include "runtime/reactivity/native_fields.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "base/builtin.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

ExecutionStatus RejectWrite(NativeExecution& execution,
                            DeclarationId declaration,
                            ExecutionStatus status) {
  if (declaration == DeclarationId{}) {
    return status;
  }
  const auto& image = execution.instance().image();
  const auto declarations = image.declarations.values();
  const auto field =
      std::ranges::find(declarations, declaration, &NativeDeclarationDescription::identity);
  if (field == declarations.end()) {
    return status;
  }
  auto name = std::string(field->name.text());
  if (const auto owner =
          std::ranges::find(declarations, field->owner, &NativeDeclarationDescription::identity);
      owner != declarations.end()) {
    name = std::string(owner->name.text()) + '.' + name;
  }
  auto message = "signal field '" + name + "' is already initialized; ";
  message += status == ExecutionStatus::ReactiveReadOnly
                 ? "writes are forbidden during reactive collection or readonly binding commit"
                 : "subsequent writes require Reactive.update";
  for (const auto& owner : image.classes.values()) {
    const auto fields = owner.fields.values();
    const auto found = std::ranges::find(fields, declaration, &NativeFieldDescription::declaration);
    if (found == fields.end() || (found->flags & kNativeFieldHasDefault) == 0) {
      continue;
    }
    const auto location = found->default_location;
    message += "; default declared at ";
    message += image.source_paths.values()[location.source_id].text();
    message += ':' + std::to_string(location.line) + ':' + std::to_string(location.column);
    break;
  }
  return execution.HandleFailure(status, message);
}

std::expected<Value, ExecutionStatus> ReadField(NativeExecution& execution,
                                                HeapObject& owner,
                                                DeclarationId declaration,
                                                std::uint32_t slot) {
  auto& isolate = execution.isolate();
  if (Heap::ClassOf(owner)->storage() == ClassStorage::Reloadable) {
    return isolate.native_dispatch().LoadField(execution, owner, declaration);
  }
  return isolate.heap().ReadValueField(owner, slot);
}

std::expected<void, ExecutionStatus> StoreField(Isolate& isolate,
                                                HeapObject& owner,
                                                DeclarationId declaration,
                                                std::uint32_t slot,
                                                Value value) {
  if (Heap::ClassOf(owner)->storage() == ClassStorage::Reloadable) {
    return isolate.native_dispatch().StoreField(owner, declaration, value);
  }
  isolate.heap().WriteValueField(owner, slot, value);
  return {};
}

std::expected<Value, ExecutionStatus> ReadComputedField(NativeExecution& execution,
                                                        HeapObject& owner,
                                                        DeclarationId declaration,
                                                        std::uint32_t slot) {
  const auto cell = ReadField(execution, owner, declaration, slot);
  return cell ? ReadComputed(execution, *cell->AsObject()) : std::unexpected(cell.error());
}

std::expected<Value, ExecutionStatus> ReadSignalField(NativeExecution& execution,
                                                      HeapObject& owner,
                                                      DeclarationId declaration,
                                                      std::uint32_t slot) {
  auto& isolate = execution.isolate();
  const auto recorded = RecordReactiveSignalRead(isolate, owner, declaration);
  if (!recorded) {
    return std::unexpected(recorded.error());
  }
  return ReadField(execution, owner, declaration, slot);
}

std::expected<Value, ExecutionStatus> StorePermittedSignalField(NativeExecution& execution,
                                                                HeapObject& owner,
                                                                DeclarationId declaration,
                                                                std::uint32_t slot,
                                                                Value value) {
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  const auto previous = ReadField(execution, owner, declaration, slot);
  if (!previous) {
    return std::unexpected(previous.error());
  }
  const bool changed = !IsSameReactiveValue(*previous, value);
  const auto stored = StoreField(isolate, owner, declaration, slot, value);
  if (!stored) {
    return std::unexpected(stored.error());
  }
  if (changed) {
    context.SourceChanged(owner, declaration);
  }
  return Value::Null();
}

std::expected<Value, ExecutionStatus> WriteSignalField(NativeExecution& execution,
                                                       HeapObject& owner,
                                                       DeclarationId declaration,
                                                       std::uint32_t slot,
                                                       Value value) {
  const auto permission = execution.isolate().reactivity().CheckWrite();
  if (!permission) {
    return std::unexpected(RejectWrite(execution, declaration, permission.error()));
  }
  return StorePermittedSignalField(execution, owner, declaration, slot, value);
}

// 迁移、值类型快照和拒写诊断可以分配；只在这些路径发布独立根区间。
[[clang::noinline]] std::uint8_t WriteRetainedSignalField(
    NativeExecution& execution,
    HeapObject& owner,
    DeclarationId declaration,
    std::uint32_t slot,
    Value value,
    std::expected<void, ExecutionStatus> permission) {
  const std::array retained{Value::Object(&owner), value};
  const RootRange root(execution.isolate().heap(), retained.data(), retained.size(), std::nullopt);
  if (!permission) {
    return ToNativeStatus(RejectWrite(execution, declaration, permission.error()));
  }
  const auto stored = StorePermittedSignalField(execution, owner, declaration, slot, value);
  return ToNativeStatus(stored ? ExecutionStatus::Returned : stored.error());
}

}  // namespace

extern "C" std::uint8_t vela_native_v1_try_read_computed(NativeExecution* execution,
                                                         HeapObject* cell,
                                                         NativeValue* result) noexcept {
  const auto cached = TryReadCachedComputed(*execution, *cell);
  if (!cached) {
    return 0;
  }
  *result = EncodeNativeValue(*cached);
  return 1;
}

extern "C" std::uint8_t vela_native_v1_read_computed(NativeExecution* execution,
                                                     HeapObject* cell,
                                                     NativeValue* result) {
  return internal::StoreNativeResult(result, ReadComputed(*execution, *cell));
}

extern "C" std::uint8_t vela_native_v1_read_computed_field(NativeExecution* execution,
                                                           HeapObject* owner,
                                                           std::uint64_t declaration,
                                                           std::uint32_t slot,
                                                           NativeValue* result) {
  const auto retained = Value::Object(owner);
  const RootRange root(execution->isolate().heap(), &retained, 1, std::nullopt);
  return internal::StoreNativeResult(
      result, ReadComputedField(*execution, *owner, {.value = declaration}, slot));
}

extern "C" std::uint8_t vela_native_v1_read_signal_field(NativeExecution* execution,
                                                         HeapObject* owner,
                                                         std::uint64_t declaration,
                                                         std::uint32_t slot,
                                                         NativeValue* result) {
  const auto retained = Value::Object(owner);
  const RootRange root(execution->isolate().heap(), &retained, 1, std::nullopt);
  return internal::StoreNativeResult(
      result, ReadSignalField(*execution, *owner, {.value = declaration}, slot));
}

extern "C" std::uint8_t vela_native_v1_try_read_signal_field(NativeExecution* execution,
                                                             HeapObject* owner,
                                                             std::uint64_t declaration,
                                                             std::uint32_t slot,
                                                             NativeValue* result) noexcept {
  const auto value = TryReadFixedSignal(*execution, *owner, {.value = declaration}, slot);
  if (!value) {
    return 0;
  }
  *result = EncodeNativeValue(*value);
  return 1;
}

extern "C" std::uint8_t vela_native_v1_write_signal_field(NativeExecution* execution,
                                                          HeapObject* owner,
                                                          std::uint64_t declaration,
                                                          std::uint32_t slot,
                                                          const NativeValue* value) {
  const auto input = DecodeNativeValue(*value);
  const auto& layout = *Heap::ClassOf(*owner);
  const auto fields = layout.value_fields();
  auto& isolate = execution->isolate();
  auto& context = isolate.reactivity();
  const auto permission = context.CheckWrite();
  if (layout.storage() == ClassStorage::Inline &&
      (fields.empty() || fields[slot].layout == nullptr) && permission) {
    const auto physical = fields.empty() ? slot : fields[slot].offset;
    const auto previous = Heap::LoadField(*owner, physical);
    const bool changed = !IsSameReactiveValue(previous, input);
    // 即使响应式相等也写入真实载荷，保留 NaN 位模式和等值引用替换。
    std::ignore = isolate.heap().SetField(*owner, physical, input);
    if (changed) {
      context.SourceChanged(*owner, {.value = declaration});
    }
    return ToNativeStatus(ExecutionStatus::Returned);
  }
  return WriteRetainedSignalField(*execution, *owner, {.value = declaration}, slot, input,
                                  permission);
}

extern "C" std::uint8_t vela_native_v1_write_inline_double_signal(NativeExecution* execution,
                                                                  HeapObject* owner,
                                                                  std::uint64_t declaration,
                                                                  InlineSignalSlot physical_slot,
                                                                  double input) {
  auto& context = execution->isolate().reactivity();
  const auto permission = context.CheckWrite();
  const DeclarationId field{.value = declaration};
  if (!permission) {
    return ToNativeStatus(RejectWrite(*execution, field, permission.error()));
  }
  // 封闭类的 IR 提供物理槽。旧标签参与比较，写入 double 不发布 GC 边。
  const auto storage = InlineObjectFieldStorage(*owner);
  const auto count = Heap::ClassOf(*owner)->field_count();
  const auto slot = std::to_underlying(physical_slot);
  const auto previous = FieldStorage::Load(storage, count, slot);
  const auto value = Value::Double(input);
  FieldStorage::Store(storage, count, slot, value);
  if (!IsSameReactiveValue(previous, value)) {
    context.SourceChanged(*owner, field);
  }
  return ToNativeStatus(ExecutionStatus::Returned);
}

std::expected<Value, ExecutionStatus> ExecuteReactiveField(NativeExecution& execution,
                                                           Builtin operation,
                                                           std::span<const Value> arguments) {
  auto& isolate = execution.isolate();
  const RootRange roots(isolate.heap(), arguments.data(), arguments.size(), std::nullopt);
  auto& owner = *arguments[0].AsObject();
  if (operation == Builtin::ReactiveReadComputed) {
    return ReadComputed(execution, owner);
  }
  const DeclarationId declaration{.value = std::bit_cast<std::uint64_t>(arguments[1].AsInteger())};
  const auto slot = static_cast<std::uint32_t>(arguments[2].AsInteger());
  if (operation == Builtin::ReactiveReadStorageField) {
    return ReadField(execution, owner, declaration, slot);
  }
  if (operation == Builtin::ReactiveReadComputedField) {
    return ReadComputedField(execution, owner, declaration, slot);
  }
  if (operation == Builtin::ReactiveReadField) {
    return ReadSignalField(execution, owner, declaration, slot);
  }
  const auto value = arguments[3];
  if (operation == Builtin::ReactiveInitializeField) {
    const auto stored = StoreField(isolate, owner, declaration, slot, value);
    return stored ? std::expected<Value, ExecutionStatus>(Value::Null())
                  : std::unexpected(stored.error());
  }
  return WriteSignalField(execution, owner, declaration, slot, value);
}

}  // namespace vela::runtime
