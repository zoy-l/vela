#include "runtime/reactivity/graph.h"

// 状态传播、浅层确认和最后订阅者退订移植自 alien-signals 3.2.1；见 ALIEN_SIGNALS_LICENSE。

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <utility>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/binding_storage.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

using reactive_internal::ComputationSource;
using reactive_internal::DecodePointer;
using reactive_internal::Dependency;
using reactive_internal::DependencyStorage;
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
  return DependencyStorage::Seen(record) ==
             reactive_internal::DecodeCounter(Read(cell, CellField::Epoch)) ||
         (status != ExecutionStatus::Returned &&
          reactive_internal::IsSuccessfulDependency(Read(cell, CellField::SuccessfulEpoch),
                                                    record));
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
                                                            HeapObject& record,
                                                            ReactiveObserver*& work) {
  auto& dependency = Dependency(record);
  auto& source = *dependency.owner;
  const bool computed = DependencyStorage::Kind(record) == ReactiveDependencyKind::Computed;
  auto* upstream = computed ? Observer(source) : nullptr;
  if (computed && upstream == nullptr) {
    const auto created = CreateObserver(source, nullptr);
    if (!created) {
      return std::unexpected(created.error());
    }
    upstream = *created;
    upstream->work_next = work;
    work = upstream;
  }
  auto& heap = isolate_->heap();
  auto* memory = heap.AllocateNative(sizeof(ReactiveEdge));
  if (memory == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto* edge = std::construct_at(static_cast<ReactiveEdge*>(memory));
  edge->consumer = &node;
  edge->record = &record;
  edge->activation = activation_;
  edge->computed = computed;
  ReactiveSources::Link(*edge);
  ++node.dependency_count;
  dependency.active_edge = edge;
  ++edge_count_;
  if (edge->computed && !node.is_watch) {
    ++upstream->computed_consumers;
    MarkCycleRegion(node, *upstream);
  }
  return {};
}

std::expected<void, ExecutionStatus> ReactiveGraph::PrepareEdges(
    ReactiveObserver& root,
    ExecutionStatus status,
    DependencyPreparation preparation) {
  ReactiveObserver* work = &root;
  while (work != nullptr) {
    auto& node = *work;
    work = node.work_next;
    node.work_next = nullptr;
    const bool incremental = &node == &root && preparation == DependencyPreparation::New;
    for (auto* record = incremental ? std::exchange(node.pending_dependencies, nullptr)
                                    : DecodePointer<HeapObject>(
                                          Read(*node.computation, CellField::DependencyHead));
         record != nullptr;) {
      const auto& dependency = Dependency(*record);
      auto* next = incremental ? dependency.pending_next : dependency.next;
      if (dependency.active_edge != nullptr ||
          (&node == &root && !IsRetainedDependency(*node.computation, *record, status))) {
        record = next;
        continue;
      }
      const auto added = AddEdge(node, *record, work);
      if (!added) {
        return added;
      }
      record = next;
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
    Reconcile();
    return std::unexpected(created.error());
  }
  const auto prepared =
      PrepareEdges(**created, ExecutionStatus::Returned, DependencyPreparation::All);
  if (!prepared) {
    RollbackActivation();
  }
  --active_preparations_;
  Reconcile();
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
  if (node == nullptr || node->pending_dependencies == nullptr ||
      (node->is_watch && node->subscription == nullptr)) {
    return {};
  }
  ++active_preparations_;
  ++activation_;
  const auto prepared = PrepareEdges(*node, status, DependencyPreparation::New);
  if (!prepared) {
    RollbackActivation();
  }
  --active_preparations_;
  Reconcile();
  return prepared;
}

void ReactiveGraph::RemoveEdge(ReactiveEdge& edge) noexcept {
  auto* upstream = edge.computed ? Observer(*Dependency(*edge.record).owner) : nullptr;
  if (upstream != nullptr && !edge.consumer->is_watch) {
    if (upstream->cycle_possible && edge.consumer->cycle_possible) {
      ++cycle_revision_;
    }
    --upstream->computed_consumers;
    if (upstream->computed_consumers == 0) {
      upstream->cycle_possible = false;
      upstream->cycle_checked = cycle_revision_;
    }
  }
  ReactiveSources::Unlink(edge);
  --edge.consumer->dependency_count;
  Dependency(*edge.record).active_edge = nullptr;
  auto& heap = isolate_->heap();
  std::destroy_at(&edge);
  heap.FreeNative(&edge);
  --edge_count_;
  if (upstream != nullptr && (ComputationSource(*upstream->computation).subscribers == nullptr ||
                              upstream->cycle_possible)) {
    ScheduleReconciliation(*upstream);
  }
}

void ReactiveGraph::ForgetDependency(HeapObject& record) noexcept {
  if (auto* edge = Dependency(record).active_edge) {
    RemoveEdge(*edge);
  }
}

void ReactiveGraph::RemoveDependencies(ReactiveObserver& node) noexcept {
  auto* record = DecodePointer<HeapObject>(Read(*node.computation, CellField::DependencyHead));
  while (record != nullptr) {
    auto& dependency = Dependency(*record);
    record = dependency.next;
    if (auto* edge = dependency.active_edge) {
      RemoveEdge(*edge);
    }
  }
}

void ReactiveGraph::ReleaseObserver(ReactiveObserver& node) noexcept {
  RemoveDependencies(node);
  internal::UnlinkIntrusive(node, &ReactiveObserver::reconcile_next,
                            &ReactiveObserver::reconcile_previous);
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
    auto* record = DecodePointer<HeapObject>(Read(*node->computation, CellField::DependencyHead));
    while (record != nullptr) {
      auto& dependency = Dependency(*record);
      record = dependency.next;
      if (auto* edge = dependency.active_edge; edge != nullptr && edge->activation == activation_) {
        RemoveEdge(*edge);
      }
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

void ReactiveGraph::ScheduleReconciliation(ReactiveObserver& node) noexcept {
  if (node.reconcile_previous == nullptr) {
    internal::PrependIntrusive(node, reconcile_, &ReactiveObserver::reconcile_next,
                               &ReactiveObserver::reconcile_previous);
  }
}

std::uint64_t ReactiveGraph::ScanComputedConsumers(ReactiveObserver& root) noexcept {
  const auto epoch = ++traversal_;
  root.traversal = epoch;
  root.component_next = nullptr;
  auto* work = &root;
  bool cyclic = false;
  while (work != nullptr) {
    auto& current = *work;
    work = current.component_next;
    current.component_next = nullptr;
    if (current.computed_consumers == 0) {
      continue;
    }
    for (auto* edge = ComputationSource(*current.computation).subscribers; edge != nullptr;
         edge = edge->source_next) {
      auto& consumer = *edge->consumer;
      if (consumer.is_watch) {
        continue;
      }
      if (&consumer == &root) {
        cyclic = true;
      }
      if (consumer.traversal != epoch) {
        consumer.traversal = epoch;
        consumer.component_next = work;
        work = &consumer;
      }
    }
  }
  root.cycle_possible = cyclic;
  root.cycle_checked = cycle_revision_;
  return epoch;
}

void ReactiveGraph::MarkCycleRegion(ReactiveObserver& consumer, ReactiveObserver& source) noexcept {
  if (&consumer == &source) {
    consumer.cycle_possible = true;
    consumer.cycle_checked = cycle_revision_;
    return;
  }
  if (consumer.computed_consumers == 0 || source.dependency_count == 0) {
    return;
  }
  const auto epoch = ScanComputedConsumers(consumer);
  if (source.traversal != epoch) {
    return;
  }
  const auto marked = ++traversal_;
  consumer.traversal = marked;
  consumer.component_next = nullptr;
  auto* work = &consumer;
  // 正反向可达区域的交集才属于该环；普通共享上游不进入循环回收路径。
  while (work != nullptr) {
    auto& current = *work;
    work = current.component_next;
    current.component_next = nullptr;
    current.cycle_possible = true;
    current.cycle_checked = cycle_revision_;
    auto* record = DecodePointer<HeapObject>(Read(*current.computation, CellField::DependencyHead));
    while (record != nullptr) {
      const auto& dependency = Dependency(*record);
      record = dependency.next;
      const auto* edge = dependency.active_edge;
      if (edge == nullptr || !edge->computed) {
        continue;
      }
      auto& upstream = *Observer(*dependency.owner);
      if (upstream.traversal == epoch) {
        upstream.traversal = marked;
        upstream.component_next = work;
        work = &upstream;
      }
    }
  }
}

void ReactiveGraph::CollectCycleRegion(ReactiveObserver& root) noexcept {
  const auto epoch = ++traversal_;
  root.traversal = epoch;
  root.component_next = nullptr;
  root.work_next = nullptr;
  auto* component = &root;
  auto* work = &root;
  bool observed = false;
  while (work != nullptr) {
    auto& current = *work;
    work = current.work_next;
    current.work_next = nullptr;
    if (current.subscription != nullptr || current.executing) {
      observed = true;
      break;
    }
    for (auto* edge = ComputationSource(*current.computation).subscribers; edge != nullptr;
         edge = edge->source_next) {
      auto& consumer = *edge->consumer;
      if (consumer.traversal != epoch) {
        consumer.traversal = epoch;
        consumer.work_next = work;
        work = &consumer;
        consumer.component_next = component;
        component = &consumer;
      }
    }
  }
  while (component != nullptr) {
    auto& current = *component;
    component = current.component_next;
    current.component_next = nullptr;
    current.work_next = nullptr;
    if (!observed) {
      ReleaseObserver(current);
    }
  }
}

void ReactiveGraph::Reconcile() noexcept {
  // GC 可以在摘边/激活尚未完成时移除旧根；最外层准备退出后立即消费延后退订。
  if (active_preparations_ != 0) {
    return;
  }
  while (reconcile_ != nullptr) {
    auto* root = reconcile_;
    internal::UnlinkIntrusive(*root, &ReactiveObserver::reconcile_next,
                              &ReactiveObserver::reconcile_previous);
    if (root->subscription != nullptr || root->executing) {
      continue;
    }
    if (ComputationSource(*root->computation).subscribers == nullptr) {
      ReleaseObserver(*root);
      continue;
    }
    if (root->cycle_possible && root->cycle_checked != cycle_revision_) {
      std::ignore = ScanComputedConsumers(*root);
    }
    if (root->cycle_possible) {
      CollectCycleRegion(*root);
    }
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
  ReactiveObserver* work = nullptr;
  const auto append = [&](ReactiveEdge* first, ReactiveInvalidation invalidation) {
    for (auto* edge = first; edge != nullptr; edge = edge->source_next) {
      auto& consumer = *edge->consumer;
      if (consumer.binding != nullptr) {
        consumer.binding->dirty = true;
      }
      if (consumer.invalidation == ReactiveInvalidation::Clean) {
        consumer.invalidation = invalidation;
        Queue(consumer);
        consumer.work_next = work;
        work = &consumer;
      } else if (invalidation == ReactiveInvalidation::Dirty) {
        consumer.invalidation = ReactiveInvalidation::Dirty;
      }
    }
  };
  auto& sources = *isolate_->reactivity().sources_;
  append(sources.Subscribers(source, declaration), ReactiveInvalidation::Dirty);
  while (work != nullptr) {
    auto& current = *work;
    work = current.work_next;
    current.work_next = nullptr;
    append(ComputationSource(*current.computation).subscribers, ReactiveInvalidation::Pending);
  }
}

void ReactiveGraph::ConfirmChange(const HeapObject& computation) noexcept {
  for (auto* edge = ComputationSource(computation).subscribers; edge != nullptr;
       edge = edge->source_next) {
    auto& consumer = *edge->consumer;
    if (consumer.invalidation == ReactiveInvalidation::Pending) {
      consumer.invalidation = ReactiveInvalidation::Dirty;
      // 已固定到本波的观察者不能再次插入候选链表；源失效已负责本波排队。
      if (consumer.prepared_previous == nullptr && !consumer.executing) {
        Queue(consumer);
      }
    }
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
  Reconcile();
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
  ScheduleReconciliation(node);
  if (node.binding != nullptr) {
    node.binding->active = false;
    node.binding->effect_pending = false;
  }
  RemoveDependencies(node);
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
