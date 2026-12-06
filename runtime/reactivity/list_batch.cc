#include "runtime/reactivity/list_batch.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "base/execution_status.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list.h"
#include "runtime/reactivity/list_storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime::reactive_internal {

struct ListOperation final {
  Value payload;
  std::uint32_t index = 0;
  std::uint32_t removed = 0;
  ReactiveListOperationKind kind = ReactiveListOperationKind::Splice;
};

struct ListBatch final {
  ListBatch(Heap& heap, HeapObject& list)
      : retained{Value::Object(&list), Value::Null()},
        roots(heap, retained.data(), retained.size()) {}
  std::array<Value, 2> retained;
  RootRange roots;
  RootRange payloads{std::nullopt};
  ListOperation* operations = nullptr;
  std::size_t count = 0;
  std::size_t capacity = 0;
  ListOperation snapshot;
  ListBatch* next = nullptr;
  ListBatch* dirty_next = nullptr;
  std::size_t consumers = 0;
  std::uint64_t identity = 0;
  std::uint64_t start_version = 0;
  std::uint64_t end_version = 0;
  std::uint32_t start_length = 0;
  std::uint32_t end_length = 0;
};

struct ListConsumer final {
  ListConsumer(Heap& heap, HeapObject& list)
      : retained{Value::Object(&list), Value::Null()},
        roots(heap, retained.data(), retained.size()) {}
  std::array<Value, 2> retained;
  RootRange roots;
  ListConsumer* next = nullptr;
  ListConsumer** previous = nullptr;
  ListBatch* pending = nullptr;
  ListOperation initial;
  std::uint64_t version = 0;
  bool mounted = false;
  bool initial_pending = false;
};

}  // namespace vela::runtime::reactive_internal

