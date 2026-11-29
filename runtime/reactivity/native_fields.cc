#include "runtime/reactivity/native_fields.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>

#include "base/builtin.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/value_comparison.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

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

}  // namespace

std::expected<Value, ExecutionStatus> ExecuteReactiveField(NativeExecution& execution,
                                                           Builtin operation,
                                                           std::span<const Value> arguments) {
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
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
    const auto cell = ReadField(execution, owner, declaration, slot);
    if (!cell) {
      return std::unexpected(cell.error());
    }
    return ReadComputed(execution, *cell->AsObject());
  }
  if (operation == Builtin::ReactiveReadField) {
    if (context.collector() != nullptr) {
      const auto observed = context.ObserveSource(owner, declaration);
      if (!observed) {
        return std::unexpected(observed.error());
      }
      const auto recorded = RecordReactiveRead(isolate, owner, declaration, *observed,
                                               ReactiveDependencyKind::Signal);
      if (!recorded) {
        return std::unexpected(recorded.error());
      }
    }
    return ReadField(execution, owner, declaration, slot);
  }
  const auto value = arguments[3];
  if (operation == Builtin::ReactiveInitializeField) {
    const auto stored = StoreField(isolate, owner, declaration, slot, value);
    return stored ? std::expected<Value, ExecutionStatus>(Value::Null())
                  : std::unexpected(stored.error());
  }
  const auto permission = context.CheckWrite();
  if (!permission) {
    return std::unexpected(RejectWrite(execution, declaration, permission.error()));
  }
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

}  // namespace vela::runtime
