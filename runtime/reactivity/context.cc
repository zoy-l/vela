#include "runtime/reactivity/context.h"

#include <array>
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
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

ReactiveScopeFrame::ReactiveScopeFrame(ReactiveContext& context, HeapObject* owner) noexcept
    : context_(&context), previous_(std::exchange(context.current_scope_, owner)) {}

ReactiveScopeFrame::~ReactiveScopeFrame() {
  context_->current_scope_ = previous_;
}

ReactiveTaskScope::ReactiveTaskScope(ReactiveContext& context) noexcept
    : context_(&context),
      untrack_(context, nullptr),
      owner_(context, nullptr),
      previous_depth_(std::exchange(context.update_depth_, 0)) {}

ReactiveTaskScope::~ReactiveTaskScope() {
  context_->update_depth_ = previous_depth_;
}

std::expected<ReactiveSourceRecord*, ExecutionStatus> ReactiveContext::ObserveSource(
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
  return sources_->Observe(owner, declaration);
}

std::expected<ReactiveSourceRecord*, ExecutionStatus> ReactiveContext::ObserveComputationSource(
    HeapObject& computation) noexcept {
  using reactive_internal::DecodePointer;
  auto* cached = DecodePointer<ReactiveSourceRecord>(
      reactive_internal::Read(computation, ComputedStorageField::SourceRecord));
  if (cached != nullptr) {
    return cached;
  }
  const auto observed = ObserveSource(computation, {});
  if (!observed) {
    return std::unexpected(observed.error());
  }
  auto* source = *observed;
  // 源记录在 owner 寿命内稳定，弱索引在其拥有者释放前退休该记录。
  reactive_internal::Store(isolate_->heap(), computation, ComputedStorageField::SourceRecord,
                           reactive_internal::EncodePointer(source));
  return source;
}

std::optional<ReactiveVersion> ReactiveContext::SourceVersion(
    const HeapObject& owner,
    DeclarationId declaration) const noexcept {
  return sources_ == nullptr ? std::nullopt : sources_->Find(owner, declaration);
}

void ReactiveContext::SourceChanged(const HeapObject& owner, DeclarationId declaration) noexcept {
  ++validation_epoch_;
  auto* source = sources_ == nullptr ? nullptr : sources_->FindSource(owner, declaration);
  if (source == nullptr) {
    return;
  }
  // 列表版本保存在 backing 的日志状态中。
  if (Heap::KindOf(owner) != ObjectKind::ReactiveList) {
    ++source->stamp.version;
  }
  if (graph_ != nullptr) {
    graph_->Invalidate(*source);
  }
}

void ReactiveContext::ForgetSources(const HeapObject& owner) noexcept {
  if (sources_ != nullptr) {
    sources_->Forget(owner);
  }
}

HeapObject* ReactiveContext::AllocateSignalCell(Value value) noexcept {
  const auto& layout = GetOrCreateLayout(signal_layout_, [&] {
    constexpr std::array<std::uint32_t, 1> references{0};
    return isolate_->CreateClassLayout(1, references);
  });
  auto& heap = isolate_->heap();
  const std::array fields{value};
  const RootRange roots(heap, fields.data(), fields.size(), std::nullopt);
  return heap.AllocateInstance(layout, fields);
}

const ClassLayout& ReactiveContext::computation_layout() {
  return GetOrCreateLayout(computation_layout_, [&] {
    ClassLayoutOptions options;
    options.storage = ClassStorage::ReactiveComputation;
    return isolate_->CreateClassLayout(kComputedStorageFieldCount, kComputedReferenceFields,
                                       std::move(options));
  });
}

const CollectionLayout& ReactiveContext::dependency_map_layout() {
  return GetOrCreateLayout(dependency_map_layout_, [&] {
    return isolate_->CreateCollectionLayout({
        .keys = {.element = {.kind = ValueKind::Integer}},
        .values = ArrayLayout{.element = {.kind = ValueKind::Integer}},
    });
  });
}

HeapObject* ReactiveContext::AllocateComputedCell(Value read) {
  auto& heap = isolate_->heap();
  const RootRange root(heap, &read, 1, std::nullopt);
  auto* cell = heap.AllocateInstance(computation_layout());
  if (cell != nullptr) {
    reactive_internal::Store(heap, *cell, ComputedStorageField::Function, read);
  }
  return cell;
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

void ReactiveContext::ComputedChanged(const HeapObject& owner,
                                      const HeapObject* pull_consumer) noexcept {
  auto* source = reactive_internal::DecodePointer<ReactiveSourceRecord>(
      reactive_internal::Read(owner, ComputedStorageField::SourceRecord));
  AdvanceComputedVersion(source);
  // 尚未被其他计算或订阅观察的缓存没有消费者版本，首次观察时才建立稳定源身份。
  if (source != nullptr && graph_ != nullptr) {
    graph_->ConfirmChange(*source, pull_consumer);
  }
}

}  // namespace vela::runtime
