#include "runtime/reactivity/native_watch.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <utility>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/async/execution_context.h"
#include "runtime/async/future.h"
#include "runtime/async/future_operations.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_instance.h"
#include "runtime/native/native_stack.h"
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/binding_storage.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/native_scope.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {

// 一波投递复用同一捕获实例的空闲执行；跨程序或版本时先销毁旧执行再重新保根。
// 每个独立调用先清理上次异常；生成代码仍逐次建立并退出自己的逻辑帧。
class ReactiveWaveExecution final {
 public:
  NativeExecution& Bind(HeapObject& state) {
    if (!current_ || current_->instance.state().front().AsObject() != &state) {
      current_.emplace(state);
    }
    auto& execution = current_->execution;
    execution.ResetInvocation();
    return execution;
  }

 private:
  struct Borrow final {
    explicit Borrow(HeapObject& state)
        : instance(NativeInstance::Borrow(state)), execution(instance) {}
    NativeInstance instance;
    NativeExecution execution;
  };
  std::optional<Borrow> current_;
};

class ReactiveGraph::RunOverride final {
 public:
  RunOverride(FutureScheduler& scheduler, std::shared_ptr<FutureTaskRun> run) noexcept
      : scheduler_(&scheduler),
        run_(std::move(run)),
        previous_(std::exchange(scheduler.run_, run_)) {}
  ~RunOverride() {
    if (scheduler_->run_ == run_ && (previous_ == nullptr || !previous_->closed)) {
      scheduler_->run_ = std::move(previous_);
    }
  }
  RunOverride(const RunOverride&) = delete;
  RunOverride& operator=(const RunOverride&) = delete;
  RunOverride(RunOverride&&) = delete;
  RunOverride& operator=(RunOverride&&) = delete;

 private:
  FutureScheduler* scheduler_;
  std::shared_ptr<FutureTaskRun> run_;
  std::shared_ptr<FutureTaskRun> previous_;
};

namespace {

using reactive_internal::Read;
using reactive_internal::Store;
using CellField = ComputedStorageField;
using WatchField = WatchStorageField;

class DeliveryScope final {
 public:
  DeliveryScope(bool& delivering, NativeControlState& control) noexcept
      : delivering_(&delivering), control_(&control) {
    delivering = true;
    ++control.reactive_scopes;
  }
  ~DeliveryScope() {
    *delivering_ = false;
    --control_->reactive_scopes;
  }
  DeliveryScope(const DeliveryScope&) = delete;
  DeliveryScope& operator=(const DeliveryScope&) = delete;
  DeliveryScope(DeliveryScope&&) = delete;
  DeliveryScope& operator=(DeliveryScope&&) = delete;

 private:
  bool* delivering_;
  NativeControlState* control_;
};

void ReportFailure(NativeExecution& execution, ExecutionStatus status) {
  auto& isolate = execution.isolate();
  Future failure(&isolate.scheduler());
  failure.AttachHeap(isolate.heap());
  CompleteFutureError(isolate, failure, execution.ExceptionPayload(),
                      execution.FailureDiagnostic(status));
  std::ignore = execution.TakeException();
}

void ReportBlockedFailure(NativeExecution& execution,
                          ExecutionStatus status,
                          ExecutionStatus& blocked_status) {
  if (status == ExecutionStatus::OutOfMemory && blocked_status != status) {
    blocked_status = status;
    ReportFailure(execution, status);
  }
}

void InvokeWatchCallback(NativeExecution& execution,
                         Value callback,
                         std::span<const Value> arguments) {
  execution.isolate().reactivity().RecordWatchCallback();
  const auto invoked = InvokeNativeCallable(execution, callback, arguments);
  if (!invoked) {
    ReportFailure(execution, invoked.error());
  }
}

}  // namespace

std::expected<Value, ExecutionStatus> CreateReactiveWatch(
    NativeExecution& execution,
    Value read,
    Value callback,
    std::uint32_t layout,
    std::optional<ReactiveListWatchLayouts> list) {
  if (Heap::FindNominalObject(read, NominalKind::ReactiveRead) == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& isolate = execution.isolate();
  auto& context = isolate.reactivity();
  if (context.phase() != ReactivePhase::Execution) {
    return std::unexpected(ExecutionStatus::ReactiveReadOnly);
  }
  const NativeInitializationScope initialization(isolate.native_control());
  auto& heap = isolate.heap();
  std::array roots{read, callback, Value::Null()};
  const RootRange rooted(heap, roots.data(), roots.size(), std::nullopt);
  const auto graph = context.EnsureGraph();
  if (!graph) {
    return std::unexpected(graph.error());
  }
  auto* subscription = heap.AllocateInstance(*execution.instance().layouts().classes[layout]);
  if (subscription == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  roots[2] = Value::Object(subscription);
  heap.WriteRootBarrier(std::span(roots).last(1));
  auto* computation = heap.AllocateInstance(context.computation_layout());
  if (computation == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  Store(heap, *subscription, WatchField::Computation, Value::Object(computation));
  Store(heap, *subscription, WatchField::Callback, callback);
  Store(heap, *computation, CellField::Function, read);
  if (list) {
    reactive_internal::SetComputedFlag(heap, *computation, ComputedState::Flag::ListWatch);
    Store(heap, *subscription, WatchField::ListProgram, execution.instance().state().front());
    auto* batches = heap.AllocateArray(isolate.dynamic_array_layout(), 0);
    if (batches == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
    Store(heap, *subscription, WatchField::ListBatches, Value::Object(batches));
  }
  const auto observed = context.ObserveComputationSource(*computation);
  if (!observed) {
    return std::unexpected(observed.error());
  }
  const auto initial = ReadComputed(execution, *computation);
  if (!initial) {
    return std::unexpected(initial.error());
  }
  Store(heap, *subscription, WatchField::Baseline, *initial);
  const auto activated = (*graph)->ActivateWatch(*computation, *subscription, list);
  if (!activated) {
    return std::unexpected(activated.error());
  }
  return roots[2];
}

void DisposeReactiveWatch(NativeExecution& execution, HeapObject& subscription) noexcept {
  if (auto* graph = execution.isolate().reactivity().graph()) {
    graph->Dispose(subscription);
  }
}

bool ReactiveGraph::HasPending() const noexcept {
  const auto& context = isolate_->reactivity();
  return HasQueuedWork() && !delivering_ && !suspended_ && context.update_depth() == 0 &&
         context.phase() == ReactivePhase::Execution &&
         isolate_->native_control().state().host_execution == nullptr;
}

bool ReactiveGraph::IsDeliveringEffects() const noexcept {
  return delivering_ && isolate_->reactivity().phase() == ReactivePhase::Execution;
}

ExecutionStatus ReactiveGraph::PrepareWatcher(ReactiveObserver& node,
                                              ReactiveWaveExecution& wave_execution) {
  auto& delivery = node.delivery();
  auto& computation = *node.computation;
  // 共享校验段可能保留挂起波次尚未交付的结果，仍须和订阅基线比较。
  const auto shared_validation = reactive_internal::ValidationSegmentHead(computation) != nullptr;
  if (node.binding == nullptr &&
      (shared_validation || node.reads_ready_computed || node.watch_counter != nullptr) &&
      TryRefreshWatchResult(*isolate_, node)) {
    if (node.reconsider_validation_segment) {
      BindValidationSegment(node);
    }
    if (shared_validation && delivery.changed) {
      PrepareWatchValue(node, Read(computation, CellField::Value));
    } else {
      delivery.changed = false;
      delivery.prepared_status = ExecutionStatus::Returned;
      delivery.blocked_status = ExecutionStatus::Returned;
    }
    return ExecutionStatus::Returned;
  }
  auto& scheduler = isolate_->scheduler();
  const RunOverride run(scheduler, delivery.run.lock());
  const ExecutionContextScope origin(scheduler, delivery.context);
  const auto function = Read(computation, CellField::Function);
  auto& execution = wave_execution.Bind(*Heap::NativeEnvironment(*function.AsObject()));
  // 候选队列已保根，波次不收集外层依赖；保留刷新中的失效、循环及失败边界。
  const auto value = RefreshComputed(execution, computation);
  if (node.subscription == nullptr) {
    return ExecutionStatus::Returned;
  }
  auto* list = delivery.list;
  if (value) {
    if (node.reconsider_validation_segment) {
      BindValidationSegment(node);
    }
    if (list == nullptr) {
      PrepareWatchValue(node, *value);
      return ExecutionStatus::Returned;
    }
  }
  const auto status = value ? PrepareListWatch(node, *list, *value) : value.error();
  if (status == ExecutionStatus::Returned) {
    return status;
  }
  if (IsUncacheableReactiveFailure(status)) {
    ReportBlockedFailure(execution, status, delivery.blocked_status);
    return status;
  }
  delivery.prepared_version = reactive_internal::ComputationSource(*node.computation).stamp.version;
  delivery.prepared_status = status;
  delivery.changed = false;
  delivery.StorePreparedValue(isolate_->heap(), execution.TakeException());
  return ExecutionStatus::Returned;
}

void ReactiveGraph::PrepareWatchValue(ReactiveObserver& node, Value value) noexcept {
  auto& delivery = node.delivery();
  const auto* binding = node.binding;
  delivery.changed =
      !IsSameReactiveValue(value, Read(*node.subscription, WatchField::Baseline)) ||
      (binding != nullptr && (!binding->initialized || (binding->list_commit && binding->dirty)));
  delivery.prepared_status = ExecutionStatus::Returned;
  delivery.blocked_status = ExecutionStatus::Returned;
  if (delivery.changed) {
    delivery.StorePreparedValue(isolate_->heap(), value);
    if (binding != nullptr) {
      delivery.prepared_version =
          reactive_internal::ComputationSource(*node.computation).stamp.version;
    }
  }
}

void ReactiveGraph::DeliverWatcher(ReactiveObserver& node, ReactiveWaveExecution& wave_execution) {
  auto& delivery = node.delivery();
  if (delivery.prepared_status == ExecutionStatus::Returned &&
      (node.binding == nullptr ? !delivery.changed : !node.binding->effect_pending)) {
    return;
  }
  auto& scheduler = isolate_->scheduler();
  const RunOverride run(scheduler, delivery.run.lock());
  const ExecutionContextScope origin(scheduler, delivery.context);
  auto& subscription = *node.subscription;
  const auto callback = Read(subscription, WatchField::Callback);
  const auto callable =
      node.binding == nullptr ? callback : Read(*node.computation, CellField::Function);
  auto& execution = wave_execution.Bind(*Heap::NativeEnvironment(*callable.AsObject()));
  auto& heap = isolate_->heap();
  if (delivery.prepared_status != ExecutionStatus::Returned) {
    const auto version = delivery.prepared_version;
    if (delivery.reported_failure != version) {
      delivery.reported_failure = version;
      const auto status =
          execution.RestoreFailure(delivery.prepared_status, delivery.prepared_value());
      ReportFailure(execution, status);
    }
  }
  const auto owner = ReactiveSubscriptionScope(subscription);
  RootRange owner_root(std::nullopt);
  auto* scope = owner.AsObjectOrNull();
  // 副作用可销毁作用域并断开订阅的所有者引用。
  if (scope != nullptr) {
    owner_root.Attach(heap, &owner, 1);
  }
  auto& context = isolate_->reactivity();
  const ReactiveScopeFrame frame(context, scope);
  if (node.binding != nullptr) {
    auto& state = *node.binding;
    if (state.effect_pending) {
      state.effect_pending = false;
      if (state.callbacks.effect) {
        state.callbacks.effect();
      }
    }
  } else if (delivery.prepared_status == ExecutionStatus::Returned && delivery.changed &&
             delivery.list != nullptr) {
    DeliverListWatch(node, execution, callback);
  } else if (delivery.prepared_status == ExecutionStatus::Returned && delivery.changed) {
    const std::array arguments{
        delivery.prepared_value(),
        Read(subscription, WatchField::Baseline),
    };
    const RootRange roots(heap, arguments.data(), arguments.size(), std::nullopt);
    // 基准先提交；用户回调失败也不重放已经发生的副作用。
    Store(heap, subscription, WatchField::Baseline, arguments[0]);
    delivery.changed = false;
    InvokeWatchCallback(execution, callback, arguments);
  }
}

void ReactiveGraph::DeliverListWatch(ReactiveObserver& node,
                                     NativeExecution& execution,
                                     Value callback) {
  auto& heap = isolate_->heap();
  const auto retained = Read(*node.subscription, WatchField::ListBatches);
  const RootRange roots(heap, &retained, 1, std::nullopt);
  auto& batches = *retained.AsObject();
  const auto count = *Heap::ArrayLength(batches);
  node.delivery().changed = false;
  for (std::uint32_t index = 0; index < count && node.subscription != nullptr; ++index) {
    const auto batch = *heap.GetElement(batches, index);
    execution.ResetInvocation();
    InvokeWatchCallback(execution, callback, std::span(&batch, 1));
  }
  std::ignore = Heap::ClearArray(batches);
}

void ReactiveGraph::AppendPendingToPrepared() noexcept {
  auto* const first = pending_;
  *prepared_tail_ = first;
  for (auto* node = first; node != nullptr;) {
    auto* const next = node->pending_next;
    node->pending_next = nullptr;
    node->pending_previous = nullptr;
    node->prepared_previous = prepared_tail_;
    node->prepared_next = next;
    prepared_tail_ = &node->prepared_next;
    node = next;
  }
  pending_ = nullptr;
  pending_tail_ = &pending_;
}

std::expected<ReactiveGraph::PreparedBindings, ExecutionStatus> ReactiveGraph::PreparePending(
    ReactiveWaveExecution& wave_execution) {
  auto bindings = PreparedBindings::None;
  while (pending_ != nullptr) {
    auto* node = pending_;
    // 只固定本次只读阶段已有的队列；用户副作用产生的新失效属于下一波。
    AppendPendingToPrepared();
    while (node != nullptr) {
      auto status = isolate_->native_control().Poll();
      if (status == ExecutionStatus::Returned) {
        node->executing = true;
        status = PrepareWatcher(*node, wave_execution);
        node->executing = false;
      }
      auto* next = node->prepared_next;
      if (node->subscription == nullptr) {
        ReleaseObserver(*node);
      } else if (node->binding != nullptr) {
        bindings = PreparedBindings::Present;
      }
      if (status != ExecutionStatus::Returned) {
        return std::unexpected(status);
      }
      node = next;
    }
  }
  return bindings;
}

ExecutionStatus ReactiveGraph::CommitBinding(ReactiveObserver& node,
                                             ReactiveWaveExecution& wave_execution) {
  auto& delivery = node.delivery();
  auto* state = node.binding;
  if (state == nullptr || !state->active || !state->dirty ||
      delivery.prepared_status != ExecutionStatus::Returned) {
    return ExecutionStatus::Returned;
  }
  if (!delivery.changed) {
    state->dirty = false;
    return ExecutionStatus::Returned;
  }
  auto& scheduler = isolate_->scheduler();
  const RunOverride run(scheduler, delivery.run.lock());
  const ExecutionContextScope origin(scheduler, delivery.context);
  const auto value = delivery.prepared_value();
  const auto function = Read(*node.computation, CellField::Function);
  auto& execution = wave_execution.Bind(*Heap::NativeEnvironment(*function.AsObject()));
  const auto committed = state->list_commit ? CommitListBinding(execution, *state, value)
                                            : state->callbacks.commit(execution, value);
  if (node.subscription == nullptr) {
    return ExecutionStatus::Returned;
  }
  if (!committed) {
    const auto status = committed.error();
    if (IsUncacheableReactiveFailure(status)) {
      ReportBlockedFailure(execution, status, state->blocked_status);
      return status;
    }
    delivery.prepared_status = status;
    delivery.StorePreparedValue(isolate_->heap(), execution.TakeException());
    return ExecutionStatus::Returned;
  }
  state->dirty = false;
  state->blocked_status = ExecutionStatus::Returned;
  state->initialized = true;
  state->effect_pending = state->effect_pending || *committed == ReactiveCommit::Changed;
  Store(isolate_->heap(), *node.subscription, WatchField::Baseline, value);
  return ExecutionStatus::Returned;
}

std::expected<ReactiveCommit, ExecutionStatus> ReactiveGraph::CommitListBinding(
    NativeExecution& execution,
    ReactiveBindingState& state,
    Value value) {
  if (value.IsNull()) {
    const auto committed = state.list_commit(execution, std::nullopt);
    if (committed && state.active) {
      state.list_subscription.reset();
    }
    return committed;
  }
  const auto observed = ObserveList(state.list_subscription, *value.AsObject());
  if (!observed) {
    return std::unexpected(observed.error());
  }
  auto& subscription = *observed->subscription;
  while (state.active) {
    const auto next = subscription.Next();
    if (!next) {
      return std::unexpected(next.error());
    }
    if (!*next) {
      break;
    }
    const auto version = (**next).end_version();
    const auto committed = state.list_commit(execution, *next);
    if (!committed || !state.active) {
      return committed;
    }
    state.effect_pending = state.effect_pending || *committed == ReactiveCommit::Changed;
    const auto acknowledged = subscription.Acknowledge(version);
    if (!acknowledged) {
      return std::unexpected(acknowledged.error());
    }
  }
  return ReactiveCommit::Unchanged;
}

ExecutionStatus ReactiveGraph::CommitPrepared(ReactiveWaveExecution& wave_execution) {
  for (auto* node = prepared_; node != nullptr;) {
    node->executing = true;
    auto status = isolate_->native_control().Poll();
    if (status == ExecutionStatus::Returned) {
      status = CommitBinding(*node, wave_execution);
    }
    if (status == ExecutionStatus::Returned && pending_ != nullptr) {
      // 提交中新建的挂载先完成只读求值，再开始任何用户副作用。
      const auto prepared = PreparePending(wave_execution);
      status = prepared ? ExecutionStatus::Returned : prepared.error();
    }
    auto* next = node->prepared_next;
    node->executing = false;
    if (node->subscription == nullptr) {
      ReleaseObserver(*node);
    }
    if (status != ExecutionStatus::Returned) {
      return status;
    }
    node = next;
  }
  return ExecutionStatus::Returned;
}

void ReactiveGraph::SuspendPrepared() noexcept {
  // 已提交的宿主模型保留其进度；候选保根，未消费项在下一次显式 pump 重试。
  while (prepared_ != nullptr) {
    auto& retry = *prepared_;
    internal::UnlinkIntrusive(retry, &ReactiveObserver::prepared_next,
                              &ReactiveObserver::prepared_previous);
    Queue(retry);
  }
  prepared_tail_ = &prepared_;
  suspended_ = true;
}

void ReactiveGraph::DeliverCleanup() {
  while (retired_ != nullptr) {
    auto& state = *retired_;
    retired_ = state.retired_next;
    if (retired_ == nullptr) {
      retired_tail_ = &retired_;
    }
    state.retired_next = nullptr;
    auto& scheduler = isolate_->scheduler();
    {
      const RunOverride run(scheduler, state.run.lock());
      const ExecutionContextScope origin(scheduler, state.context);
      state.callbacks.cleanup();
    }
    state.Release();
  }
}

ReactiveGraph::ReadyWave ReactiveGraph::ConfirmReadyWave() noexcept {
  auto* first = pending_;
  if (first == nullptr || !first->reads_ready_computed || prepared_ != nullptr ||
      retired_ != nullptr) {
    return ReadyWave::NeedsPreparation;
  }
  auto& control = isolate_->native_control();
  const auto& state = control.state();
  const auto limit = CachedNativeStackLimit(state);
  if (state.requests->Load(std::memory_order_relaxed) != 0 ||
      limit == NativeControlState::kUnknownStackLimit ||
      !HasNativeStackBudget(limit + kNativeStackReserveBytes)) {
    return ReadyWave::NeedsPreparation;
  }
  auto& heap = isolate_->heap();
  for (auto* node = first; node != nullptr; node = node->pending_next) {
    if (control.Poll() != ExecutionStatus::Returned) {
      suspended_ = true;
      return ReadyWave::Confirmed;
    }
    if (!node->reads_ready_computed || node->binding != nullptr ||
        node->reconsider_validation_segment || node->delivery().changed) {
      return ReadyWave::NeedsPreparation;
    }
    auto& cell = *node->computation;
    auto watch = reactive_internal::ReadComputedState(cell);
    if (!watch.has_ready_cache() || watch.HasFlag(ComputedState::Flag::ValidationSegment)) {
      return ReadyWave::NeedsPreparation;
    }
    auto& record = *reactive_internal::DependencyHead(cell);
    const auto& source = *record.source;
    const auto upstream = reactive_internal::ReadComputedState(*source.owner);
    if (!upstream.has_ready_cache() || upstream.invalidation() != ReactiveInvalidation::Clean ||
        upstream.HasFlag(ComputedState::Flag::ValidationSegment)) {
      return ReadyWave::NeedsPreparation;
    }
    // 已绑定的 getter 读取这一条 computed 后返回常量。它不分配，也不调用用户代码。
    record.version = source.stamp.version;
    watch.SetInvalidation(ReactiveInvalidation::Clean);
    reactive_internal::StoreComputedState(heap, cell, watch);
  }
  if (control.Poll() != ExecutionStatus::Returned) {
    suspended_ = true;
    return ReadyWave::Confirmed;
  }
  CompleteReadyWave();
  return ReadyWave::Confirmed;
}

void ReactiveGraph::CompleteReadyWave() noexcept {
  auto* first = std::exchange(pending_, nullptr);
  pending_tail_ = &pending_;
  for (auto* node = first; node != nullptr;) {
    auto* next = std::exchange(node->pending_next, nullptr);
    node->pending_previous = nullptr;
    auto& candidate = node->delivery();
    candidate.prepared_status = ExecutionStatus::Returned;
    candidate.blocked_status = ExecutionStatus::Returned;
    ReleaseRetained(*node);
    node = next;
  }
}

void ReactiveGraph::DeliverWave() {
  if (ConfirmReadyWave() == ReadyWave::Confirmed) {
    return;
  }
  auto& control = isolate_->native_control();
  const DeliveryScope delivery(delivering_, control.state());
  auto& context = isolate_->reactivity();
  if (auto* node = pending_;
      node != nullptr && node->pending_next == nullptr && prepared_ == nullptr &&
      retired_ == nullptr && node->binding == nullptr && !node->reconsider_validation_segment &&
      !node->delivery().changed &&
      (node->reads_ready_computed || node->watch_counter != nullptr ||
       reactive_internal::ValidationSegmentHead(*node->computation) != nullptr)) {
    const auto commit = ReactiveReadScope::Commit(context);
    if (control.Poll() == ExecutionStatus::Returned && TryRefreshWatchResult(*isolate_, *node)) {
      if (control.Poll() != ExecutionStatus::Returned) {
        suspended_ = true;
        return;
      }
      // 已交付基准仍匹配当前缓存。没有追加候选时直接消费本次排队的根。
      if (node->pending_next == nullptr) {
        CompleteReadyWave();
        return;
      }
    }
  }
  ReactiveWaveExecution wave_execution;
  {
    const auto commit = ReactiveReadScope::Commit(context);
    const auto prepared = PreparePending(wave_execution);
    if (!prepared ||
        (*prepared == PreparedBindings::Present ? CommitPrepared(wave_execution)
                                                : control.Poll()) != ExecutionStatus::Returned) {
      SuspendPrepared();
      return;
    }
  }
  while (prepared_ != nullptr) {
    auto& node = *prepared_;
    if (node.prepared_next == nullptr) {
      prepared_tail_ = &prepared_;
    }
    internal::UnlinkIntrusive(node, &ReactiveObserver::prepared_next,
                              &ReactiveObserver::prepared_previous);
    const auto& candidate = node.delivery();
    // 已比较为相等的普通 watch 没有副作用，直接结束本波的保根。
    if (node.binding == nullptr && !candidate.changed &&
        candidate.prepared_status == ExecutionStatus::Returned) {
      ReleaseRetained(node);
      continue;
    }
    node.executing = true;
    delivering_watch_ = &node;
    DeliverWatcher(node, wave_execution);
    delivering_watch_ = nullptr;
    node.executing = false;
    if (node.subscription == nullptr) {
      ReleaseObserver(node);
    } else {
      ReleaseRetained(node);
    }
  }
  DeliverCleanup();
}

}  // namespace vela::runtime
