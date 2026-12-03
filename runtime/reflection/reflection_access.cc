#include "runtime/reflection/reflection_access.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "base/callable.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/reflection.h"
#include "runtime/dynamic/dynamic_call.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/native_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_dynamic.h"
#include "runtime/native/native_global_internal.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_program_state.h"
#include "runtime/reflection/reflection_handle.h"
#include "runtime/reflection/reflection_index.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

using reflection::MemberKind;

constexpr std::size_t kInlineArguments = 8;

std::expected<const NativeReflectionMember*, ExecutionStatus> Resolve(NativeExecution& execution,
                                                                      DeclarationId declaration) {
  const auto index = PrepareReflectionIndex(execution.instance());
  if (!index) {
    return std::unexpected(index.error());
  }
  return (*index)->ResolveMember(declaration);
}

std::expected<void, ExecutionStatus> CheckAccess(const NativeReflectionMember& member) {
  return (member.flags & reflection::kPrivate) != 0
             ? std::expected<void, ExecutionStatus>(
                   std::unexpected(ExecutionStatus::ReflectionAccessDenied))
             : std::expected<void, ExecutionStatus>{};
}

std::expected<void, ExecutionStatus> CheckReceiver(NativeExecution& execution,
                                                   const NativeReflectionMember& member,
                                                   Value receiver) {
  if ((member.flags & reflection::kStatic) != 0 ||
      member.kind == static_cast<std::uint32_t>(MemberKind::Constructor)) {
    return receiver.IsNull() ? std::expected<void, ExecutionStatus>{}
                             : std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& index = *execution.instance().program().reflection;
  return !receiver.IsNull() &&
                 Heap::IsValueOfType(receiver, index.TypeAt(member.declaring_type).constraint)
             ? std::expected<void, ExecutionStatus>{}
             : std::unexpected(ExecutionStatus::InvalidCast);
}

std::expected<std::uint32_t, ExecutionStatus> CallableTarget(NativeExecution& execution,
                                                             const NativeReflectionMember& member,
                                                             Value receiver) {
  const auto& instance = execution.instance();
  if ((member.flags & reflection::kVirtual) == 0) {
    return member.target;
  }
  const auto resolved = ResolveNativeMethod(
      instance, {.function = member.target, .mode = CallableMode::VirtualMethod}, receiver);
  return resolved ? std::expected<std::uint32_t, ExecutionStatus>(resolved->target.function)
                  : std::unexpected(resolved.error());
}

enum class ReflectedAccess : std::uint8_t { Value, Callable };

std::expected<void, ExecutionStatus> ValidateReflectedAccess(NativeExecution& execution,
                                                             const NativeReflectionMember& member,
                                                             Value receiver,
                                                             ReflectedAccess access) {
  const auto kind = static_cast<MemberKind>(member.kind);
  if (access == ReflectedAccess::Value) {
    // 属性由实际选择的访问器检查权限和接收者，保留缺失访问器的错误顺序。
    if (kind == MemberKind::Property) {
      return {};
    }
    if (kind != MemberKind::Field) {
      return std::unexpected(ExecutionStatus::TypeError);
    }
  } else if (!reflection::IsCallable(kind)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (const auto checked = CheckAccess(member); !checked) {
    return std::unexpected(checked.error());
  }
  if (const auto checked = CheckReceiver(execution, member, receiver); !checked) {
    return std::unexpected(checked.error());
  }
  return {};
}

std::expected<std::uint32_t, ExecutionStatus> ValidateCallableTarget(
    NativeExecution& execution,
    const NativeReflectionMember& member,
    Value receiver) {
  if (const auto validated =
          ValidateReflectedAccess(execution, member, receiver, ReflectedAccess::Callable);
      !validated) {
    return std::unexpected(validated.error());
  }
  return CallableTarget(execution, member, receiver);
}

bool HasExactPositionalArguments(const NativeReflectionMember& member,
                                 std::span<const std::string_view> names) {
  const auto parameters = member.parameters.values();
  if (member.kind == static_cast<std::uint32_t>(MemberKind::Constructor) ||
      parameters.size() != names.size() || (!parameters.empty() && parameters.back().IsRest())) {
    return false;
  }
  return std::ranges::all_of(names, [](auto name) { return name.empty(); });
}

std::expected<Value, ExecutionStatus> InvokePositionalMember(NativeExecution& execution,
                                                             const NativeReflectionMember& member,
                                                             Value receiver,
                                                             std::span<const Value> arguments,
                                                             const ReflectionHandle& handle) {
  const auto target = ValidateCallableTarget(execution, member, receiver);
  if (!target) {
    return std::unexpected(target.error());
  }
  const auto parameters = member.parameters.values();
  const auto hidden = (member.flags & reflection::kStatic) == 0 ? 1U : 0U;
  const auto has_defaults = execution.instance().call_signature(*target).HasDefaults();
  const auto presence = has_defaults ? parameters.size() : 0;
  NativeBuffer<NativeValue, kInlineArguments> storage(execution.isolate().heap(),
                                                      hidden + parameters.size() + presence);
  if (!storage.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto encoded = storage.values();
  if (hidden != 0) {
    encoded.front() = EncodeNativeValue(receiver);
  }
  const auto& types = execution.instance().layouts().types;
  // 参数已在调用边界完成快照并保根；进入目标前完成全部类型检查与解箱。
  for (std::uint32_t index = 0; index < parameters.size(); ++index) {
    const auto original = arguments[index];
    const auto& type = types[parameters[index].type];
    if (!Heap::IsValueOfType(original, type)) {
      return std::unexpected(ExecutionStatus::InvalidCast);
    }
    encoded[hidden + index] = EncodeNativeValue(UnboxDynamicValue(original, type));
  }
  std::ranges::fill(encoded.last(presence), EncodeNativeValue(Value::Boolean(true)));
  // 在进入用户代码前记录版本；调用期间的发布会令缓存立即失效。
  handle.CacheCall(execution.instance(), member, receiver, *target);
  return InvokeNativeTarget(execution, *target, encoded);
}

template <class ReadArgument>
std::expected<Value, ExecutionStatus> InvokeArgumentSnapshot(NativeExecution& execution,
                                                             const NativeReflectionMember& member,
                                                             Value receiver,
                                                             std::size_t count,
                                                             const ReflectionHandle& handle,
                                                             const ReadArgument& read) {
  auto& heap = execution.isolate().heap();
  NativeBuffer<Value, kInlineArguments> storage(heap, count);
  NativeBuffer<std::string_view, kInlineArguments> name_storage(heap, count);
  if (!storage.IsAllocated() || !name_storage.IsAllocated()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto values = storage.values();
  const auto names = name_storage.values();
  for (std::size_t index = 0; index < count; ++index) {
    const auto [value, name] = read(index);
    std::string_view text;
    if (!name.IsNull()) {
      text = name.AsString()->value();
      if (text.empty()) {
        return std::unexpected(ExecutionStatus::TypeError);
      }
    }
    values[index] = value;
    names[index] = text;
  }
  // 解码只借用调用方已保根的记录，不分配；GC 注册可能立即扫描，必须先填完快照。
  const RootRange roots(heap, values.data(), values.size(), std::nullopt);
  return HasExactPositionalArguments(member, names)
             ? InvokePositionalMember(execution, member, receiver, values, handle)
             : InvokeReflectedMember(execution, member, receiver, values, names);
}

}  // namespace

std::expected<Value, ExecutionStatus> InvokeScriptReflectedMember(
    NativeExecution& execution,
    const NativeReflectionMember& member,
    Value receiver,
    HeapObject& arguments,
    const ReflectionHandle& handle) {
  return InvokeArgumentSnapshot(
      execution, member, receiver, *Heap::ArrayLength(arguments), handle, [&](std::size_t index) {
        const auto& argument = *execution.isolate()
                                    .heap()
                                    .GetElement(arguments, static_cast<std::uint32_t>(index))
                                    ->AsObject();
        return std::pair{Heap::LoadField(argument, 0), Heap::LoadField(argument, 1)};
      });
}

std::expected<Value, ExecutionStatus> InvokeScriptReflectedMember(
    NativeExecution& execution,
    const NativeReflectionMember& member,
    Value receiver,
    std::span<const NativeValue> arguments,
    const ReflectionHandle& handle) {
  return InvokeArgumentSnapshot(execution, member, receiver, arguments.size() / 2, handle,
                                [&](std::size_t index) {
                                  const auto offset = index * 2;
                                  return std::pair{DecodeNativeValue(arguments[offset]),
                                                   DecodeNativeValue(arguments[offset + 1])};
                                });
}

std::expected<Value, ExecutionStatus> InvokeReflectedMember(
    NativeExecution& execution,
    const NativeReflectionMember& member,
    Value receiver,
    std::span<const Value> values,
    std::span<const std::string_view> names) {
  const auto target = ValidateCallableTarget(execution, member, receiver);
  if (!target) {
    return std::unexpected(target.error());
  }
  const auto constructor = member.kind == static_cast<std::uint32_t>(MemberKind::Constructor);
  if (constructor && std::ranges::any_of(names, [](auto name) { return name.empty(); })) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& instance = execution.instance();
  const auto prepared = instance.program().reflection->Signature(member);
  if (!prepared) {
    return std::unexpected(prepared.error());
  }
  const auto& signature = **prepared;
  const auto bound = BindDynamicArguments(signature, names, DynamicCallStyle::Method);
  if (!bound) {
    return std::unexpected(bound.error());
  }
  const auto hidden = !constructor && (member.flags & reflection::kStatic) == 0 ? 1U : 0U;
  // 普通构造工厂的 presence 参数独立于逻辑签名；省略不等于显式 null。
  return InvokeBoundNativeTarget(
      execution, *target, signature, *bound, values,
      hidden != 0 ? std::optional(receiver) : std::nullopt,
      constructor ? NativeArgumentPresence::Included : NativeArgumentPresence::Absent);
}

std::expected<Value, ExecutionStatus> InvokeReflectedMember(
    NativeExecution& execution,
    DeclarationId declaration,
    Value receiver,
    std::span<const Value> values,
    std::span<const std::string_view> names) {
  auto& heap = execution.isolate().heap();
  const RootRange receiver_root(heap, &receiver, 1, std::nullopt);
  const RootRange arguments_root(heap, values.data(), values.size(), std::nullopt);
  const auto resolved = Resolve(execution, declaration);
  return resolved ? InvokeReflectedMember(execution, **resolved, receiver, values, names)
                  : std::unexpected(resolved.error());
}

std::expected<Value, ExecutionStatus> ReadReflectedMember(NativeExecution& execution,
                                                          DeclarationId declaration,
                                                          Value receiver) {
  auto& heap = execution.isolate().heap();
  const RootRange root(heap, &receiver, 1, std::nullopt);
  const auto resolved = Resolve(execution, declaration);
  return resolved ? ReadReflectedMember(execution, **resolved, receiver)
                  : std::unexpected(resolved.error());
}

std::expected<Value, ExecutionStatus> ReadReflectedMember(NativeExecution& execution,
                                                          const NativeReflectionMember& member,
                                                          Value receiver) {
  if (const auto validated =
          ValidateReflectedAccess(execution, member, receiver, ReflectedAccess::Value);
      !validated) {
    return std::unexpected(validated.error());
  }
  if (member.kind == static_cast<std::uint32_t>(MemberKind::Property)) {
    const auto getter =
        execution.instance().program().reflection->ResolveAccessor(member, MemberKind::Getter);
    return getter ? InvokeReflectedMember(execution, **getter, receiver, {}, {})
                  : std::unexpected(getter.error());
  }
  auto& instance = execution.instance();
  const auto& type = instance.layouts().types[member.type];
  if ((member.flags & reflection::kStatic) == 0) {
    return ReadNativeField(execution, receiver, member.target, member.declaration, type);
  }
  auto* dispatch = instance.dispatch();
  std::expected<Value, ExecutionStatus> value;
  if (dispatch != nullptr) {
    value = dispatch->LoadGlobal(execution, member.declaration,
                                 instance.program().global_cache(member.target));
  } else {
    auto& program = instance.program();
    value = program.global_state(member.target) == NativeProgramState::GlobalState::Ready
                ? std::expected<Value, ExecutionStatus>(Heap::ValueSlots(
                      *program.values[NativeProgramState::kGlobals].AsObject())[member.target])
                : instance.InitializeGlobal(execution, member.target);
  }
  if (!value) {
    return value;
  }
  return BoxDynamicValue(execution.isolate().heap(), *value, type);
}

std::expected<void, ExecutionStatus> WriteReflectedMember(NativeExecution& execution,
                                                          DeclarationId declaration,
                                                          Value receiver,
                                                          Value original) {
  auto& heap = execution.isolate().heap();
  const std::array inputs{receiver, original};
  const RootRange roots(heap, inputs.data(), inputs.size(), std::nullopt);
  const auto resolved = Resolve(execution, declaration);
  return resolved ? WriteReflectedMember(execution, **resolved, receiver, original)
                  : std::unexpected(resolved.error());
}

std::expected<void, ExecutionStatus> WriteReflectedMember(NativeExecution& execution,
                                                          const NativeReflectionMember& member,
                                                          Value receiver,
                                                          Value original) {
  if (const auto validated =
          ValidateReflectedAccess(execution, member, receiver, ReflectedAccess::Value);
      !validated) {
    return std::unexpected(validated.error());
  }
  if ((member.flags & reflection::kConstant) != 0) {
    return std::unexpected(ExecutionStatus::ReflectionAccessDenied);
  }
  if (member.kind == static_cast<std::uint32_t>(MemberKind::Property)) {
    const auto setter =
        execution.instance().program().reflection->ResolveAccessor(member, MemberKind::Setter);
    if (!setter) {
      return std::unexpected(setter.error());
    }
    const std::array values{original};
    const std::array<std::string_view, 1> names{};
    return InvokeReflectedMember(execution, **setter, receiver, values, names).transform([](Value) {
    });
  }
  auto& instance = execution.instance();
  const auto& type = instance.layouts().types[member.type];
  auto* dispatch = instance.dispatch();
  if ((member.flags & reflection::kStatic) != 0) {
    if (!Heap::IsValueOfType(original, type)) {
      return std::unexpected(ExecutionStatus::InvalidCast);
    }
    const auto value = UnboxDynamicValue(original, type);
    if (dispatch != nullptr) {
      return dispatch->StoreGlobal(member.declaration, value,
                                   instance.program().global_cache(member.target));
    }
    auto& program = instance.program();
    auto& storage = *program.values[NativeProgramState::kGlobals].AsObject();
    internal::StoreNativeGlobal(execution.isolate().heap(), storage, member.target,
                                program.global_state(member.target), value);
    return {};
  }
  return WriteNativeField(execution, receiver, member.target, member.declaration, original, type)
      .transform([](Value) {});
}

std::expected<Value, ExecutionStatus> ReadReflectedEnumMember(NativeExecution& execution,
                                                              DeclarationId declaration) {
  const auto resolved = Resolve(execution, declaration);
  if (!resolved) {
    return std::unexpected(resolved.error());
  }
  return ReadReflectedEnumMember(execution, **resolved);
}

std::expected<Value, ExecutionStatus> ReadReflectedEnumMember(
    NativeExecution& execution,
    const NativeReflectionMember& member) {
  if (member.kind != static_cast<std::uint32_t>(MemberKind::EnumMember)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return BoxDynamicValue(execution.isolate().heap(), Value::Integer(member.target),
                         execution.instance().layouts().types[member.type]);
}

}  // namespace vela::runtime
