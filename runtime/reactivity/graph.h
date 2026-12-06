#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>

#include "base/execution_status.h"
#include "base/reactivity.h"
#include "runtime/async/execution_context.h"
#include "runtime/heap/heap.h"
#include "runtime/native/native_call.h"
#include "runtime/native/native_image.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class FutureScheduler;
class Isolate;
class NativeExecution;
class ReactiveWaveExecution;
struct HeapObject;
struct ReactiveDependency;
struct ReactiveObserver;
class ReactiveSubscribers;
struct ReactiveSourceRecord;
struct FutureTaskRun;
struct ReactiveBindingState;
enum class ReactiveCommit : std::uint8_t;

struct BoundReactiveRead final {
  NativeReactiveRead::Kind kind = NativeReactiveRead::Kind::None;
  std::uint8_t call_frames = 2;
  std::uint16_t repetitions = 0;
  std::uint32_t slot = 0;
  double operand = 0.0;
};

// getter 的不可变字段保活数组与计数器。读闭包是弱借用，清扫前取消失去根的绑定；
// 删除依赖边前取消记录借用。刷新仍核对数组中的闭包身份与读取顺序。
struct BoundReaderSum final {
  HeapObject* array;
  const ArrayLayout* layout;
  HeapObject* counter;
  std::uint32_t counter_slot;
  std::array<const HeapObject*, 2> readers;
  std::array<ReactiveDependency*, 2> records;
  std::array<std::uint32_t, 2> slots;
};

struct BoundReaderReduction final {
  static constexpr std::size_t kMaxInputs = 16;
  HeapObject* array;
  double initial;
  std::size_t size;
  std::array<const HeapObject*, kMaxInputs> readers;
  std::array<ReactiveDependency*, kMaxInputs> dependencies;
  [[nodiscard]] std::span<const HeapObject* const> reader_span() const noexcept {
    return std::span(readers).first(size);
  }
};

struct ReactiveListWatch final {
  ReactiveListWatchLayouts layouts;
  std::optional<ReactiveListSubscription> subscription;
};

struct ReactiveWatchDelivery final {
  ReactiveWatchDelivery(const std::optional<ExecutionContext>& context,
                        std::weak_ptr<FutureTaskRun> run) noexcept;
  // 候选值与失败载荷互斥，均只属于排队、准备或执行中的波次。
  [[nodiscard]] Value prepared_value() const noexcept { return retained.back(); }
  void StorePreparedValue(Heap& heap, Value value) noexcept {
    retained.back() = value;
    if (value.IsReference()) {
      heap.WriteRootBarrier(std::span(retained).last(1));
    }
  }
  std::uint64_t reported_failure = 0;
  std::uint64_t prepared_version = 0;
  ExecutionStatus prepared_status = ExecutionStatus::Returned;
  ExecutionStatus blocked_status = ExecutionStatus::Returned;
  bool changed = false;
  std::array<Value, 3> retained;
  std::optional<ExecutionContext> context;
  std::weak_ptr<FutureTaskRun> run;
  // 仅列表订阅在交付状态后构造列表观察状态。
  ReactiveListWatch* list = nullptr;
};

struct ReactiveObserver final {
  ReactiveObserver(HeapObject& computation, HeapObject* subscription) noexcept;
  void BindRead() noexcept;
  // 只有 watch 在节点后构造交付状态。
  [[nodiscard]] ReactiveWatchDelivery& delivery() noexcept {
    return *StorageAfter<ReactiveWatchDelivery>(*this);
  }
  // 缓存读取、失效传播和浅层确认共同访问的状态集中在前缀；交付上下文留在冷区。
  HeapObject* computation;
  HeapObject* subscription;
  ReactiveBindingState* binding = nullptr;
  ReactiveObserver* work_next = nullptr;
  // 段头借用唯一的观察者；边变更前先展开成员共享的待校验状态。
  ReactiveObserver* validation_watch = nullptr;
  ReactiveObserver* validation_next = nullptr;
  ReactiveObserver** pending_previous = nullptr;
  ReactiveObserver** prepared_previous = nullptr;
  bool executing = false;
  bool reads_ready_computed = false;
  std::size_t dependency_count = 0;
  ReactiveDependency* pending_dependencies = nullptr;
  // 函数值由 computation 保活；显式 Rebind 重新绑定，不跨回调借用图节点本身。
  NativeResolvedCallable evaluate;
  BoundReactiveRead fixed_read;
  // 闭包保活封闭全局存储；每次执行读取可替换的全局值。
  const Value* watch_counter = nullptr;
  std::uint32_t watch_counter_slot = 0;
  BoundReaderSum* reader_sum = nullptr;
  BoundReaderReduction* reader_reduction = nullptr;
  ReactiveObserver* next = nullptr;
  ReactiveObserver** previous = nullptr;
  ReactiveObserver* component_next = nullptr;
  ReactiveObserver* reconcile_next = nullptr;
  ReactiveObserver** reconcile_previous = nullptr;
  ReactiveDependency* reconciliation_input = nullptr;
  // 新建节点沿这条边接入已有观察者。仅在这条路径断开时查找其他订阅根。
  ReactiveDependency* observation_edge = nullptr;
  ReactiveObserver* pending_next = nullptr;
  ReactiveObserver* prepared_next = nullptr;
  std::uint64_t activation = 0;
  std::uint64_t traversal = 0;
  std::size_t validation_distance = 0;
  bool validation_adds_operand = false;
  bool reconsider_validation_segment = false;

