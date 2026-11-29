#include "runtime/native/native_dynamic.h"

#include <array>
#include <bit>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/member.h"
#include "base/reactivity.h"
#include "runtime/dynamic/dynamic_array.h"
#include "runtime/dynamic/dynamic_call.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/dynamic_place.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_program_state.h"
#include "runtime/reactivity/native_fields.h"
#include "runtime/strings/string.h"
#include "runtime/value/callable.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

DeclarationId FieldDeclaration(const ClassLayout& layout, std::uint32_t slot) {
  if (layout.storage() == ClassStorage::Reloadable) {
    return layout.field_declarations()[slot];
  }
  const auto fields = layout.value_fields();
  return fields.empty() ? DeclarationId{} : fields[slot].declaration;
}

template <class Action>
auto InCurrentInstance(NativeExecution& execution, const Action& action) {
  if (auto* dispatch = execution.instance().dispatch()) {
    auto current = NativeInstance::Borrow(dispatch->current_state());
    const NativeInstanceScope scope(execution, current);
    return action();
  }
  return action();
}

const MemberDefinition* FindMember(const NativeInstance& instance,
                                   Value receiver,
                                   std::string_view name,
                                   const TypeConstraint& contract) {
  const auto& members = instance.members();
  return contract.interface != nullptr ? members.Find(contract, name)
                                       : members.Find(receiver, name);
}

std::expected<Value, ExecutionStatus> CreatePlan(NativeExecution& execution,
                                                 Value value,
                                                 std::optional<std::uint32_t> target = std::nullopt,
                                                 Value place = Value::Null()) {
  if (!target) {
    if (const auto resolved = ResolveNativeCallable(execution.instance(), value); !resolved) {
      return std::unexpected(resolved.error());
    }
  }
  return CreateDynamicCallPlan(execution.isolate().heap(), {
                                                               .value = value,
                                                               .method = target,
                                                               .place = place,
                                                           });
}

std::expected<Value, ExecutionStatus> InvokeDynamic(NativeExecution& execution,
                                                    const ResolvedCallable& callable,
                                                    HeapObject& arguments,
                                                    HeapObject* names,
                                                    DynamicCallStyle style,
                                                    Value place = Value::Null()) {
  const auto& instance = execution.instance();
  const auto& signature = instance.call_signature(callable.function);
  const auto bound = BindDynamicArguments(execution.isolate().heap(), signature, callable,
                                          arguments, names, style);
  if (!bound) {
    return std::unexpected(bound.error());
  }
  const auto* object = callable.implicit ? callable.implicit->AsObjectOrNull() : nullptr;
  const auto* layout = object == nullptr ? nullptr : Heap::ClassOf(*object);
  if (!place.IsNull() && layout != nullptr && layout->IsStruct() &&
      (instance.image().function(callable.function).flags & kNativeAsyncFunction) == 0) {
    DynamicStructReceiver receiver{.place = place, .layout = layout};
    const auto descriptor = BindDynamicStructReceiver(receiver);
    return InvokeBoundNativeTarget(execution, callable.function, signature, *bound, arguments,
                                   callable.implicit, &descriptor);
  }
  return InvokeBoundNativeTarget(execution, callable.function, signature, *bound, arguments,
                                 callable.implicit);
}

std::expected<Value, ExecutionStatus> InvokeFunction(NativeExecution& execution,
                                                     Value function,
                                                     HeapObject& arguments,
                                                     HeapObject* names,
                                                     Value place = Value::Null()) {
  const auto callable = ResolveNativeCallable(execution.instance(), function);
  if (!callable) {
    return std::unexpected(callable.error());
  }
  auto origin = NativeInstance::Borrow(*callable->state);
  const NativeInstanceScope scope(execution, origin);
  return InvokeDynamic(execution, callable->target, arguments, names, DynamicCallStyle::Function,
                       place);
}

std::expected<Value, ExecutionStatus> InvokeMemberTarget(NativeExecution& execution,
                                                         std::uint32_t function,
                                                         Value receiver,
                                                         std::span<NativeValue> arguments,
                                                         Value place) {
  const auto* object = receiver.AsObjectOrNull();
  const auto* layout = object == nullptr ? nullptr : Heap::ClassOf(*object);
  if (!place.IsNull() && layout != nullptr && layout->IsStruct()) {
    DynamicStructReceiver location{.place = place, .layout = layout};
    const auto descriptor = BindDynamicStructReceiver(location);
    arguments.front() = {
        .payload = std::bit_cast<std::uintptr_t>(&descriptor),
        .kind = NativeValueKind::StructPlace,
    };
    return InvokeNativeTarget(execution, function, arguments);
  }
  return InvokeNativeTarget(execution, function, arguments);
}

