#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/async/execution_context.h"
#include "runtime/heap/heap.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
class NativeExecution;
class ReactiveWaveExecution;
struct HeapObject;
struct ReactiveObserver;
struct FutureTaskRun;
struct ReactiveBindingState;
enum class ReactiveCommit : std::uint8_t;
enum class ReactiveInvalidation : std::uint8_t { Clean, Pending, Dirty };

// 消费者使用已有的前向记录链，反向边只维护源订阅链，避免重复的消费者链。
// GC 在清扫前一次性撤销不可达消费者，不能等到记录释放后解链。
struct ReactiveEdge final {
  ReactiveObserver* consumer = nullptr;
  ReactiveEdge* source_next = nullptr;
  HeapObject* record = nullptr;
  ReactiveEdge* source_previous = nullptr;
  std::uint64_t activation = 0;
  bool computed = false;
};

struct ReactiveObserver final {
  ReactiveObserver(Isolate& isolate, HeapObject& computation, HeapObject* subscription) noexcept;
  HeapObject* computation;
  HeapObject* subscription;
  std::size_t dependency_count = 0;
  HeapObject* pending_dependencies = nullptr;
  ReactiveObserver* next = nullptr;
  ReactiveObserver** previous = nullptr;
  ReactiveObserver* work_next = nullptr;
  ReactiveObserver* component_next = nullptr;
  ReactiveObserver* reconcile_next = nullptr;
  ReactiveObserver** reconcile_previous = nullptr;
  ReactiveObserver* pending_next = nullptr;
  ReactiveObserver** pending_previous = nullptr;
  ReactiveObserver* prepared_next = nullptr;
  ReactiveObserver** prepared_previous = nullptr;
  std::uint64_t activation = 0;
  std::uint64_t traversal = 0;
  std::uint64_t cycle_checked = 0;
  std::size_t computed_consumers = 0;
  std::uint64_t reported_failure = 0;
  std::uint64_t prepared_version = 0;
  ExecutionStatus prepared_status = ExecutionStatus::Returned;
  ExecutionStatus blocked_status = ExecutionStatus::Returned;
  bool is_watch = false;
  bool changed = false;
  bool executing = false;
  bool cycle_possible = false;
  ReactiveInvalidation invalidation = ReactiveInvalidation::Clean;
  std::array<Value, 2> retained;
  RootRange root;
  std::optional<ExecutionContext> context;
  std::weak_ptr<FutureTaskRun> run;
  ReactiveBindingState* binding = nullptr;
};

// Isolate 独占的弱反向图。只有待交付的订阅获得临时根；休眠计算不创建节点或边。
class ReactiveGraph final {
 public:
  explicit ReactiveGraph(Isolate& isolate) noexcept : isolate_(&isolate) {}
  ~ReactiveGraph();
  ReactiveGraph(const ReactiveGraph&) = delete;
  ReactiveGraph& operator=(const ReactiveGraph&) = delete;
  ReactiveGraph(ReactiveGraph&&) = delete;
  ReactiveGraph& operator=(ReactiveGraph&&) = delete;

  [[nodiscard]] std::expected<void, ExecutionStatus> ActivateWatch(HeapObject& computation,
                                                                   HeapObject& subscription);
  [[nodiscard]] std::expected<void, ExecutionStatus> ActivateBinding(HeapObject& computation,
                                                                     HeapObject& subscription,
                                                                     ReactiveBindingState& state);
  [[nodiscard]] static bool ObservesList(const HeapObject& computation) noexcept;
  [[nodiscard]] std::expected<void, ExecutionStatus> PrepareDependencies(HeapObject& computation,
                                                                         ExecutionStatus status);
  void ForgetDependency(HeapObject& record) noexcept;
  void Reconcile() noexcept;
  void Invalidate(const HeapObject& source, DeclarationId declaration) noexcept;
  void ConfirmChange(const HeapObject& computation) noexcept;
  void BeforeSweep() noexcept;
  void Dispose(HeapObject& subscription) noexcept;
  void Rebind(HeapObject& subscription, Value read) noexcept;
  [[nodiscard]] bool IsDeliveringEffects() const noexcept;
  void CloseRun(const FutureTaskRun& run) noexcept;
  void Shutdown() noexcept;
  [[nodiscard]] std::size_t observer_count() const noexcept { return observer_count_; }
  [[nodiscard]] std::size_t edge_count() const noexcept { return edge_count_; }