  [[nodiscard]] bool HasPendingValidation(const ReactiveObserver& head) const noexcept {
    const auto* next_input = head.validation_next;
    return next_input != nullptr &&
           (head.validation_adds_operand ? validation_distance <= next_input->validation_distance
                                         : this != &head);
  }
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

  [[nodiscard]] std::expected<void, ExecutionStatus> ActivateWatch(
      HeapObject& computation,
      HeapObject& subscription,
      std::optional<ReactiveListWatchLayouts> list = std::nullopt);
  [[nodiscard]] std::expected<void, ExecutionStatus> ActivateBinding(HeapObject& computation,
                                                                     HeapObject& subscription,
                                                                     ReactiveBindingState& state);
  [[nodiscard]] std::expected<void, ExecutionStatus> PrepareDependencies(ReactiveObserver& node,
                                                                         ExecutionStatus status);
  void ForgetDependency(ReactiveDependency& record) noexcept { RemoveEdge(record); }
  void Reconcile() noexcept;
  void Invalidate(const ReactiveSourceRecord& source) noexcept;
  void ConfirmChange(const ReactiveSourceRecord& source, const HeapObject* pull_consumer) noexcept;
  void ExpandValidationSegment(ReactiveObserver& member) noexcept;
  void BeforeSweep() noexcept;
  void Dispose(HeapObject& subscription) noexcept;
  void Rebind(HeapObject& subscription, Value read) noexcept;
  [[nodiscard]] bool IsDeliveringEffects() const noexcept;
  void CloseRun(const FutureTaskRun& run) noexcept;
  void Shutdown() noexcept;
  [[nodiscard]] std::size_t observer_count() const noexcept { return observer_count_; }
  [[nodiscard]] std::size_t edge_count() const noexcept { return edge_count_; }
  [[nodiscard]] bool HasPending() const noexcept;

