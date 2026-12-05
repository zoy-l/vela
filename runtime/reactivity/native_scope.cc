#include "runtime/reactivity/native_scope.h"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using reactive_internal::Read;
using reactive_internal::Store;
using Scope = ReactiveScopeField;

enum class Entry : std::uint8_t { Owner, Previous, Next, Resource, Kind, Count };
enum class ResourceKind : std::uint8_t { Child, Subscription, Cleanup };

bool IsClosed(const HeapObject& scope) noexcept {
  return !Read(scope, Scope::Closed).IsNull();
}

std::expected<HeapObject*, ExecutionStatus> AttachEntry(Isolate& isolate,
                                                        HeapObject& scope,
                                                        Value resource,
                                                        ResourceKind kind) {
  if (IsClosed(scope)) {
    return std::unexpected(ExecutionStatus::ReactiveScopeInactive);
  }
  auto& heap = isolate.heap();
  const std::array retained{Value::Object(&scope), resource};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  auto* entry = heap.AllocateInstance(isolate.reactivity().scope_entry_layout());
  if (entry == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  Store(heap, *entry, Entry::Owner, retained.front());
  Store(heap, *entry, Entry::Resource, resource);
  Store(heap, *entry, Entry::Kind, Value::Integer(static_cast<std::uint8_t>(kind)));
  const auto first = Read(scope, Scope::FirstEntry);
  Store(heap, *entry, Entry::Next, first);
  const auto value = Value::Object(entry);
  if (auto* next = first.AsObjectOrNull()) {
    Store(heap, *next, Entry::Previous, value);
  }
  Store(heap, scope, Scope::FirstEntry, value);
  return entry;
}

void UnlinkEntry(Heap& heap, HeapObject& entry) noexcept {
  const auto previous = Read(entry, Entry::Previous);
  const auto next = Read(entry, Entry::Next);
  if (auto* preceding = previous.AsObjectOrNull()) {
    Store(heap, *preceding, Entry::Next, next);
  } else {
    Store(heap, *Read(entry, Entry::Owner).AsObject(), Scope::FirstEntry, next);
  }
  if (auto* following = next.AsObjectOrNull()) {
    Store(heap, *following, Entry::Previous, previous);
  }
  Store(heap, entry, Entry::Owner, Value::Null());
  Store(heap, entry, Entry::Previous, Value::Null());
  Store(heap, entry, Entry::Next, Value::Null());
  Store(heap, entry, Entry::Resource, Value::Null());
}

void MarkClosed(Heap& heap, HeapObject& scope) noexcept {
  Store(heap, scope, Scope::Closed, Value::Boolean(true));
}

HeapObject* FinishScope(Heap& heap, HeapObject& scope) noexcept {
  auto* link = Read(scope, Scope::ParentEntry).AsObjectOrNull();
  if (link == nullptr) {
    return nullptr;
  }
  auto* parent = Read(*link, Entry::Owner).AsObject();
  Store(heap, scope, Scope::ParentEntry, Value::Null());
  UnlinkEntry(heap, *link);
  return parent;
}

void RecordFirstScopeFailure(NativeExecution& execution,
                             ExecutionStatus status,
                             ExecutionStatus& first_status,
                             Value& rooted_exception) noexcept {
  const auto exception = execution.TakeException();
  if (first_status == ExecutionStatus::Returned) {
    first_status = status;
    rooted_exception = exception;
    execution.isolate().heap().WriteRootBarrier(std::span(&rooted_exception, 1));
  }
}

std::expected<Value, ExecutionStatus> DrainScope(NativeExecution& execution, HeapObject& root) {
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  std::array retained{Value::Object(&root), Value::Null(), Value::Null()};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  auto& cleanup = retained[1];
  auto& exception = retained.back();
  auto failure = ExecutionStatus::Returned;
  auto* scope = &root;
  while (scope != nullptr) {
    auto* entry = Read(*scope, Scope::FirstEntry).AsObjectOrNull();
    if (entry == nullptr) {
      scope = FinishScope(heap, *scope);
      continue;
    }
    const auto resource = Read(*entry, Entry::Resource);
    switch (static_cast<ResourceKind>(Read(*entry, Entry::Kind).AsInteger())) {
      case ResourceKind::Child:
        scope = resource.AsObject();
        MarkClosed(heap, *scope);
        break;
      case ResourceKind::Subscription:
        isolate.reactivity().graph()->Dispose(*resource.AsObject());
        break;
      case ResourceKind::Cleanup: {
        cleanup = resource;
        heap.WriteRootBarrier(std::span(&cleanup, 1));
        UnlinkEntry(heap, *entry);
        const auto result = InvokeNativeCallable(execution, cleanup);
        cleanup = Value::Null();
        if (!result) {
          RecordFirstScopeFailure(execution, result.error(), failure, exception);
        }
        break;
      }
    }
  }
  if (failure != ExecutionStatus::Returned) {
    return std::unexpected(execution.RestoreFailure(failure, exception));
  }
  return Value::Null();
}

}  // namespace