  [[nodiscard]] bool HasPending() const noexcept;
  void ResumePending() noexcept;
  void DeliverWave();

 private:
  enum class DependencyPreparation : std::uint8_t { All, New };
  [[nodiscard]] std::expected<ReactiveObserver*, ExecutionStatus> CreateObserver(
      HeapObject& computation,
      HeapObject* subscription);
  [[nodiscard]] std::expected<void, ExecutionStatus>
  PrepareEdges(ReactiveObserver& root, ExecutionStatus status, DependencyPreparation preparation);
  [[nodiscard]] std::expected<void, ExecutionStatus> AddEdge(ReactiveObserver& node,
                                                             HeapObject& record,
                                                             ReactiveObserver*& work);
  void RemoveEdge(ReactiveEdge& edge) noexcept;
  void RemoveDependencies(ReactiveObserver& node) noexcept;
  void ReleaseObserver(ReactiveObserver& node) noexcept;
  void DetachSubscription(ReactiveObserver& node) noexcept;
  void ScheduleReconciliation(ReactiveObserver& node) noexcept;
  [[nodiscard]] std::uint64_t ScanComputedConsumers(ReactiveObserver& root) noexcept;
  void MarkCycleRegion(ReactiveObserver& consumer, ReactiveObserver& source) noexcept;
  void CollectCycleRegion(ReactiveObserver& root) noexcept;
  void RollbackActivation() noexcept;
  void Queue(ReactiveObserver& node) noexcept;
  static void ReleaseRetained(ReactiveObserver& node) noexcept;
  [[nodiscard]] ExecutionStatus PrepareWatcher(ReactiveObserver& node,
                                               ReactiveWaveExecution& wave_execution);
  void DeliverWatcher(ReactiveObserver& node, ReactiveWaveExecution& wave_execution);
  [[nodiscard]] ExecutionStatus CommitBinding(ReactiveObserver& node,
                                              ReactiveWaveExecution& wave_execution);
  [[nodiscard]] std::expected<ReactiveCommit, ExecutionStatus>
  CommitListBinding(NativeExecution& execution, ReactiveBindingState& state, Value value);
  void RetireBinding(ReactiveBindingState& state) noexcept;
  void DeliverCleanup();
  [[nodiscard]] ExecutionStatus PreparePending(ReactiveWaveExecution& wave_execution);
  [[nodiscard]] ExecutionStatus CommitPrepared(ReactiveWaveExecution& wave_execution);
  void SuspendPrepared() noexcept;

  Isolate* isolate_;
  ReactiveObserver* observers_ = nullptr;
  ReactiveObserver* reconcile_ = nullptr;
  ReactiveObserver* pending_ = nullptr;
  ReactiveObserver** pending_tail_ = &pending_;
  ReactiveObserver* prepared_ = nullptr;
  ReactiveObserver** prepared_tail_ = &prepared_;
  std::size_t observer_count_ = 0;
  std::size_t edge_count_ = 0;
  std::uint64_t activation_ = 0;
  std::uint64_t traversal_ = 0;
  std::uint64_t cycle_revision_ = 0;
  bool delivering_ = false;
  bool suspended_ = false;
  bool shutting_down_ = false;
  std::size_t active_preparations_ = 0;
  ReactiveBindingState* retired_ = nullptr;
  ReactiveBindingState** retired_tail_ = &retired_;
};

}  // namespace vela::runtime