std::expected<Value, ExecutionStatus> ReadMember(NativeExecution& execution,
                                                 const MemberDefinition& member,
                                                 Value receiver,
                                                 Builtin operation,
                                                 Value place = Value::Null()) {
  const auto& instance = execution.instance();
  const auto& layouts = instance.layouts();
  const auto resolving = operation == Builtin::DynamicResolveCall;
  std::expected<Value, ExecutionStatus> value;
  switch (member.kind) {
    case MemberKind::Field: {
      const auto& type = member.type;
      if (!type) {
        std::unreachable();
      }
      auto& object = *receiver.AsObject();
      const auto* layout = Heap::ClassOf(object);
      const auto declaration = FieldDeclaration(*layout, member.target);
      value =
          ReadNativeField(execution, receiver, member.target, declaration, layouts.types.at(*type));
      break;
    }
    case MemberKind::Method: {
      const auto& wrapper = *layouts.classes.at(member.target);
      const auto* const target = wrapper.callable();
      if (resolving && instance.dispatch() == nullptr) {
        const auto selected = ResolveNativeMethod(instance, *target, receiver);
        return selected ? CreatePlan(execution, receiver, selected->target.function, place)
                        : std::unexpected(selected.error());
      }
      const auto callable = AllocateNativeCallable(execution, wrapper, std::span(&receiver, 1));
      if (!callable) {
        return std::unexpected(callable.error());
      }
      const auto captured = Value::Object(*callable);
      return resolving ? CreatePlan(execution, captured, std::nullopt, place)
                       : std::expected<Value, ExecutionStatus>(captured);
    }
    case MemberKind::Property: {
      if (member.target == kInvalidFunctionTarget) {
        return std::unexpected(ExecutionStatus::TypeError);
      }
      std::array arguments{EncodeNativeValue(receiver)};
      value = InvokeMemberTarget(execution, member.target, receiver, arguments, place);
      break;
    }
  }
  return value && resolving ? CreatePlan(execution, *value) : value;
}

struct MemberWrite final {
  Value original;
  Value place;
};

std::expected<Value, ExecutionStatus> WriteMember(NativeExecution& execution,
                                                  Value receiver,
                                                  const MemberDefinition& member,
                                                  const MemberWrite& write) {
  const auto [original, place] = write;
  const auto& instance = execution.instance();
  const auto& types = instance.layouts().types;
  if (member.kind == MemberKind::Field) {
    if (member.is_read_only) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
    const auto& field_type = member.type;
    if (!field_type) {
      std::unreachable();
    }
    const auto& type = types.at(*field_type);
    auto& object = *receiver.AsObject();
    const auto* layout = Heap::ClassOf(object);
    const auto declaration = FieldDeclaration(*layout, member.target);
    const auto stored =
        WriteNativeField(execution, receiver, member.target, declaration, original, type);
    if (stored && !place.IsNull()) {
      const auto committed = WriteDynamicPlace(execution, place, receiver);
      if (!committed) {
        return std::unexpected(committed.error());
      }
    }
    return stored;
  }
  const auto setter = member.setter;
  if (member.kind != MemberKind::Property || !setter) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& type = types.at(instance.call_signature(*setter).parameters.front().type);
  if (!Heap::IsValueOfType(original, type)) {
    return std::unexpected(ExecutionStatus::InvalidCast);
  }
  const auto value = UnboxDynamicValue(original, type);
  std::array input{EncodeNativeValue(receiver), EncodeNativeValue(value)};
  const auto result = InvokeMemberTarget(execution, *setter, receiver, input, place);
  return result ? std::expected<Value, ExecutionStatus>(original) : std::unexpected(result.error());
}

std::expected<Value, ExecutionStatus> MethodCall(NativeExecution& execution,
                                                 Value plan_value,
                                                 HeapObject& arguments,
                                                 HeapObject* names) {
  const auto plan = ReadDynamicCallPlan(plan_value);
  const auto& method = plan.method;
  if (method) {
    const ResolvedCallable target{
        .function = *method,
        .implicit = plan.value,
    };
    return InvokeDynamic(execution, target, arguments, names, DynamicCallStyle::Method, plan.place);
  }
  return InvokeFunction(execution, plan.value, arguments, names, plan.place);
}