const ClassLayout& ReactiveContext::scope_entry_layout() {
  return GetOrCreateLayout(scope_entry_layout_, [&] {
    constexpr std::array<std::uint32_t, 4> references{
        static_cast<std::uint32_t>(Entry::Owner),
        static_cast<std::uint32_t>(Entry::Previous),
        static_cast<std::uint32_t>(Entry::Next),
        static_cast<std::uint32_t>(Entry::Resource),
    };
    return isolate_->CreateClassLayout(static_cast<std::uint32_t>(Entry::Count), references);
  });
}

std::expected<Value, ExecutionStatus> CreateReactiveScope(NativeExecution& execution,
                                                          Value initialize,
                                                          std::uint32_t layout) {
  auto& isolate = execution.isolate();
  const NativeInitializationScope transaction(isolate.native_control());
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  std::array retained{initialize, Value::Null(), Value::Null()};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  auto& scope_value = retained[1];
  auto& exception = retained.back();
  auto* scope = heap.AllocateInstance(*execution.instance().layouts().classes.at(layout));
  if (scope == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  scope_value = Value::Object(scope);
  heap.WriteRootBarrier(std::span(&scope_value, 1));
  if (auto* parent = context.current_scope()) {
    const auto link = AttachEntry(isolate, *parent, scope_value, ResourceKind::Child);
    if (!link) {
      return std::unexpected(link.error());
    }
    Store(heap, *scope, Scope::ParentEntry, Value::Object(*link));
  }
  auto failure = ExecutionStatus::Returned;
  {
    const ReactiveScopeFrame frame(context, scope);
    const auto result = InvokeNativeCallable(execution, initialize);
    if (result) {
      Store(heap, *scope, Scope::Value, *result);
      return scope_value;
    }
    RecordFirstScopeFailure(execution, result.error(), failure, exception);
  }
  if (auto rolled_back = DisposeReactiveScope(execution, *scope); !rolled_back) {
    static_cast<void>(execution.TakeException());
  }
  return std::unexpected(execution.RestoreFailure(failure, exception));
}

Value ReactiveScopeValue(const HeapObject& scope) noexcept {
  return Read(scope, Scope::Value);
}

std::expected<Value, ExecutionStatus> DisposeReactiveScope(NativeExecution& execution,
                                                           HeapObject& scope) {
  if (IsClosed(scope)) {
    return Value::Null();
  }
  auto& isolate = execution.isolate();
  auto& heap = isolate.heap();
  MarkClosed(heap, scope);
  static_cast<void>(FinishScope(heap, scope));
  // 销毁回调不继承调用者的生命周期所有者。
  const ReactiveScopeFrame frame(isolate.reactivity(), nullptr);
  return DrainScope(execution, scope);
}

std::expected<Value, ExecutionStatus> RegisterReactiveDisposal(Isolate& isolate,
                                                               HeapObject* scope,
                                                               Value action) {
  if (scope == nullptr) {
    return std::unexpected(ExecutionStatus::ReactiveScopeInactive);
  }
  return AttachEntry(isolate, *scope, action, ResourceKind::Cleanup).transform([](HeapObject*) {
    return Value::Null();
  });
}

std::expected<void, ExecutionStatus> AttachReactiveSubscription(Isolate& isolate,
                                                                HeapObject& subscription) {
  auto* scope = isolate.reactivity().current_scope();
  if (scope == nullptr) {
    return {};
  }
  const auto link =
      AttachEntry(isolate, *scope, Value::Object(&subscription), ResourceKind::Subscription);
  if (!link) {
    return std::unexpected(link.error());
  }
  Store(isolate.heap(), subscription, WatchStorageField::ScopeEntry, Value::Object(*link));
  return {};
}

void UnlinkReactiveSubscription(Heap& heap, const HeapObject& subscription) noexcept {
  if (auto* link = Read(subscription, WatchStorageField::ScopeEntry).AsObjectOrNull()) {
    UnlinkEntry(heap, *link);
  }
}

Value ReactiveSubscriptionScope(const HeapObject& subscription) noexcept {
  const auto* link = Read(subscription, WatchStorageField::ScopeEntry).AsObjectOrNull();
  return link == nullptr ? Value::Null() : Read(*link, Entry::Owner);
}

}  // namespace vela::runtime
