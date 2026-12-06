#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using reactive_internal::Read;
using reactive_internal::Store;

std::expected<Value, ExecutionStatus> MaterializeListBatch(Isolate& isolate,
                                                           const ReactiveListDelivery& delivery,
                                                           const ClassLayout& batch_layout,
                                                           const ClassLayout& operation_layout,
                                                           const ArrayLayout& operations_layout,
                                                           const ArrayLayout& values_layout) {
  auto& heap = isolate.heap();
  auto& control = isolate.native_control();
  std::array<Value, 3> retained{};
  const RootRange roots(heap, retained.data(), retained.size(), std::nullopt);
  auto* batch = heap.AllocateInstance(batch_layout);
  if (batch == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  retained[0] = Value::Object(batch);
  heap.WriteRootBarrier(std::span(retained).first(1));
  const auto operation_count = delivery.operation_count();
  auto* operations = heap.AllocateArray(operations_layout, operation_count);
  if (operations == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  retained[1] = Value::Object(operations);
  heap.WriteRootBarrier(std::span(retained).subspan(1, 1));
  for (std::size_t index = 0; index < operation_count; ++index) {
    const auto ready = control.Poll();
    if (ready != ExecutionStatus::Returned) {
      return std::unexpected(ready);
    }
    const auto operation = *delivery.Operation(index);
    auto payload = operation.payload();
    if (payload.IsNull()) {
      auto* empty = heap.AllocateArray(values_layout, 0);
      if (empty == nullptr) {
        return std::unexpected(ExecutionStatus::OutOfMemory);
      }
      payload = Value::Object(empty);
    }
    retained[2] = payload;
    heap.WriteRootBarrier(std::span(retained).last(1));
    auto* wrapped = heap.AllocateInstance(operation_layout);
    if (wrapped == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    Store(heap, *wrapped, ListOperationField::ReplaceAll,
          Value::Boolean(operation.kind() == ReactiveListOperationKind::ReplaceAll));
    Store(heap, *wrapped, ListOperationField::Index, Value::Integer(operation.index()));
    Store(heap, *wrapped, ListOperationField::Removed, Value::Integer(operation.removed()));
    Store(heap, *wrapped, ListOperationField::Values, payload);
    const auto stored =
        heap.SetElement(*operations, static_cast<std::uint32_t>(index), Value::Object(wrapped));
    if (!stored) {
      return std::unexpected(ArrayExecutionStatus(stored.error()));
    }
  }
  Store(heap, *batch, ListBatchField::Batch, reactive_internal::EncodeCounter(delivery.batch()));
  Store(heap, *batch, ListBatchField::StartVersion,
        reactive_internal::EncodeCounter(delivery.start_version()));
  Store(heap, *batch, ListBatchField::EndVersion,
        reactive_internal::EncodeCounter(delivery.end_version()));
  Store(heap, *batch, ListBatchField::StartLength, Value::Integer(delivery.start_length()));
  Store(heap, *batch, ListBatchField::EndLength, Value::Integer(delivery.end_length()));
  Store(heap, *batch, ListBatchField::Initial, Value::Boolean(delivery.IsInitial()));
  Store(heap, *batch, ListBatchField::Operations, retained[1]);
  return retained[0];
}

}  // namespace

std::expected<ReactiveGraph::ListObservation, ExecutionStatus> ReactiveGraph::ObserveList(
    std::optional<ReactiveListSubscription>& subscription,
    HeapObject& list) {
  if (subscription && subscription->IsObserving(list)) {
    return ListObservation{.subscription = &*subscription};
  }
  auto subscribed = ReactiveListSubscription::Subscribe(*isolate_, list);
  if (!subscribed) {
    return std::unexpected(subscribed.error());
  }
  return ListObservation{
      .subscription = &subscription.emplace(std::move(*subscribed)),
      .changed = true,
  };
}

ExecutionStatus ReactiveGraph::PrepareListWatch(ReactiveObserver& node,
                                                ReactiveListWatch& state,
                                                Value value) {
  auto& delivery = node.delivery();
  auto& watch = *node.subscription;
  auto& heap = isolate_->heap();
  auto& control = isolate_->native_control();
  auto& batches = *Read(watch, WatchStorageField::ListBatches).AsObject();
  const auto observed = ObserveList(state.subscription, *value.AsObject());
  if (!observed) {
    return observed.error();
  }
  auto& subscription = *observed->subscription;
  if (observed->changed) {
    std::ignore = Heap::ClearArray(batches);
    Store(heap, watch, WatchStorageField::Baseline, value);
    subscription.ReleaseRoots();
  }
  const auto program =
      NativeInstance::BorrowRooted(*Read(watch, WatchStorageField::ListProgram).AsObject());
  const auto& layouts = program.layouts();
  const auto& batch_layout = *layouts.classes[state.layouts.batch];
  const auto& operation_layout = *layouts.classes[state.layouts.operation];
  const auto& operations_layout = *isolate_->CreateArrayLayout({
      .element = {.kind = ValueKind::Object, .nominal = &operation_layout.nominal_type()},
  });
  const auto& values_layout = *Heap::TypeOf(value).array;
  while (true) {
    const auto ready = control.Poll();
    if (ready != ExecutionStatus::Returned) {
      return ready;
    }
    const auto next = subscription.Next();
    if (!next) {
      return next.error();
    }
    if (!*next) {
      break;
    }
    const auto& next_batch = **next;
    const auto batch = MaterializeListBatch(*isolate_, next_batch, batch_layout, operation_layout,
                                            operations_layout, values_layout);
    if (!batch) {
      return batch.error();
    }
    const auto appended = heap.PushArray(batches, *batch);
    if (!appended) {
      return ArrayExecutionStatus(appended.error());
    }
    // 完整托管批次先保根，再确认日志；后续分配失败保留已准备的批次。
    const auto acknowledged = subscription.Acknowledge(next_batch.end_version());
    if (!acknowledged) {
      return acknowledged.error();
    }
  }
  delivery.changed = *Heap::ArrayLength(batches) != 0;
  delivery.prepared_status = ExecutionStatus::Returned;
  delivery.blocked_status = ExecutionStatus::Returned;
  return ExecutionStatus::Returned;
}

}  // namespace vela::runtime