 private:
  friend class FutureScheduler;
  friend class Heap;
  class RunOverride;
  enum class DependencyPreparation : std::uint8_t { All, New };
  enum class PreparedBindings : std::uint8_t { None, Present };
  [[nodiscard]] bool HasQueuedWork() const noexcept {
    return pending_ != nullptr || retired_ != nullptr;
  }
  void ResumePending() noexcept {
    if (!delivering_) {
      suspended_ = false;
    }
  }
  void TraceQueuedRoots(Heap& heap) const noexcept;
  // 调度器在同一线程选定了波次，判断与交付之间未执行用户代码。
  void DeliverWave();
  enum class ReadyWave : std::uint8_t { Confirmed, NeedsPreparation };
  [[nodiscard]] ReadyWave ConfirmReadyWave() noexcept;
  void CompleteReadyWave() noexcept;
  [[nodiscard]] std::expected<ReactiveObserver*, ExecutionStatus> CreateObserver(
      HeapObject& computation,
      HeapObject* subscription,
      std::optional<ReactiveListWatchLayouts> list = std::nullopt);
  [[nodiscard]] std::expected<void, ExecutionStatus>
  PrepareEdges(ReactiveObserver& root, ExecutionStatus status, DependencyPreparation preparation);
  [[nodiscard]] std::expected<void, ExecutionStatus> AddEdge(ReactiveObserver& node,
                                                             ReactiveDependency& record,
                                                             ReactiveObserver*& work);
  void ReserveInvalidationPlans() noexcept;
  struct InvalidationPlan final {
    std::uint64_t source = 0;
    std::uint64_t revision = 0;
    std::size_t size = 0;
    std::size_t direct_count = 0;
    std::size_t watch_count = 0;
    bool initialized = false;
  };
  struct InvalidationPlanStorage final {
    std::span<HeapObject*> cells;
    std::span<HeapObject*> watches;
  };
  enum class InvalidationReplay : std::uint8_t { Applied, NeedsTraversal };
  void BuildInvalidationPlan(const ReactiveSourceRecord& source,
                             InvalidationPlan& plan,
                             InvalidationPlanStorage storage) noexcept;
  [[nodiscard]] InvalidationReplay ReplayInvalidation(const ReactiveSourceRecord& source) noexcept;
  [[nodiscard]] InvalidationReplay ReplaySmallInvalidation(
      const InvalidationPlan& plan,
      InvalidationPlanStorage storage) noexcept;
  void InvalidateSubscribers(const ReactiveSubscribers& subscribers,
                             ReactiveInvalidation invalidation,
                             ReactiveObserver*& work) noexcept;
  void RemoveEdge(ReactiveDependency& record) noexcept;
  void RemoveDependencies(ReactiveObserver& node) noexcept;
  void ReleaseObserver(ReactiveObserver& node) noexcept;
  void DetachSubscription(ReactiveObserver& node) noexcept;
  void ScheduleReconciliation(ReactiveObserver& node) noexcept;
  void CollectUnobservedRegion(ReactiveObserver& root) noexcept;
  void RollbackActivation() noexcept;
  template <class Enqueue>
  void EnqueueWork(Enqueue enqueue) noexcept;
  void Queue(ReactiveObserver& node) noexcept;
  void BindValidationSegment(ReactiveObserver& watch) noexcept;
  static void ReleaseRetained(ReactiveObserver& node) noexcept;
  [[nodiscard]] ExecutionStatus PrepareWatcher(ReactiveObserver& node,
                                               ReactiveWaveExecution& wave_execution);
  void PrepareWatchValue(ReactiveObserver& node, Value value) noexcept;
  struct ListObservation final {
    ReactiveListSubscription* subscription = nullptr;
    bool changed = false;
  };
  [[nodiscard]] std::expected<ListObservation, ExecutionStatus> ObserveList(
      std::optional<ReactiveListSubscription>& subscription,
      HeapObject& list);
  [[nodiscard]] ExecutionStatus PrepareListWatch(ReactiveObserver& node,
                                                 ReactiveListWatch& state,
                                                 Value value);
  void DeliverWatcher(ReactiveObserver& node, ReactiveWaveExecution& wave_execution);
  void DeliverListWatch(ReactiveObserver& node, NativeExecution& execution, Value callback);
  [[nodiscard]] ExecutionStatus CommitBinding(ReactiveObserver& node,
                                              ReactiveWaveExecution& wave_execution);
  [[nodiscard]] std::expected<ReactiveCommit, ExecutionStatus>
  CommitListBinding(NativeExecution& execution, ReactiveBindingState& state, Value value);
  void RetireBinding(ReactiveBindingState& state) noexcept;
  void DeliverCleanup();
  void AppendPendingToPrepared() noexcept;
  [[nodiscard]] std::expected<PreparedBindings, ExecutionStatus> PreparePending(
      ReactiveWaveExecution& wave_execution);
  [[nodiscard]] ExecutionStatus CommitPrepared(ReactiveWaveExecution& wave_execution);
  void SuspendPrepared() noexcept;

  Isolate* isolate_;
  ReactiveObserver* observers_ = nullptr;
  ReactiveObserver* reconcile_ = nullptr;
  ReactiveObserver* pending_ = nullptr;
  ReactiveObserver** pending_tail_ = &pending_;
  ReactiveObserver* prepared_ = nullptr;
  ReactiveObserver** prepared_tail_ = &prepared_;
  ReactiveObserver* delivering_watch_ = nullptr;
  std::size_t observer_count_ = 0;
  std::size_t watch_count_ = 0;
  std::size_t edge_count_ = 0;
  std::uint64_t activation_ = 0;
  std::uint64_t traversal_ = 0;
  bool delivering_ = false;
  bool suspended_ = false;
  bool shutting_down_ = false;
  std::size_t active_preparations_ = 0;
  ReactiveBindingState* retired_ = nullptr;
  ReactiveBindingState** retired_tail_ = &retired_;
  // 每个槽保存一个源的完整访问顺序。结构变更使借用在下次查询前失效。
  static constexpr std::size_t kInvalidationPlans = 16;
  std::array<InvalidationPlan, kInvalidationPlans> invalidation_plans_;
  HeapObject** invalidation_storage_ = nullptr;
  std::size_t invalidation_capacity_ = 0;
  std::size_t invalidation_watch_capacity_ = 0;
  std::uint64_t topology_revision_ = 0;
};

}  // namespace vela::runtime
