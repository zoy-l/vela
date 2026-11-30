#include "runtime/reactivity/binding.h"

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/reactivity/binding_storage.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

using reactive_internal::Store;

ReactiveBindingState::ReactiveBindingState(Isolate& owner,
                                           Value retained,
                                           ReactiveBindingCallbacks actions,
                                           ReactiveBindingKind binding_kind,
                                           ReactiveListCommit apply_list)
    : isolate(&owner),
      subscription(retained),
      callbacks(std::move(actions)),
      kind(binding_kind),
      list_commit(std::move(apply_list)) {
  root.Attach(owner.heap(), &subscription, 1);
}

void ReactiveBindingState::Retain() noexcept {
  ++references;
}

void ReactiveBindingState::Release() noexcept {
  if (--references == 0) {
    auto& heap = isolate->heap();
    std::destroy_at(this);
    heap.FreeNative(this);
  }
}

const ClassLayout& ReactiveContext::binding_layout() {
  if (binding_layout_ == nullptr) {
    constexpr auto kFields = static_cast<std::uint32_t>(WatchStorageField::Count);
    std::array<std::uint32_t, kFields> references{};
    for (std::uint32_t index = 0; index < kFields; ++index) {
      references[index] = index;
    }
    binding_layout_ = isolate_->CreateClassLayout(kFields, references);
  }
  return *binding_layout_;
}

std::expected<ReactiveReadBinding, ExecutionStatus> ReactiveReadBinding::Subscribe(
    Isolate& isolate,
    Value read,
    ReactiveBindingCallbacks callbacks,
    ReactiveBindingKind kind) {
  return Create(isolate, read, std::move(callbacks), kind, {});
}

std::expected<ReactiveReadBinding, ExecutionStatus> ReactiveReadBinding::SubscribeList(
    Isolate& isolate,
    Value read,
    ReactiveListBindingCallbacks callbacks) {
  auto commit = std::move(callbacks.commit);
  return Create(isolate, read,
                {
                    .commit = {},
                    .effect = std::move(callbacks.effect),
                    .cleanup = std::move(callbacks.cleanup),
                },
                ReactiveBindingKind::List, std::move(commit));
}

std::expected<ReactiveReadBinding, ExecutionStatus> ReactiveReadBinding::Create(
    Isolate& isolate,
    Value read,
    ReactiveBindingCallbacks callbacks,
    ReactiveBindingKind kind,
    ReactiveListCommit list_commit) {
  const auto* callable = read.AsObjectOrNull();
  const auto* layout = callable == nullptr ? nullptr : Heap::ClassOf(*callable);
  if (layout == nullptr || layout->callable() == nullptr || (!callbacks.commit && !list_commit)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto ready = isolate.native_control().Poll();
  if (ready != ExecutionStatus::Returned) {
    return std::unexpected(ready);
  }
  const NativeInitializationScope initialization(isolate.native_control());
  auto& heap = isolate.heap();
  std::array retained{read, Value::Null(), Value::Null()};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  auto& context = isolate.reactivity();
  const auto graph = context.EnsureGraph();
  if (!graph) {
    return std::unexpected(graph.error());
  }
  auto* subscription = heap.AllocateInstance(context.binding_layout());
  if (subscription == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  retained[1] = Value::Object(subscription);
  heap.WriteRootBarrier(std::span(retained).subspan(1, 1));
  auto* computation = heap.AllocateInstance(context.computation_layout());
  if (computation == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  retained[2] = Value::Object(computation);
  heap.WriteRootBarrier(std::span(retained).last(1));
  Store(heap, *subscription, WatchStorageField::Computation, retained[2]);
  Store(heap, *computation, ComputedStorageField::Function, read);
  const auto observed = context.ObserveComputationSource(*computation);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  auto* memory = heap.AllocateNative(sizeof(ReactiveBindingState));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* state = std::construct_at(static_cast<ReactiveBindingState*>(memory), isolate, retained[1],
                                  std::move(callbacks), kind, std::move(list_commit));
  const auto activated = (*graph)->ActivateBinding(*computation, *subscription, *state);
  if (!activated) {
    state->Release();
    return std::unexpected(activated.error());
  }
  return ReactiveReadBinding(*state);
}

ReactiveReadBinding::~ReactiveReadBinding() {
  Dispose();
}

ReactiveReadBinding::ReactiveReadBinding(ReactiveReadBinding&& other) noexcept
    : state_(std::exchange(other.state_, nullptr)) {}

bool ReactiveReadBinding::IsDisposed() const noexcept {
  return state_ == nullptr || !state_->active;
}

std::expected<void, ExecutionStatus> ReactiveReadBinding::Rebind(Value read) {
  if (IsDisposed()) {
    return std::unexpected(ExecutionStatus::InvalidEntry);
  }
  auto& isolate = *state_->isolate;
  auto& context = isolate.reactivity();
  if (context.phase() != ReactivePhase::Execution) {
    return std::unexpected(ExecutionStatus::ReactiveReadOnly);
  }
  const auto* callable = read.AsObjectOrNull();
  const auto* layout = callable == nullptr ? nullptr : Heap::ClassOf(*callable);
  if (layout == nullptr || layout->callable() == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto ready = isolate.native_control().Poll();
  if (ready != ExecutionStatus::Returned) {
    return std::unexpected(ready);
  }
  context.graph()->Rebind(*state_->subscription.AsObject(), read);
  return {};
}

void ReactiveReadBinding::Dispose() noexcept {
  auto* state = std::exchange(state_, nullptr);
  if (state == nullptr) {
    return;
  }
  if (state->active) {
    state->isolate->reactivity().graph()->Dispose(*state->subscription.AsObject());
  }
  state->root.Detach();
  state->Release();
}

}  // namespace vela::runtime
