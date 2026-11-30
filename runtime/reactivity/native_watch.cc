#include "runtime/reactivity/native_watch.h"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <utility>

#include <absl/cleanup/cleanup.h>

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
#include "runtime/reactivity/binding.h"
#include "runtime/reactivity/binding_storage.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/storage.h"
#include "runtime/reactivity/value_comparison.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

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

}  // namespace

std::expected<Value, ExecutionStatus> CreateReactiveWatch(NativeExecution& execution,
                                                          Value read,
                                                          Value callback,
                                                          std::uint32_t layout) {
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
  Store(heap, *subscription, WatchField::Candidate, Value::Null());
  Store(heap, *subscription, WatchField::Failure, Value::Null());
  Store(heap, *computation, CellField::Function, read);
  const auto initial = ReadComputed(execution, *computation);
  if (!initial) {
    return std::unexpected(initial.error());
  }
  Store(heap, *subscription, WatchField::Baseline, *initial);
  const auto activated = (*graph)->ActivateWatch(*computation, *subscription);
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
  return (pending_ != nullptr || retired_ != nullptr) && !delivering_ && !suspended_ &&
         context.update_depth() == 0 && context.phase() == ReactivePhase::Execution &&
         isolate_->native_control().state().host_execution == nullptr;
}

bool ReactiveGraph::IsDeliveringEffects() const noexcept {
  return delivering_ && isolate_->reactivity().phase() == ReactivePhase::Execution;
}

void ReactiveGraph::ResumePending() noexcept {
  if (!delivering_) {
    suspended_ = false;
  }
}

ExecutionStatus ReactiveGraph::PrepareWatcher(ReactiveObserver& node,
                                              ReactiveWaveExecution& wave_execution) {
  auto& scheduler = isolate_->scheduler();
  const auto run = node.run.lock();
  auto previous_run = std::exchange(scheduler.run_, run);
  const absl::Cleanup restore_run = [&] {
    if (scheduler.run_ == run && (previous_run == nullptr || !previous_run->closed)) {
      scheduler.run_ = std::move(previous_run);
    }
  };
  const ExecutionContextScope origin(isolate_->scheduler(), node.context);
  const auto function = Read(*node.computation, CellField::Function);
  auto& execution = wave_execution.Bind(*Heap::NativeEnvironment(*function.AsObject()));
  const auto value = ReadComputed(execution, *node.computation);
  if (node.subscription == nullptr) {
    return ExecutionStatus::Returned;
  }
  auto& heap = isolate_->heap();
  auto& subscription = *node.subscription;
  const auto version = isolate_->reactivity().SourceVersion(*node.computation, {});
  if (!version) {
    return ExecutionStatus::NativeFailure;
  }
  node.prepared_version = version->version;
  if (value) {
    Store(heap, subscription, WatchField::Candidate, *value);
    Store(heap, subscription, WatchField::Failure, Value::Null());
    node.changed = !IsSameReactiveValue(*value, Read(subscription, WatchField::Baseline)) ||
                   (node.binding != nullptr &&
                    (!node.binding->initialized ||
                     (node.binding->kind == ReactiveBindingKind::List && node.binding->dirty)));
    node.prepared_status = ExecutionStatus::Returned;
    node.blocked_status = ExecutionStatus::Returned;
    return ExecutionStatus::Returned;
  }
  const auto status = value.error();
  if (status == ExecutionStatus::OutOfMemory || status == ExecutionStatus::ExecutionStopped ||
      status == ExecutionStatus::ExecutionTimedOut) {
    if (status == ExecutionStatus::OutOfMemory && node.blocked_status != status) {
      node.blocked_status = status;
      ReportFailure(execution, status);
    }
    return status;
  }
  node.prepared_status = status;
  node.changed = false;
  Store(heap, subscription, WatchField::Failure, execution.TakeException());
  return ExecutionStatus::Returned;
}

void ReactiveGraph::DeliverWatcher(ReactiveObserver& node, ReactiveWaveExecution& wave_execution) {
  if (node.prepared_status == ExecutionStatus::Returned && !node.changed &&
      node.binding == nullptr) {
    return;
  }
  auto& scheduler = isolate_->scheduler();
  const auto run = node.run.lock();
  auto previous_run = std::exchange(scheduler.run_, run);
  const absl::Cleanup restore_run = [&] {
    if (scheduler.run_ == run && (previous_run == nullptr || !previous_run->closed)) {
      scheduler.run_ = std::move(previous_run);
    }
  };
  const ExecutionContextScope origin(isolate_->scheduler(), node.context);
  auto& subscription = *node.subscription;
  const auto callback = Read(subscription, WatchField::Callback);
  const auto callable =
      node.binding == nullptr ? callback : Read(*node.computation, CellField::Function);
  auto& execution = wave_execution.Bind(*Heap::NativeEnvironment(*callable.AsObject()));
  auto& heap = isolate_->heap();
  if (node.prepared_status != ExecutionStatus::Returned) {
    const auto version = node.prepared_version;
    if (node.reported_failure != version) {
      node.reported_failure = version;
      const auto error = Read(subscription, WatchField::Failure);
      ReportFailure(execution, error.IsNull() ? node.prepared_status : execution.Rethrow(error));
    }
  }
  if (node.binding != nullptr) {
    auto& state = *node.binding;
    if (state.effect_pending) {
      state.effect_pending = false;
      if (state.callbacks.effect) {
        state.callbacks.effect();
      }
    }
  } else if (node.prepared_status == ExecutionStatus::Returned && node.changed) {
    const std::array arguments{
        Read(subscription, WatchField::Candidate),
        Read(subscription, WatchField::Baseline),
    };
    const RootRange roots(heap, arguments.data(), arguments.size(), std::nullopt);
    // 基准先提交；用户回调失败也不重放已经发生的副作用。
    Store(heap, subscription, WatchField::Baseline, arguments[0]);
    isolate_->reactivity().RecordWatchCallback();
    const auto invoked = InvokeNativeCallable(execution, callback, arguments);
    if (!invoked) {
      ReportFailure(execution, invoked.error());
    }
  }
}