namespace vela::runtime {
namespace {

using reactive_internal::List;
using reactive_internal::ListBatch;
using reactive_internal::ListConsumer;
using reactive_internal::ListOperation;

void ReleaseBatch(Heap& heap, ListBatch& batch) noexcept {
  batch.payloads.Detach();
  heap.FreeNative(batch.operations);
  std::destroy_at(&batch);
  heap.FreeNative(&batch);
}

void Prune(Heap& heap, HeapObject& list) noexcept {
  auto& storage = List(list);
  while (storage.first != nullptr && storage.first->consumers == 0) {
    auto* retired = storage.first;
    storage.first = retired->next;
    ReleaseBatch(heap, *retired);
  }
  if (storage.first == nullptr) {
    storage.last = nullptr;
  }
}

std::expected<void, ExecutionStatus> ReserveOperations(Heap& heap, ListBatch& batch) {
  if (batch.count < batch.capacity) {
    return {};
  }
  constexpr auto kMaximum = std::numeric_limits<std::size_t>::max() / sizeof(ListOperation);
  if (batch.capacity > kMaximum / 2) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto capacity = std::max<std::size_t>(4, batch.capacity * 2);
  auto* data = static_cast<ListOperation*>(heap.AllocateNative(capacity * sizeof(ListOperation)));
  if (data == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  std::uninitialized_value_construct_n(data, capacity);
  std::copy_n(batch.operations, batch.count, data);
  batch.payloads.AttachStridedValues(
      heap, {.data = &data->payload, .count = capacity, .stride = sizeof(ListOperation)});
  heap.FreeNative(batch.operations);
  batch.operations = data;
  batch.capacity = capacity;
  return {};
}

}  // namespace

ReactiveListOperationKind ReactiveListOperationView::kind() const noexcept {
  return operation_->kind;
}

std::uint32_t ReactiveListOperationView::index() const noexcept {
  return operation_->index;
}

std::uint32_t ReactiveListOperationView::removed() const noexcept {
  return operation_->removed;
}

std::uint32_t ReactiveListOperationView::length() const noexcept {
  const auto* payload = operation_->payload.AsObjectOrNull();
  return payload == nullptr ? 0 : *Heap::ArrayLength(*payload);
}

Value ReactiveListOperationView::payload() const noexcept {
  return operation_->payload;
}

std::expected<Value, ExecutionStatus> ReactiveListOperationView::Get(std::uint32_t index) const {
  if (index >= length()) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  const auto value = heap_->GetElement(*operation_->payload.AsObject(), index);
  return value ? BoxDynamicValue(*heap_, *value,
                                 Heap::ArrayTypeOf(*operation_->payload.AsObject())->element)
               : std::unexpected(ArrayExecutionStatus(value.error()));
}

std::expected<ReactiveListOperationView, ExecutionStatus> ReactiveListDelivery::Operation(
    std::size_t index) const noexcept {
  if (index >= count_) {
    return std::unexpected(ExecutionStatus::IndexOutOfBounds);
  }
  return ReactiveListOperationView(*heap_, std::span(operations_, count_)[index]);
}

std::expected<ReactiveListSubscription, ExecutionStatus> ReactiveListSubscription::Subscribe(
    Isolate& isolate,
    HeapObject& list) {
  if (Heap::KindOf(list) != ObjectKind::ReactiveList) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& heap = isolate.heap();
  const auto retained = Value::Object(&list);
  const RootRange roots(heap, &retained, 1, std::nullopt);
  auto* memory = heap.AllocateNative(sizeof(ListConsumer));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* consumer = std::construct_at(static_cast<ListConsumer*>(memory), heap, list);
  internal::PrependIntrusive(*consumer, List(list).subscriptions, &ListConsumer::next,
                             &ListConsumer::previous);
  return ReactiveListSubscription(isolate, *consumer);
}

ReactiveListSubscription::~ReactiveListSubscription() {
  Dispose();
}

ReactiveListSubscription::ReactiveListSubscription(ReactiveListSubscription&& other) noexcept
    : isolate_(other.isolate_), consumer_(std::exchange(other.consumer_, nullptr)) {}

bool ReactiveListSubscription::IsObserving(const HeapObject& list) const noexcept {
  return consumer_ != nullptr && consumer_->retained.front().AsObject() == &list;
}

std::expected<std::optional<ReactiveListDelivery>, ExecutionStatus>
ReactiveListSubscription::Next() {
  if (consumer_ == nullptr || isolate_->reactivity().update_depth() != 0) {
    return std::nullopt;
  }
  auto& heap = isolate_->heap();
  auto& consumer = *consumer_;
  const auto* graph = isolate_->reactivity().graph();
  if (!consumer.mounted && graph != nullptr && graph->IsDeliveringEffects()) {
    return std::nullopt;
  }
  auto& list = *consumer.retained[0].AsObject();
  auto& storage = List(list);
  const auto readonly = ReactiveReadScope::Commit(isolate_->reactivity());
  if (!consumer.mounted) {
    const auto snapshot =
        heap.SliceArray(*storage.backing, 0, *Heap::ArrayLength(*storage.backing));
    if (!snapshot) {
      return std::unexpected(ArrayExecutionStatus(snapshot.error()));
    }
    consumer.retained[1] = Value::Object(*snapshot);
    isolate_->reactivity().RecordInitialSnapshot(
        static_cast<std::size_t>(*Heap::ArrayLength(**snapshot)) *
        Heap::ArrayTypeOf(**snapshot)->element_size());
    heap.WriteRootBarrier(consumer.retained);
    consumer.initial = {
        .payload = consumer.retained[1],
        .kind = ReactiveListOperationKind::ReplaceAll,
    };
    consumer.version = storage.version;
    consumer.initial_pending = true;
    consumer.mounted = true;
    ++storage.consumers;
  }
  ReactiveListDelivery delivery;
  delivery.heap_ = &heap;
  if (consumer.initial_pending) {
    delivery.operations_ = &consumer.initial;
    delivery.count_ = 1;
    delivery.start_version_ = consumer.version;
    delivery.end_version_ = consumer.version;
    delivery.end_length_ = *Heap::ArrayLength(*consumer.retained[1].AsObject());
    delivery.initial_ = true;
    return delivery;
  }
  const auto* batch = consumer.pending;
  if (batch == nullptr) {
    return std::nullopt;
  }
  if (batch->start_version != consumer.version) {
    return std::unexpected(ExecutionStatus::ReactiveVersionGap);
  }
  const bool snapshot = !batch->retained[1].IsNull();
  delivery.operations_ = snapshot ? &batch->snapshot : batch->operations;
  delivery.count_ = snapshot ? 1 : batch->count;
  delivery.batch_ = batch->identity;
  delivery.start_version_ = batch->start_version;
  delivery.end_version_ = batch->end_version;
  delivery.start_length_ = batch->start_length;
  delivery.end_length_ = batch->end_length;
  return delivery;
}

std::expected<void, ExecutionStatus> ReactiveListSubscription::Acknowledge(
    std::uint64_t version) noexcept {
  if (consumer_ == nullptr || !consumer_->mounted) {
    return std::unexpected(ExecutionStatus::ReactiveVersionGap);
  }
  auto& consumer = *consumer_;
  if (consumer.initial_pending && version == consumer.version) {
    consumer.initial_pending = false;
    consumer.retained[1] = Value::Null();
    consumer.initial.payload = Value::Null();
    return {};
  }
  auto* batch = consumer.pending;
  if (consumer.initial_pending || batch == nullptr || batch->end_version != version ||
      batch->start_version != consumer.version) {
    return std::unexpected(ExecutionStatus::ReactiveVersionGap);
  }
  consumer.version = version;
  consumer.pending = batch->next;
  --batch->consumers;
  Prune(isolate_->heap(), *consumer.retained[0].AsObject());
  return {};
}

void ReactiveListSubscription::Dispose() noexcept {
  if (consumer_ == nullptr) {
    return;
  }
  auto& heap = isolate_->heap();
  auto& consumer = *std::exchange(consumer_, nullptr);
  auto& list = *consumer.retained[0].AsObject();
  if (consumer.mounted) {
    --List(list).consumers;
  }
  for (auto* batch = consumer.pending; batch != nullptr; batch = batch->next) {
    --batch->consumers;
  }
  internal::UnlinkIntrusive(consumer, &ListConsumer::next, &ListConsumer::previous);
  Prune(heap, list);
  std::destroy_at(&consumer);
  heap.FreeNative(&consumer);
}

void ReactiveListSubscription::ReleaseRoots() noexcept {
  consumer_->roots.Detach();
}

ReactiveListJournal::~ReactiveListJournal() {
  Seal();
}

std::expected<ListBatch*, ExecutionStatus> ReactiveListJournal::Current(HeapObject& list) {
  auto& storage = List(list);
  if (storage.current != nullptr) {
    return storage.current;
  }
  auto& heap = isolate_->heap();
  auto* memory = heap.AllocateNative(sizeof(ListBatch));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* batch = std::construct_at(static_cast<ListBatch*>(memory), heap, list);
  batch->start_version = storage.version;
  batch->start_length = storage.backing->length;
  batch->dirty_next = dirty_;
  dirty_ = batch;
  storage.current = batch;
  return batch;
}

std::expected<void, ExecutionStatus> ReactiveListJournal::ReservePayload(Heap& heap,
                                                                         HeapObject& array,
                                                                         std::uint32_t required) {
  const auto& buffer = internal::ArrayBuffer(array);
  if (required <= buffer.capacity) {
    return {};
  }
  const auto reserved = heap.ReserveArray(array, buffer.GrowthCapacity(required));
  return reserved ? std::expected<void, ExecutionStatus>{}
                  : std::unexpected(ArrayExecutionStatus(reserved.error()));
}

void ReactiveListJournal::CopyPayload(Heap& heap,
                                      HeapObject& array,
                                      std::uint32_t offset,
                                      std::span<const std::byte> bytes) noexcept {
  const auto& layout = *array.array_layout();
  const auto stride = layout.element_size();
  const auto target = internal::ArrayBytes(array, layout).subspan(offset * stride, bytes.size());
  if (!bytes.empty()) {
    std::memcpy(target.data(), bytes.data(), bytes.size());
  }
  array.length = offset + static_cast<std::uint32_t>(bytes.size() / stride);
  heap.WriteBarrier(array, layout, target);
}

std::expected<void, ExecutionStatus> ReactiveListJournal::PrepareSnapshot(
    HeapObject& list,
    std::uint32_t result_length) {
  const auto current = Current(list);
  if (!current) {
    return std::unexpected(current.error());
  }
  auto& batch = **current;
  auto& heap = isolate_->heap();
  if (!batch.retained[1].IsNull()) {
    return ReservePayload(heap, *batch.retained[1].AsObject(), result_length);
  }
  auto* snapshot = heap.AllocateArray(*list.array_layout(), 0);
  if (snapshot == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto retained = Value::Object(snapshot);
  const RootRange root(heap, &retained, 1, std::nullopt);
  const auto reserved = ReservePayload(heap, *snapshot, result_length);
  if (!reserved) {
    return reserved;
  }
  batch.retained[1] = retained;
  heap.WriteRootBarrier(batch.retained);
  batch.snapshot = {.payload = retained, .kind = ReactiveListOperationKind::ReplaceAll};
  batch.payloads.Detach();
  heap.FreeNative(std::exchange(batch.operations, nullptr));
  batch.count = 0;
  batch.capacity = 0;
  return {};
}

std::expected<void, ExecutionStatus> ReactiveListJournal::PrepareSplice(
    HeapObject& list,
    std::uint32_t index,
    std::uint32_t removed,
    std::span<const std::byte> inserted,
    std::uint32_t result_length) {
  const auto current = Current(list);
  if (!current) {
    return std::unexpected(current.error());
  }
  auto& batch = **current;
  auto& heap = isolate_->heap();
  if (!batch.retained[1].IsNull()) {
    return ReservePayload(heap, *batch.retained[1].AsObject(), result_length);
  }
  const auto& layout = *list.array_layout();
  const auto count = static_cast<std::uint32_t>(inserted.size() / layout.element_size());
  if (batch.count != 0 && removed == 0 && count != 0 && index == List(list).backing->length) {
    auto& last = std::span(batch.operations, batch.count).back();
    auto* payload = last.payload.AsObjectOrNull();
    if (last.removed == 0 && payload != nullptr && last.index + payload->length == index) {
      const auto reserved = ReservePayload(heap, *payload, payload->length + count);
      if (!reserved) {
        return reserved;
      }
      CopyPayload(heap, *payload, payload->length, inserted);
      return {};
    }
  }
  const auto reserved = ReserveOperations(heap, batch);
  if (!reserved) {
    return reserved;
  }
  auto& operation = std::span(batch.operations, batch.capacity)[batch.count];
  if (count != 0) {
    auto* payload = heap.AllocateArray(layout, count);
    if (payload == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    operation.payload = Value::Object(payload);
    heap.WriteRootBarrier(std::span(&operation.payload, 1));
    CopyPayload(heap, *payload, 0, inserted);
  }
  operation.index = index;
  operation.removed = removed;
  ++batch.count;
  return {};
}

void ReactiveListJournal::Seal() noexcept {
  if (dirty_ == nullptr) {
    return;
  }
  const auto identity = ++batch_;
  auto& heap = isolate_->heap();
  while (dirty_ != nullptr) {
    auto& batch = *dirty_;
    dirty_ = batch.dirty_next;
    batch.dirty_next = nullptr;
    auto& list = *batch.retained[0].AsObject();
    auto& storage = List(list);
    storage.current = nullptr;
    if (storage.version == batch.start_version || storage.consumers == 0) {
      ReleaseBatch(heap, batch);
      continue;
    }
    if (!batch.retained[1].IsNull()) {
      auto& backing = *storage.backing;
      const auto bytes = internal::ElementBytes(backing, *list.array_layout(), backing.length);
      CopyPayload(heap, *batch.retained[1].AsObject(), 0, bytes);
      isolate_->reactivity().RecordSnapshotSeal(bytes.size());
    }
    batch.identity = identity;
    batch.end_version = storage.version;
    batch.end_length = storage.backing->length;
    batch.consumers = storage.consumers;
    for (auto* consumer = storage.subscriptions; consumer != nullptr; consumer = consumer->next) {
      if (consumer->mounted && consumer->pending == nullptr) {
        consumer->pending = &batch;
      }
    }
    if (storage.last != nullptr) {
      storage.last->next = &batch;
    } else {
      storage.first = &batch;
    }
    storage.last = &batch;
    // 封口后的日志归列表所有；宿主消费者保根列表，脚本消费者由订阅字段保活。
    batch.roots.Detach();
    batch.payloads.Detach();
  }
}

void ReactiveListJournal::Trace(Heap& heap,
                                const reactive_internal::ListStorage& storage) noexcept {
  for (auto* batch = storage.first; batch != nullptr; batch = batch->next) {
    heap.MarkValue(batch->retained[1]);
    for (const auto& operation : std::span(batch->operations, batch->count)) {
      heap.MarkValue(operation.payload);
    }
  }
  for (auto* consumer = storage.subscriptions; consumer != nullptr; consumer = consumer->next) {
    heap.MarkValue(consumer->retained[1]);
  }
}

}  // namespace vela::runtime
