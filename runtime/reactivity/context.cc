#include "runtime/reactivity/context.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <utility>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/sources.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

std::expected<ReactiveUpdateScope, ExecutionStatus> ReactiveUpdateScope::Enter(
    ReactiveContext& context) noexcept {
  const auto entered = context.BeginUpdate();
  if (!entered) {
    return std::unexpected(entered.error());
  }
  return ReactiveUpdateScope(context);
}

ReactiveUpdateScope::ReactiveUpdateScope(ReactiveUpdateScope&& other) noexcept
    : context_(std::exchange(other.context_, nullptr)) {}

ReactiveUpdateScope::~ReactiveUpdateScope() {
  if (context_ != nullptr) {
    context_->EndUpdate();
  }
}

ReactiveTaskScope::ReactiveTaskScope(ReactiveContext& context) noexcept
    : context_(&context),
      previous_depth_(std::exchange(context.update_depth_, 0)),
      previous_collector_(std::exchange(context.collector_, nullptr)) {}

ReactiveTaskScope::~ReactiveTaskScope() {
  context_->update_depth_ = previous_depth_;
  context_->collector_ = previous_collector_;
}

std::expected<void, ExecutionStatus> ReactiveContext::BeginUpdate() noexcept {
  if (phase_ != ReactivePhase::Execution) {
    return std::unexpected(ExecutionStatus::ReactiveReadOnly);
  }
  ++update_depth_;
  ++isolate_->native_control().state().reactive_scopes;
  return {};
}

void ReactiveContext::EndUpdate() noexcept {
  --update_depth_;
  if (update_depth_ == 0 && list_journal_ != nullptr) {
    list_journal_->Seal();
  }
  --isolate_->native_control().state().reactive_scopes;
}

std::expected<void, ExecutionStatus> ReactiveContext::CheckWrite() const noexcept {
  if (phase_ != ReactivePhase::Execution) {
    return std::unexpected(ExecutionStatus::ReactiveReadOnly);
  }
  if (update_depth_ == 0) {
    return std::unexpected(ExecutionStatus::ReactiveWriteOutsideUpdate);
  }
  return {};
}

std::expected<ReactiveVersion, ExecutionStatus> ReactiveContext::ObserveSource(
    HeapObject& owner,
    DeclarationId declaration) noexcept {
  if (sources_ == nullptr) {
    auto& heap = isolate_->heap();
    auto* storage = heap.AllocateNative(sizeof(ReactiveSources));
    if (storage == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    sources_ = std::construct_at(static_cast<ReactiveSources*>(storage), heap);
  }
  auto stamp = sources_->Observe(owner, declaration);
  if (stamp && Heap::KindOf(owner) == ObjectKind::ReactiveList) {
    stamp->version = ReactiveList::Version(owner);
  }
  return stamp;
}

std::optional<ReactiveVersion> ReactiveContext::SourceVersion(
    const HeapObject& owner,
    DeclarationId declaration) const noexcept {
  auto stamp = sources_ == nullptr ? std::nullopt : sources_->Find(owner, declaration);
  if (stamp && Heap::KindOf(owner) == ObjectKind::ReactiveList) {
    stamp->version = ReactiveList::Version(owner);
  }
  return stamp;
}

void ReactiveContext::SourceChanged(const HeapObject& owner, DeclarationId declaration) noexcept {
  ++generation_;
  ++validation_epoch_;
  if (sources_ != nullptr && Heap::KindOf(owner) != ObjectKind::ReactiveList) {
    sources_->Advance(owner, declaration);
  }
  if (graph_ != nullptr) {
    graph_->Invalidate(owner, declaration);
  }
}

void ReactiveContext::ForgetSources(const HeapObject& owner) noexcept {
  if (sources_ != nullptr) {
    sources_->Forget(owner);
  }
}

void ReactiveContext::Shutdown() noexcept {
  if (list_journal_ != nullptr) {
    std::destroy_at(list_journal_);
    isolate_->heap().FreeNative(std::exchange(list_journal_, nullptr));
  }
  if (graph_ != nullptr) {
    std::destroy_at(graph_);
    isolate_->heap().FreeNative(std::exchange(graph_, nullptr));
  }
  if (sources_ != nullptr) {
    std::destroy_at(sources_);
    isolate_->heap().FreeNative(std::exchange(sources_, nullptr));
  }
}

std::expected<ReactiveGraph*, ExecutionStatus> ReactiveContext::EnsureGraph() {
  if (graph_ == nullptr) {
    auto* storage = isolate_->heap().AllocateNative(sizeof(ReactiveGraph));
    if (storage == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    graph_ = std::construct_at(static_cast<ReactiveGraph*>(storage), *isolate_);
  }
  return graph_;
}

std::expected<ReactiveListJournal*, ExecutionStatus> ReactiveContext::EnsureListJournal() {
  if (list_journal_ == nullptr) {
    auto* storage = isolate_->heap().AllocateNative(sizeof(ReactiveListJournal));
    if (storage == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    list_journal_ = std::construct_at(static_cast<ReactiveListJournal*>(storage), *isolate_);
  }
  return list_journal_;
}

void ReactiveContext::BeforeSweep() noexcept {
  if (graph_ != nullptr) {
    graph_->BeforeSweep();
  }
}

std::size_t ReactiveContext::source_owner_count() const noexcept {
  return sources_ == nullptr ? 0 : sources_->owner_count();
}

void ReactiveContext::ComputedChanged(const HeapObject& owner) noexcept {
  sources_->Advance(owner, {});
  ++validation_epoch_;
}

ReactiveComputationScope::ReactiveComputationScope(ReactiveContext& context,
                                                   HeapObject& owner) noexcept
    : context_(&context),
      owner_(&owner),
      previous_(std::exchange(context.collector_, &owner)),
      collection_(ReactiveReadScope::Collect(context)) {
  std::ignore = context_->isolate_->heap().SetField(
      owner, static_cast<std::uint32_t>(ComputedStorageField::Evaluating), Value::Boolean(true));
}

ReactiveComputationScope::~ReactiveComputationScope() {
  std::ignore = context_->isolate_->heap().SetField(
      *owner_, static_cast<std::uint32_t>(ComputedStorageField::Evaluating), Value::Boolean(false));
  context_->collector_ = previous_;
}

ReactiveReadScope ReactiveReadScope::Collect(ReactiveContext& context) noexcept {
  return {context, ReactivePhase::Collection};
}

ReactiveReadScope ReactiveReadScope::Commit(ReactiveContext& context) noexcept {
  return {context, ReactivePhase::BindingCommit};
}

ReactiveReadScope::ReactiveReadScope(ReactiveContext& context, ReactivePhase phase) noexcept
    : context_(&context), previous_(std::exchange(context.phase_, phase)) {
  ++context_->isolate_->native_control().state().reactive_scopes;
}

ReactiveReadScope::~ReactiveReadScope() {
  context_->phase_ = previous_;
  --context_->isolate_->native_control().state().reactive_scopes;
}

}  // namespace vela::runtime