ExecutionStatus ReactiveGraph::PreparePending(ReactiveWaveExecution& wave_execution) {
  while (pending_ != nullptr) {
    auto* node = pending_;
    // 只固定本次只读阶段已有的队列；用户副作用产生的新失效属于下一波。
    while (pending_ != nullptr) {
      auto& current = *pending_;
      if (current.pending_next == nullptr) {
        pending_tail_ = &pending_;
      }
      internal::UnlinkIntrusive(current, &ReactiveObserver::pending_next,
                                &ReactiveObserver::pending_previous);
      current.prepared_previous = prepared_tail_;
      *prepared_tail_ = &current;
      prepared_tail_ = &current.prepared_next;
    }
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
      }
      if (status != ExecutionStatus::Returned) {
        return status;
      }
      node = next;
    }
  }
  return ExecutionStatus::Returned;
}

ExecutionStatus ReactiveGraph::CommitBinding(ReactiveObserver& node,
                                             ReactiveWaveExecution& wave_execution) {
  auto* state = node.binding;
  if (state == nullptr || !state->active || !state->dirty ||
      node.prepared_status != ExecutionStatus::Returned) {
    return ExecutionStatus::Returned;
  }
  if (!node.changed) {
    state->dirty = false;
    return ExecutionStatus::Returned;
  }
  auto& scheduler = isolate_->scheduler();
  const auto run = node.run.lock();
  auto previous_run = std::exchange(scheduler.run_, run);
  const absl::Cleanup restore_run = [&] {
    if (scheduler.run_ == run && (previous_run == nullptr || !previous_run->closed)) {
      scheduler.run_ = std::move(previous_run);
    }
  };
  const ExecutionContextScope origin(scheduler, node.context);
  const auto value = Read(*node.subscription, WatchField::Candidate);
  const auto function = Read(*node.computation, CellField::Function);
  auto& execution = wave_execution.Bind(*Heap::NativeEnvironment(*function.AsObject()));
  const auto committed = state->list_commit ? CommitListBinding(execution, *state, value)
                                            : state->callbacks.commit(execution, value);
  if (node.subscription == nullptr) {
    return ExecutionStatus::Returned;
  }
  if (!committed) {
    const auto status = committed.error();
    if (status == ExecutionStatus::OutOfMemory || status == ExecutionStatus::ExecutionStopped ||
        status == ExecutionStatus::ExecutionTimedOut) {
      if (status == ExecutionStatus::OutOfMemory && state->blocked_status != status) {
        state->blocked_status = status;
        ReportFailure(execution, status);
      }
      return status;
    }
    node.prepared_status = status;
    Store(isolate_->heap(), *node.subscription, WatchField::Failure, execution.TakeException());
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
      state.list_owner = nullptr;
    }
    return committed;
  }
  auto& list = *value.AsObject();
  if (state.list_owner != &list) {
    auto subscribed = ReactiveListSubscription::Subscribe(*isolate_, list);
    if (!subscribed) {
      return std::unexpected(subscribed.error());
    }
    state.list_subscription.emplace(std::move(*subscribed));
    state.list_owner = &list;
  }
  if (!state.list_subscription) {
    return std::unexpected(ExecutionStatus::NativeFailure);
  }
  auto& subscription = *state.list_subscription;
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
  auto* node = prepared_;
  while (node != nullptr) {
    node->executing = true;
    auto status = isolate_->native_control().Poll();
    if (status == ExecutionStatus::Returned) {
      status = CommitBinding(*node, wave_execution);
    }
    if (status == ExecutionStatus::Returned && pending_ != nullptr) {
      // 提交中新建的挂载先完成只读求值，再开始任何用户副作用。
      status = PreparePending(wave_execution);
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
    const auto run = state.run.lock();
    auto previous_run = std::exchange(scheduler.run_, run);
    {
      const ExecutionContextScope origin(scheduler, state.context);
      state.callbacks.cleanup();
    }
    if (scheduler.run_ == run && (previous_run == nullptr || !previous_run->closed)) {
      scheduler.run_ = std::move(previous_run);
    }
    state.Release();
  }
}

void ReactiveGraph::DeliverWave() {
  if (!HasPending()) {
    return;
  }
  const DeliveryScope delivery(delivering_, isolate_->native_control().state());
  ReactiveWaveExecution wave_execution;
  {
    const auto commit = ReactiveReadScope::Commit(isolate_->reactivity());
    if (PreparePending(wave_execution) != ExecutionStatus::Returned ||
        CommitPrepared(wave_execution) != ExecutionStatus::Returned) {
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
    node.executing = true;
    DeliverWatcher(node, wave_execution);
    node.executing = false;
    if (node.subscription == nullptr) {
      ReleaseObserver(node);
    } else {
      auto& subscription = *node.subscription;
      auto& heap = isolate_->heap();
      Store(heap, subscription, WatchField::Candidate, Value::Null());
      Store(heap, subscription, WatchField::Failure, Value::Null());
      ReleaseRetained(node);
    }
  }
  DeliverCleanup();
}

}  // namespace vela::runtime
