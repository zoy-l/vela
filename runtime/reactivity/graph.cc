#include "runtime/reactivity/graph.h"

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/binding_storage.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"

namespace vela::runtime {
namespace {

using reactive_internal::DecodeCounter;
using reactive_internal::DecodePointer;
using reactive_internal::DependencyField;
using reactive_internal::EncodePointer;
using reactive_internal::Read;
using reactive_internal::Store;
using CellField = ComputedStorageField;

ReactiveObserver* Observer(const HeapObject& computation) noexcept {
  return DecodePointer<ReactiveObserver>(Read(computation, CellField::Observer));
}

bool IsRetainedDependency(const HeapObject& cell,
                          const HeapObject& record,
                          ExecutionStatus status) noexcept {
  return Read(record, DependencyField::Seen).AsInteger() ==
             Read(cell, CellField::Epoch).AsInteger() ||
         (status != ExecutionStatus::Returned &&
          Read(record, DependencyField::Successful).AsBoolean());
}

}  // namespace

ReactiveObserver::ReactiveObserver(Isolate& isolate,
                                   HeapObject& computation,
                                   HeapObject* subscription) noexcept
    : computation(&computation),
      subscription(subscription),
      is_watch(subscription != nullptr),
      root(std::nullopt),
      context(isolate.scheduler().context()),
      run(subscription != nullptr ? isolate.scheduler().run_ : std::weak_ptr<FutureTaskRun>{}) {}

ReactiveGraph::~ReactiveGraph() {
  Shutdown();
}

std::expected<ReactiveObserver*, ExecutionStatus> ReactiveGraph::CreateObserver(
    HeapObject& computation,
    HeapObject* subscription) {
  auto& heap = isolate_->heap();
  auto* memory = heap.AllocateNative(sizeof(ReactiveObserver));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* node = std::construct_at(static_cast<ReactiveObserver*>(memory), *isolate_, computation,
                                 subscription);
  node->activation = activation_;
  Store(heap, computation, CellField::Observer, EncodePointer(node));
  internal::PrependIntrusive(*node, observers_, &ReactiveObserver::next,
                             &ReactiveObserver::previous);
  ++observer_count_;
  return node;
}

std::expected<void, ExecutionStatus> ReactiveGraph::AddEdge(ReactiveObserver& node,
                                                            HeapObject& record) {
  auto& heap = isolate_->heap();
  auto* memory = heap.AllocateNative(sizeof(ReactiveEdge));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* edge = std::construct_at(static_cast<ReactiveEdge*>(memory));
  edge->consumer = &node;
  edge->record = &record;
  edge->source = Read(record, DependencyField::Owner).AsObject();
  edge->declaration = {.value = DecodeCounter(Read(record, DependencyField::Declaration))};
  edge->activation = activation_;
  edge->computed = Read(record, DependencyField::Kind).AsInteger() ==
                   static_cast<std::int64_t>(ReactiveDependencyKind::Computed);
  isolate_->reactivity().sources_->Link(*edge);
  internal::PrependIntrusive(*edge, node.dependencies, &ReactiveEdge::consumer_next,
                             &ReactiveEdge::consumer_previous);
  Store(heap, record, DependencyField::ActiveEdge, EncodePointer(edge));
  ++edge_count_;
  return {};
}

std::expected<void, ExecutionStatus> ReactiveGraph::PrepareEdges(ReactiveObserver& root,
                                                                 ExecutionStatus status) {
  ReactiveObserver* work = &root;
  while (work != nullptr) {
    auto& node = *work;
    work = node.work_next;
    node.work_next = nullptr;
    for (auto* record = Read(*node.computation, CellField::DependencyHead).AsObjectOrNull();
         record != nullptr; record = Read(*record, DependencyField::Next).AsObjectOrNull()) {
      if (!Read(*record, DependencyField::ActiveEdge).IsNull() ||
          (&node == &root && !IsRetainedDependency(*node.computation, *record, status))) {
        continue;
      }
      if (Read(*record, DependencyField::Kind).AsInteger() ==
          static_cast<std::int64_t>(ReactiveDependencyKind::Computed)) {
        auto& upstream = *Read(*record, DependencyField::Owner).AsObject();
        if (Observer(upstream) == nullptr) {
          const auto created = CreateObserver(upstream, nullptr);
          if (!created) {
            return std::unexpected(created.error());
          }
          (*created)->work_next = work;
          work = *created;
        }
      }
      const auto added = AddEdge(node, *record);
      if (!added) {
        return added;
      }
    }
  }
  return {};
}

std::expected<void, ExecutionStatus> ReactiveGraph::ActivateWatch(HeapObject& computation,
                                                                  HeapObject& subscription) {
  ++active_preparations_;
  ++activation_;
  const auto created = CreateObserver(computation, &subscription);
  if (!created) {
    --active_preparations_;
    return std::unexpected(created.error());
  }
  const auto prepared = PrepareEdges(**created, ExecutionStatus::Returned);
  if (!prepared) {
    RollbackActivation();
  }
  --active_preparations_;
  return prepared;
}

std::expected<void, ExecutionStatus> ReactiveGraph::ActivateBinding(HeapObject& computation,
                                                                    HeapObject& subscription,
                                                                    ReactiveBindingState& state) {
  const auto activated = ActivateWatch(computation, subscription);
  if (!activated) {
    return activated;
  }
  auto& node = *Observer(computation);
  node.binding = &state;
  state.Retain();
  state.context = node.context;
  state.run = node.run;
  Queue(node);
  return {};
}

bool ReactiveGraph::ObservesList(const HeapObject& computation) noexcept {
  const auto* node = Observer(computation);
  return node != nullptr && node->binding != nullptr &&
         node->binding->kind == ReactiveBindingKind::List;
}

std::expected<void, ExecutionStatus> ReactiveGraph::PrepareDependencies(HeapObject& computation,
                                                                        ExecutionStatus status) {
  auto* node = Observer(computation);
  if (node == nullptr || (node->is_watch && node->subscription == nullptr)) {
    return {};
  }
  ++active_preparations_;
  ++activation_;
  const auto prepared = PrepareEdges(*node, status);
  if (!prepared) {
    RollbackActivation();
  }
  --active_preparations_;
  return prepared;
}

void ReactiveGraph::RemoveEdge(ReactiveEdge& edge) noexcept {
  isolate_->reactivity().sources_->Unlink(edge);
  internal::UnlinkIntrusive(edge, &ReactiveEdge::consumer_next, &ReactiveEdge::consumer_previous);
  auto& heap = isolate_->heap();
  Store(heap, *edge.record, DependencyField::ActiveEdge, Value::Null());
  std::destroy_at(&edge);
  heap.FreeNative(&edge);
  --edge_count_;
}

void ReactiveGraph::ForgetDependency(HeapObject& record) noexcept {
  if (auto* edge = DecodePointer<ReactiveEdge>(Read(record, DependencyField::ActiveEdge))) {
    RemoveEdge(*edge);
  }
}

void ReactiveGraph::ReleaseObserver(ReactiveObserver& node) noexcept {
  while (node.dependencies != nullptr) {
    RemoveEdge(*node.dependencies);
  }
  if (node.pending_previous != nullptr && node.pending_next == nullptr) {
    pending_tail_ = node.pending_previous;
  }
  internal::UnlinkIntrusive(node, &ReactiveObserver::pending_next,
                            &ReactiveObserver::pending_previous);
  if (node.prepared_previous != nullptr && node.prepared_next == nullptr) {
    prepared_tail_ = node.prepared_previous;
  }
  internal::UnlinkIntrusive(node, &ReactiveObserver::prepared_next,
                            &ReactiveObserver::prepared_previous);
  internal::UnlinkIntrusive(node, &ReactiveObserver::next, &ReactiveObserver::previous);
  auto& heap = isolate_->heap();
  Store(heap, *node.computation, CellField::Observer, Value::Null());
  if (node.binding != nullptr) {
    RetireBinding(*node.binding);
  }
  std::destroy_at(&node);
  heap.FreeNative(&node);
  --observer_count_;
}

void ReactiveGraph::RollbackActivation() noexcept {
  for (auto* node = observers_; node != nullptr; node = node->next) {
    auto* edge = node->dependencies;
    while (edge != nullptr) {
      auto* next = edge->consumer_next;
      if (edge->activation == activation_) {
        RemoveEdge(*edge);
      }
      edge = next;
    }
  }
  auto* node = observers_;
  while (node != nullptr) {
    auto* next = node->next;
    if (node->activation == activation_) {
      ReleaseObserver(*node);
    }
    node = next;
  }
}

void ReactiveGraph::Reconcile() noexcept {
  const auto epoch = ++traversal_;
  ReactiveObserver* work = nullptr;
  for (auto* node = observers_; node != nullptr; node = node->next) {
    if (node->subscription != nullptr) {
      node->traversal = epoch;
      node->work_next = work;
      work = node;
    }
  }
  // 从真实订阅根迭代传播活跃性，失败读集中的计算环不能靠引用计数彼此保活。
  while (work != nullptr) {
    auto& current = *work;
    work = current.work_next;
    current.work_next = nullptr;
    for (auto* edge = current.dependencies; edge != nullptr; edge = edge->consumer_next) {
      if (!edge->computed) {
        continue;
      }
      auto* upstream = Observer(*edge->source);
      if (upstream->traversal != epoch) {
        upstream->traversal = epoch;
        upstream->work_next = work;
        work = upstream;
      }
    }
  }
  auto* node = observers_;
  while (node != nullptr) {
    auto* next = node->next;
    if (node->traversal != epoch && !node->executing) {
      ReleaseObserver(*node);
    }
    node = next;
  }
}

void ReactiveGraph::Queue(ReactiveObserver& node) noexcept {
  if (node.subscription == nullptr || node.pending_previous != nullptr) {
    return;
  }
  node.pending_previous = pending_tail_;
  *pending_tail_ = &node;
  pending_tail_ = &node.pending_next;
  if (node.retained.front().IsNull()) {
    // dispose 会清空订阅字段；执行中的计算仍须独立保根到回调与安全点完全退出。
    node.retained = {Value::Object(node.subscription), Value::Object(node.computation)};
    node.root.Attach(isolate_->heap(), node.retained.data(), node.retained.size());
  }
}

void ReactiveGraph::Invalidate(const HeapObject& source, DeclarationId declaration) noexcept {
  if (observers_ == nullptr) {
    return;
  }
  const auto epoch = ++traversal_;
  ReactiveObserver* work = nullptr;
  const auto append = [&](ReactiveEdge* first) {
    for (auto* edge = first; edge != nullptr; edge = edge->source_next) {
      auto& consumer = *edge->consumer;
      if (consumer.binding != nullptr) {
        consumer.binding->dirty = true;
      }
      if (consumer.traversal != epoch) {
        consumer.traversal = epoch;
        Queue(consumer);
        consumer.work_next = work;
        work = &consumer;
      }
    }
  };
  auto& sources = *isolate_->reactivity().sources_;
  append(sources.Subscribers(source, declaration));
  while (work != nullptr) {
    auto& current = *work;
    work = current.work_next;
    current.work_next = nullptr;
    append(sources.Subscribers(*current.computation, {}));
  }
}

void ReactiveGraph::BeforeSweep() noexcept {
  auto& heap = isolate_->heap();
  auto* node = observers_;
  while (node != nullptr) {
    auto* next = node->next;
    if (!heap.IsMarkedForCurrentCollection(*node->computation) ||
        (node->subscription != nullptr &&
         !heap.IsMarkedForCurrentCollection(*node->subscription))) {
      ReleaseObserver(*node);
    }
    node = next;
  }
  if (active_preparations_ == 0) {
    Reconcile();
  }
}

void ReactiveGraph::ReleaseRetained(ReactiveObserver& node) noexcept {
  if (node.pending_previous == nullptr && node.prepared_previous == nullptr && !node.executing) {
    node.retained = {};
    node.root.Detach();
  }
}

void ReactiveGraph::Dispose(HeapObject& subscription) noexcept {
  const auto cell = Read(subscription, WatchStorageField::Computation);
  if (cell.IsNull()) {
    return;
  }
  auto* node = Observer(*cell.AsObject());
  DetachSubscription(*node);
  Reconcile();
}

void ReactiveGraph::Rebind(HeapObject& subscription, Value read) noexcept {
  auto& computation = *Read(subscription, WatchStorageField::Computation).AsObject();
  auto& node = *Observer(computation);
  auto& context = isolate_->reactivity();
  Store(isolate_->heap(), computation, CellField::Function, read);
  Store(isolate_->heap(), computation, CellField::Status, Value::Null());
  ++context.generation_;
  ++context.validation_epoch_;
  node.binding->dirty = true;
  Queue(node);
}

void ReactiveGraph::DetachSubscription(ReactiveObserver& node) noexcept {
  auto& subscription = *node.subscription;
  node.subscription = nullptr;
  if (node.binding != nullptr) {
    node.binding->active = false;
    node.binding->effect_pending = false;
  }
  while (node.dependencies != nullptr) {
    RemoveEdge(*node.dependencies);
  }
  auto& heap = isolate_->heap();
  for (std::uint32_t index = 0; index < static_cast<std::uint32_t>(WatchStorageField::Count);
       ++index) {
    Store(heap, subscription, index, Value::Null());
  }
}

void ReactiveGraph::CloseRun(const FutureTaskRun& run) noexcept {
  for (auto* node = observers_; node != nullptr; node = node->next) {
    if (node->subscription != nullptr && node->run.lock().get() == &run) {
      DetachSubscription(*node);
    }
  }
  Reconcile();
}

void ReactiveGraph::Shutdown() noexcept {
  shutting_down_ = true;
  while (observers_ != nullptr) {
    if (observers_->subscription != nullptr) {
      DetachSubscription(*observers_);
    }
    ReleaseObserver(*observers_);
  }
  while (retired_ != nullptr) {
    auto* state = retired_;
    retired_ = state->retired_next;
    state->Release();
  }
  retired_tail_ = &retired_;
}

void ReactiveGraph::RetireBinding(ReactiveBindingState& state) noexcept {
  state.active = false;
  state.subscription = Value::Null();
  // 自动取消只释放托管输入；宿主句柄仍阻止销毁所属 Isolate，直到显式 Dispose/析构。
  state.list_subscription.reset();
  state.list_owner = nullptr;
  if (shutting_down_ || !state.callbacks.cleanup) {
    state.Release();
    return;
  }
  *retired_tail_ = &state;
  retired_tail_ = &state.retired_next;
}

}  // namespace vela::runtime