std::expected<Value, ExecutionStatus> AccessPlaceMember(NativeExecution& execution,
                                                        Builtin operation,
                                                        std::span<const Value> arguments) {
  return InCurrentInstance(execution, [&] -> std::expected<Value, ExecutionStatus> {
    const auto receiver = ReadDynamicPlace(execution, arguments[0]);
    if (!receiver) {
      return receiver;
    }
    if (receiver->IsNull() && arguments[2].AsBoolean()) {
      return Value::Null();
    }
    const RootRange root(execution.isolate().heap(), &*receiver, 1, std::nullopt);
    const auto* member =
        execution.instance().members().Find(*receiver, arguments[1].AsString()->value());
    if (member == nullptr) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
    const auto place =
        IsMutableDynamicPlace(execution, arguments[0]) ? arguments[0] : Value::Null();
    return ReadMember(execution, *member, *receiver, operation, place);
  });
}

std::expected<Value, ExecutionStatus> PrepareArrayCall(NativeExecution& execution,
                                                       std::span<const Value> arguments) {
  const auto& instance = execution.instance();
  const auto callback_value = arguments.subspan(1).front();
  const auto callback = ResolveNativeCallable(instance, callback_value);
  if (!callback) {
    return std::unexpected(callback.error());
  }
  const auto* signature = Heap::ClassOf(*callback_value.AsObject())->callable_type();
  if (signature == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto plan =
      PrepareDynamicArray(execution.isolate(), arguments, instance.layouts().classes, *signature);
  if (!plan) {
    return std::unexpected(plan.error());
  }
  auto& thunk_object = *plan->thunk;
  execution.isolate().heap().SetNativeEnvironment(
      thunk_object, *instance.state().front().AsObject(),
      Heap::ClassOf(thunk_object)->callable()->function);
  return plan->plan;
}

std::expected<Value, ExecutionStatus> AccessMember(NativeExecution& execution,
                                                   Builtin builtin,
                                                   std::span<const Value> arguments) {
  const auto receiver = arguments.front();
  const auto name = arguments.subspan(1).front();
  if (!name.IsString()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto* member = execution.instance().members().Find(receiver, name.AsString()->value());
  if (member == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return builtin == Builtin::DynamicMemberSet
             ? WriteMember(execution, receiver, *member, {.original = arguments[2], .place = {}})
             : ReadMember(execution, *member, receiver, builtin);
}

}  // namespace

std::expected<Value, ExecutionStatus> ReadNativeField(NativeExecution& execution,
                                                      Value receiver,
                                                      std::uint32_t field,
                                                      DeclarationId declaration,
                                                      const TypeConstraint& type) {
  auto& object = *receiver.AsObject();
  const auto* layout = Heap::ClassOf(object);
  auto& heap = execution.isolate().heap();
  if (layout->storage() == ClassStorage::Reloadable) {
    const auto resolved = layout->FieldIndex(declaration);
    if (!resolved) {
      return std::unexpected(ExecutionStatus::TargetDeleted);
    }
    field = *resolved;
  }
  const auto fields = layout->value_fields();
  const auto reactivity = fields.empty() ? Reactivity::None : fields[field].reactivity;
  const auto read = [&] {
    if (reactivity != Reactivity::None) {
      const std::array arguments{
          receiver,
          Value::Integer(std::bit_cast<std::int64_t>(declaration.value)),
          Value::Integer(field),
      };
      return ExecuteReactiveField(execution,
                                  reactivity == Reactivity::Computed
                                      ? Builtin::ReactiveReadComputedField
                                      : Builtin::ReactiveReadField,
                                  arguments);
    }
    return layout->storage() == ClassStorage::Reloadable
               ? execution.instance().dispatch()->LoadField(execution, object, declaration)
               : heap.ReadValueField(object, field);
  };
  const auto loaded = read();
  if (!loaded) {
    return std::unexpected(loaded.error());
  }
  return BoxDynamicValue(heap, *loaded, type);
}

std::expected<Value, ExecutionStatus> WriteNativeField(NativeExecution& execution,
                                                       Value receiver,
                                                       std::uint32_t field,
                                                       DeclarationId declaration,
                                                       Value original,
                                                       const TypeConstraint& type) {
  if (!Heap::IsValueOfType(original, type)) {
    return std::unexpected(ExecutionStatus::InvalidCast);
  }
  const auto value = UnboxDynamicValue(original, type);
  auto& object = *receiver.AsObject();
  const auto* layout = Heap::ClassOf(object);
  if (layout->storage() == ClassStorage::Reloadable) {
    const auto resolved = layout->FieldIndex(declaration);
    if (!resolved) {
      return std::unexpected(ExecutionStatus::TargetDeleted);
    }
    field = *resolved;
  }
  const auto fields = layout->value_fields();
  const auto reactivity = fields.empty() ? Reactivity::None : fields[field].reactivity;
  if (reactivity == Reactivity::Computed) {
    return std::unexpected(ExecutionStatus::ReactiveReadOnly);
  }
  if (reactivity == Reactivity::Signal) {
    const std::array arguments{
        receiver,
        Value::Integer(std::bit_cast<std::int64_t>(declaration.value)),
        Value::Integer(field),
        value,
    };
    const auto stored = ExecuteReactiveField(execution, Builtin::ReactiveWriteField, arguments);
    return stored ? std::expected<Value, ExecutionStatus>(original)
                  : std::unexpected(stored.error());
  }
  if (layout->storage() == ClassStorage::Reloadable) {
    const auto stored = execution.instance().dispatch()->StoreField(object, declaration, value);
    return stored ? std::expected<Value, ExecutionStatus>(original)
                  : std::unexpected(stored.error());
  }
  execution.isolate().heap().WriteValueField(object, field, value);
  return original;
}

bool IsNativeMutableField(NativeExecution& execution, Value receiver, std::string_view name) {
  return InCurrentInstance(execution, [&] {
    const auto* member = execution.instance().members().Find(receiver, name);
    return member != nullptr && member->kind == MemberKind::Field && !member->is_read_only;
  });
}

std::expected<Value, ExecutionStatus> ReadNativeMember(NativeExecution& execution,
                                                       Value receiver,
                                                       std::string_view name,
                                                       const TypeConstraint& contract,
                                                       Value place) {
  const auto read = [&] -> std::expected<Value, ExecutionStatus> {
    const auto* member = FindMember(execution.instance(), receiver, name, contract);
    return member != nullptr
               ? ReadMember(execution, *member, receiver, Builtin::DynamicMemberGet, place)
               : std::unexpected(ExecutionStatus::InvalidField);
  };
  return InCurrentInstance(execution, read);
}

std::expected<void, ExecutionStatus> WriteNativeMember(NativeExecution& execution,
                                                       Value receiver,
                                                       std::string_view name,
                                                       Value value,
                                                       const TypeConstraint& contract,
                                                       Value place) {
  const auto write = [&] -> std::expected<void, ExecutionStatus> {
    const auto* member = FindMember(execution.instance(), receiver, name, contract);
    if (member == nullptr) {
      return std::unexpected(ExecutionStatus::InvalidField);
    }
    return WriteMember(execution, receiver, *member, {.original = value, .place = place})
        .transform([](Value) {});
  };
  return InCurrentInstance(execution, write);
}

std::expected<Value, ExecutionStatus> ExecuteNativeDynamicCall(NativeExecution& execution,
                                                               Builtin builtin,
                                                               std::span<const Value> arguments) {
  if (builtin >= Builtin::DynamicIndexPlace && builtin <= Builtin::DynamicProjectPlace) {
    return CreateDynamicPlace(execution, builtin, arguments);
  }
  if (builtin == Builtin::DynamicPlaceRead) {
    return ReadDynamicPlace(execution, arguments[0]);
  }
  if (builtin == Builtin::DynamicPlaceWrite) {
    return WriteDynamicPlace(execution, arguments[0], arguments[1]).transform([&] {
      return arguments[1];
    });
  }
  if (builtin == Builtin::DynamicPlaceMemberGet || builtin == Builtin::DynamicPlaceResolveCall) {
    return AccessPlaceMember(execution,
                             builtin == Builtin::DynamicPlaceMemberGet
                                 ? Builtin::DynamicMemberGet
                                 : Builtin::DynamicResolveCall,
                             arguments);
  }
  if (builtin == Builtin::DynamicArrayPrepare) {
    return PrepareArrayCall(execution, arguments);
  }
  if (builtin == Builtin::DynamicArrayInvoke) {
    const auto request = PrepareDynamicArrayInvocation(execution.isolate().heap(), arguments);
    return request ? InvokeFunction(execution, request->callback, *request->arguments, nullptr)
                   : std::unexpected(request.error());
  }
  if (builtin == Builtin::DynamicArrayAppend) {
    return AppendDynamicArrayValue(execution.isolate().heap(), arguments);
  }
  if (builtin >= Builtin::DynamicArrayCallback && builtin < Builtin::DynamicArrayAppend) {
    return ReadDynamicArrayOperation(builtin, arguments);
  }
  const auto first = arguments.front();
  const auto second = arguments.subspan(1).front();
  if (builtin == Builtin::DynamicCall || builtin == Builtin::DynamicMethodCall) {
    const auto names = arguments.subspan(2).front();
    if (!second.IsObject() || !names.IsObject()) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
    return builtin == Builtin::DynamicCall
               ? InvokeFunction(execution, first, *second.AsObject(), names.AsObject())
               : MethodCall(execution, first, *second.AsObject(), names.AsObject());
  }
  return InCurrentInstance(execution, [&] { return AccessMember(execution, builtin, arguments); });
}

}  // namespace vela::runtime
