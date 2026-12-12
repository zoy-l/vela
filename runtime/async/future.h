#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/functional/any_invocable.h>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/async/execution_context.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Future;
class FutureScheduler;
class Completer;
class Heap;
class Isolate;
class RootRange;
class FutureCompletionEndpoint;
class FutureObservation;
struct FutureTaskRun;
class FutureRunScope;
class ReactiveContext;
class NativeExecution;
struct NativeManagedAwaitPlan;
struct NativeFoldedAsyncPlan;
struct NativeFunctionDescription;

enum class FutureState : std::uint8_t { Pending, Succeeded, Failed };
enum class FutureCompletionError : std::uint8_t {
  AlreadyCompleted,
  SelfAdoption,
  DifferentIsolate,
  Closed,
};
[[nodiscard]] ExecutionStatus FutureCompletionStatus(FutureCompletionError error) noexcept;
enum class FuturePumpMode : std::uint8_t {
  AvailableWork,
  WaitForHost,
  ReadyWork,
  WaitForCompletion,
};

class HostEventSource final {
 public:
  explicit HostEventSource(FutureScheduler& scheduler);
  ~HostEventSource();
  HostEventSource(const HostEventSource&) = delete;
  HostEventSource& operator=(const HostEventSource&) = delete;
  HostEventSource(HostEventSource&&) = delete;
  HostEventSource& operator=(HostEventSource&&) = delete;
  void Release() noexcept;

 private:
  FutureScheduler* scheduler_;
  std::atomic_bool live_{true};
};

struct FutureTraceFrame final {
  std::string function;
  std::string source_path;
  std::uint32_t line = 0;
  std::uint32_t column = 0;
  std::size_t instruction = 0;
  FunctionIdentity identity;
};

struct FutureDiagnostic final {
  std::string message;
  std::vector<FutureTraceFrame> stack_trace;
  ExecutionStatus status = ExecutionStatus::Thrown;
  ErrorOrigin origin;

  [[nodiscard]] static FutureDiagnostic FromStatus(ExecutionStatus status, ErrorOrigin origin = {});

  [[nodiscard]] std::string_view Message() const noexcept {
    return message.empty() ? ExecutionStatusName(status) : std::string_view(message);
  }
};

struct FutureResult final {
  FutureState state = FutureState::Pending;
  Value value;
  FutureDiagnostic diagnostic;
};

// 续延位于结果对象中；源和排队任务在各自负责的阶段保活该对象。
struct ManagedFutureAwait final {
  enum class Completion : std::uint8_t { NeedsResume, Rescheduled, Completed };
  struct ManagedAwaitSource final {
    HeapObject* source;
    Future* input;
    const NativeManagedAwaitPlan* plan;
    std::span<Value> saved;
  };
  struct FoldedContinuation final {
    const NativeFoldedAsyncPlan* plan;
    std::size_t next_step = 0;
  };
  struct IntegerThenCall final {
    enum class Phase : std::uint8_t { Input, Invoke, Forward, Propagate };
    HeapObject* source;
    HeapObject* callback;
    const NativeFunctionDescription* target;
    std::int64_t value = 0;
    std::uint32_t remaining = 1;
    Phase phase = Phase::Input;
  };
  using ManagedContinuation = std::variant<ManagedAwaitSource, FoldedContinuation, IntegerThenCall>;

  HeapObject* output = nullptr;
  HeapObject* program = nullptr;
  ManagedContinuation continuation;

  [[nodiscard]] const ManagedAwaitSource* awaited_source() const noexcept {
    return std::get_if<ManagedAwaitSource>(&continuation);
  }
  [[nodiscard]] static constexpr std::size_t Bytes(std::size_t count) noexcept {
    return sizeof(ManagedFutureAwait) + (count * sizeof(Value));
  }
  [[nodiscard]] Completion CompleteConstant();
  [[nodiscard]] Completion Resume();

 private:
  Completion RunIntegerThen(NativeExecution& execution, Future& future, IntegerThenCall& call);
  Completion ForwardIntegerThen(Future& future, FutureScheduler& scheduler, IntegerThenCall& call);
  Completion CommitFoldedStep(Future& future,
                              FutureScheduler& scheduler,
                              std::uint32_t checkpoints);
};

// Future 的状态只允许由所属 Isolate 线程推进；Complete 可由宿主线程安全投递。
class Future final {
  struct SharedState;
  struct StateAllocation;
  struct StateDeleter;
  template <class T>
  struct StateAllocator;
  struct Observer;

 public:
  explicit Future(FutureScheduler* scheduler = nullptr);
  ~Future() {
    if (state_ != nullptr) {
      Release();
    }
  }
  Future(const Future& other);
  Future& operator=(const Future& other);
  Future(Future&& other) noexcept;
  Future& operator=(Future&& other) noexcept;
  // 堆对象与挂起回调使用内部句柄；它们的值由可达的 Future 对象精确追踪。
  [[nodiscard]] Future Internal() const&;
  [[nodiscard]] Future Internal() && noexcept;
  [[nodiscard]] static Future PendingInternal(FutureScheduler& scheduler);
  // 由所属线程把脚本状态发布为宿主句柄；发布后的句柄可由宿主线程复制和释放。
  [[nodiscard]] Future Rooted() const;
  // 运行时队列和完成端点的临时强根；参与 GC，但不要求宿主在 Reload 前手动释放。
  [[nodiscard]] Future Retained() const;
  void KeepAlive(std::shared_ptr<std::vector<::vela::runtime::Value>> references);
  class Root final {
   public:
    ~Root();
    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;
    Root(Root&&) = delete;
    Root& operator=(Root&&) = delete;
    void Trace(Heap& heap) const noexcept;

   private:
    friend class Future;
    friend class Heap;
    explicit Root(SharedState& state) noexcept : state_(&state) {}
    void Attach(Heap& heap) noexcept;
    SharedState* state_;
    Root* next_ = nullptr;
    Root** previous_link_ = nullptr;
  };
  [[nodiscard]] static Future Sleep(std::chrono::milliseconds delay, FutureScheduler& scheduler);
  [[nodiscard]] FutureState state() const noexcept;
  [[nodiscard]] std::optional<::vela::runtime::Value> succeeded_value() const noexcept {
    if (local_isolate_ != nullptr) {
      if (rooting_ == Rooting::LocalSucceeded) {
        return ::vela::runtime::Value::Integer(local_integer_);
      }
      return std::nullopt;
    }
    return SharedSucceededValue();
  }
  [[nodiscard]] std::optional<ExecutionContext> creation_context() const noexcept;
  [[nodiscard]] bool IsRunClosed() const noexcept;
  // 借用当前完成记录；所属线程使用，Future 的句柄覆盖借用期。
  [[nodiscard]] const FutureResult& result() const noexcept;
  [[nodiscard]] bool is_pending() const noexcept { return state() == FutureState::Pending; }
  [[nodiscard]] bool IsCompleted() const noexcept;
  [[nodiscard]] std::optional<FutureDiagnostic> error_diagnostic() const;
  // 消费者自行读取最终结果，不需要排队执行监听器。
  void MarkObserved() const noexcept;
  void ObserveResult(absl::AnyInvocable<void(const FutureResult&)> callback,
                     std::shared_ptr<std::vector<::vela::runtime::Value>> references = {}) const;
  [[nodiscard]] bool CanObserveManagedAwait(const Isolate& isolate,
                                            const FutureScheduler& scheduler) const noexcept {
    return local_isolate_ != nullptr ? local_isolate_ == &isolate
                                     : CanObserveSharedAwait(scheduler);
  }
  // 结果对象及其帧刚由 Heap 发布，登记期间不推进 GC。
  void ObserveManagedAwait(ManagedFutureAwait& await) const {
    if (local_isolate_ != nullptr && rooting_ != Rooting::LocalSucceeded &&
        local_awaiter_ == nullptr) [[likely]] {
      local_awaiter_ = &await;
      rooting_ = Rooting::LocalObserved;
      return;
    }
    ObserveAdditionalManagedAwait(await);
  }
  // 编译器已证明当前迭代独占接收者。只有尚未开始执行的同一回调才能追加。
  [[nodiscard]] bool TryAppendPrivateThen(HeapObject& callback) noexcept;
  // 可取消的宿主观察。其根由返回能力持有，Future 对象图只借用观察者控制状态。
  [[nodiscard]] std::expected<FutureObservation, ExecutionStatus> SubscribeResult(
      absl::AnyInvocable<void(const FutureResult&)> callback) const;
  [[nodiscard]] std::expected<void, FutureCompletionError> Adopt(const Future& source);
  // 所属线程同步检查 adoption；跨线程返回投递是否成功，adoption 失败发布为 Future 错误。
  // 跨线程传入的堆值必须属于该 Isolate，且在所属线程接收前持续保根。
  [[nodiscard]] std::expected<void, FutureCompletionError> Complete(::vela::runtime::Value value);
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteInteger(std::int64_t value);
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteError(
      ::vela::runtime::Value error);
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteError(
      ::vela::runtime::Value error,
      FutureDiagnostic diagnostic);
  // 输入为成功或失败的最终结果；Pending 不属于完成请求。
  [[nodiscard]] std::expected<void, FutureCompletionError> Settle(FutureResult result);
  [[nodiscard]] static Future Value(::vela::runtime::Value value,
                                    FutureScheduler* scheduler = nullptr);
  [[nodiscard]] static Future Error(::vela::runtime::Value error,
                                    FutureScheduler* scheduler = nullptr);
  // GC 在扫描 Future 堆对象时追踪结果、监听器与活动任务引用。
  void Trace(Heap& heap) const noexcept;
  void AttachHeap(Heap& heap);
  [[nodiscard]] std::expected<void, ExecutionStatus> Bind(FutureScheduler& scheduler, Heap& heap);

 private:
  friend struct ManagedFutureAwait;
  static void TraceState(const SharedState& initial, Heap& heap) noexcept;
  enum class Rooting : std::uint8_t {
    External,
    Traced,
    Retained,
    LocalPending,
    LocalObserved,
    LocalSucceeded,
  };
  Future(FutureScheduler* scheduler, Rooting rooting);
  // 此构造只用于所属堆中的 Future 载荷。无任务归属和上下文时延迟共享状态分配。
  Future(Isolate& isolate, FutureScheduler& scheduler, std::optional<std::int64_t> value);
  [[nodiscard]] static std::shared_ptr<SharedState> AllocateState();
  void InitializeShared(FutureScheduler* scheduler);
  void BindScheduler(FutureScheduler& scheduler);
  void InitializeManagedShared(Isolate& isolate, std::optional<std::int64_t> value);
  void SetSharedInteger(std::int64_t value) const noexcept;
  void ClearFrameOwner() noexcept;
  [[nodiscard]] bool CanObserveSharedAwait(const FutureScheduler& scheduler) const noexcept;
  void ObserveAdditionalManagedAwait(ManagedFutureAwait& await) const;
  [[nodiscard]] const std::shared_ptr<SharedState>& ShareState() const;
  [[nodiscard]] Future Copy() const;
  [[nodiscard]] std::optional<::vela::runtime::Value> SharedSucceededValue() const noexcept;
  void RegisterExternal() const noexcept;
  void Retain() noexcept;
  void Unroot() noexcept;
  void ReportUnhandledError() const;
  void QueueUnhandledError() const;
  void TrackRun(const std::shared_ptr<FutureTaskRun>& run) const;
  explicit Future(std::shared_ptr<SharedState> state, Rooting rooting);
  std::expected<void, FutureCompletionError> RequestCompletion(FutureResult&& result);
  void Publish(FutureResult result);
  void NotifyObserver(absl::AnyInvocable<void(const FutureResult&)> callback,
                      std::shared_ptr<std::vector<::vela::runtime::Value>> references,
                      std::optional<ExecutionContext> context,
                      std::shared_ptr<FutureTaskRun> run) const;
  [[nodiscard]] std::expected<void, FutureCompletionError> CheckAdoption(
      const Future& source) const;
  void Follow(const Future& source);
  void Release() noexcept;
  friend class Completer;
  friend class Heap;
  friend class FutureScheduler;
  friend class FutureCompletionEndpoint;
  friend class FutureObservation;
  friend struct FutureTaskRun;
  friend class FutureRunScope;
  [[nodiscard]] Heap& heap() const noexcept;
  mutable std::shared_ptr<SharedState> state_;
  mutable Isolate* local_isolate_ = nullptr;
  mutable ManagedFutureAwait* local_awaiter_ = nullptr;
  std::int64_t local_integer_ = 0;
  mutable Rooting rooting_ = Rooting::External;
  bool has_frame_ = false;
};

// 一次主程序的任务归属；关闭后只释放捕获资源，不恢复脚本续延。
struct FutureTaskRun final {
 private:
  friend class ReactiveGraph;
  friend class Future;
  friend class FutureScheduler;
  friend class FutureRunScope;
  bool closed = false;
  absl::flat_hash_map<Future::SharedState*, std::weak_ptr<Future::SharedState>> futures;
};

class FutureRunScope final {
 public:
  explicit FutureRunScope(FutureScheduler& scheduler);
  ~FutureRunScope();
  FutureRunScope(const FutureRunScope&) = delete;
  FutureRunScope& operator=(const FutureRunScope&) = delete;
  FutureRunScope(FutureRunScope&&) = delete;
  FutureRunScope& operator=(FutureRunScope&&) = delete;
  void Close();
  [[nodiscard]] bool IsOwnerOf(const Future& future) const noexcept;

 private:
  FutureScheduler* scheduler_;
  std::shared_ptr<FutureTaskRun> previous_;
  std::shared_ptr<FutureTaskRun> run_;
};

// 所属线程上的作用域观察能力；取消、完成和关闭均释放回调及源 Future 的临时根。
class FutureObservation final {
 public:
  FutureObservation() = default;
  ~FutureObservation();
  FutureObservation(const FutureObservation&) = delete;
  FutureObservation& operator=(const FutureObservation&) = delete;
  FutureObservation(FutureObservation&& other) noexcept;
  FutureObservation& operator=(FutureObservation&& other) noexcept;
  void Cancel() noexcept;

 private:
  friend class Future;
  friend class FutureScheduler;
  struct State;
  explicit FutureObservation(std::shared_ptr<State> state) : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

class Completer final {
 public:
  Completer() = default;
  Completer(Future future, std::shared_ptr<HostEventSource> producer)
      : future_(std::move(future)), producer_(std::move(producer)) {}
  [[nodiscard]] const Future& future() const noexcept { return future_; }
  [[nodiscard]] std::expected<void, FutureCompletionError> Complete(::vela::runtime::Value value);
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteError(
      ::vela::runtime::Value error);
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteError(
      ::vela::runtime::Value error,
      FutureDiagnostic diagnostic);
  [[nodiscard]] std::expected<void, FutureCompletionError> Settle(FutureResult result);
  // 先取出供脚本返回的 Future，再把完成能力转交给可跨运行停止边界存活的端点。
  [[nodiscard]] FutureCompletionEndpoint Detach() &&;

 private:
  Future future_;
  std::shared_ptr<HostEventSource> producer_;
};

// 端点关闭后不再持有 Future、堆或调度器；复制的宿主句柄可以晚于 Isolate 销毁。
// 完成与关闭串行化。跨线程堆值仍须由宿主按原有契约保根，不能跨运行迁移。
class FutureCompletionEndpoint final {
 public:
  FutureCompletionEndpoint() = default;
  [[nodiscard]] std::expected<void, FutureCompletionError> Complete(Value value) const;
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteIn(Heap& heap,
                                                                      Value value) const;
  // 复制文本可跨线程传输；仅在所属线程分配脚本字符串，关闭时丢弃尚未构造的消息。
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteText(std::string text) const;
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteError(Value error) const;
  [[nodiscard]] std::expected<void, FutureCompletionError> CompleteError(
      Value error,
      FutureDiagnostic diagnostic) const;

 private:
  friend class Completer;
  friend class FutureScheduler;
  struct State;
  struct Lease;
  enum class CloseReason : std::uint8_t { Retired, Shutdown };
  explicit FutureCompletionEndpoint(std::shared_ptr<Lease> lease);
  [[nodiscard]] static FutureCompletionEndpoint Create(FutureScheduler& scheduler,
                                                       Completer completer);
  static void Close(State& state, CloseReason reason);
  [[nodiscard]] std::expected<void, FutureCompletionError> Settle(
      FutureResult result,
      Heap* expected_heap = nullptr) const;
  std::shared_ptr<Lease> lease_;
};

class CancellationToken final {
 public:
  CancellationToken();
  CancellationToken(const CancellationToken& source) noexcept;
  CancellationToken& operator=(const CancellationToken& source) noexcept;
  CancellationToken(CancellationToken&&) noexcept = default;
  CancellationToken& operator=(CancellationToken&&) noexcept = default;
  ~CancellationToken() = default;
  void Cancel() noexcept;
  [[nodiscard]] bool IsCancelled() const noexcept;
  void Observe(std::function<void()> callback);

 private:
  friend class Heap;
  enum class Storage : std::uint8_t { Managed };
  explicit CancellationToken(Storage /*storage*/) noexcept {}
  struct State;
  [[nodiscard]] const std::shared_ptr<State>& ShareState() const noexcept;
  // 尚未共享的堆令牌只由 Isolate 所属线程访问；发布后所有副本访问同一原子状态。
  mutable std::shared_ptr<State> state_;
  bool local_cancelled_ = false;
};

class Timer final {
 public:
  Timer() = default;
  void Cancel() noexcept;

 private:
  friend class FutureScheduler;
  enum class Access : std::uint8_t { Shared, Scheduler };
  struct State {
    explicit State(absl::AnyInvocable<void()> action) : callback(std::move(action)) {}
    explicit State(Access mode) : access(mode) {}

    static constexpr auto kNotQueued = std::numeric_limits<std::size_t>::max();
    std::mutex mutex;
    std::atomic_bool cancelled{false};
    absl::AnyInvocable<void()> callback;
    FutureScheduler* scheduler = nullptr;
    std::optional<ExecutionContext> context;
    std::shared_ptr<FutureTaskRun> run;
    // 仅所属线程读写；索引指向 deadline heap 或零延时队列的绝对位置。
    std::size_t event_index = kNotQueued;
    bool immediate = false;
    const Access access = Access::Shared;
  };
  template <class Action>
  struct OwnedState final : State {
    template <class... Arguments>
    explicit OwnedState(Access mode, Arguments&&... arguments)
        : State(mode), action(std::in_place, std::forward<Arguments>(arguments)...) {
      this->callback = [owned = std::unique_ptr<std::optional<Action>, Release>(&action)] {
        (**owned)();
      };
    }

    // 回调持有载荷的销毁权；即使句柄仍存活，取消和触发结束时也要释放根。
    ~OwnedState() { this->callback = {}; }
    OwnedState(const OwnedState&) = delete;
    OwnedState& operator=(const OwnedState&) = delete;
    OwnedState(OwnedState&&) = delete;
    OwnedState& operator=(OwnedState&&) = delete;

    struct Release final {
      void operator()(std::optional<Action>* storage) const noexcept { storage->reset(); }
    };
    std::optional<Action> action;
  };
  static void Close(const std::shared_ptr<State>& owned) noexcept;
  explicit Timer(std::shared_ptr<State> state) : state_(std::move(state)) {}
  std::shared_ptr<State> state_;
};

enum class FuturePumpStep : std::uint8_t { Idle, Executed };
enum class FuturePumpResult : std::uint8_t { Idle, Completed };

class FutureScheduler final {
 public:
  using ErrorCallback = std::function<void(const Future&, ::vela::runtime::Value)>;
  using WakeupCallback = absl::AnyInvocable<void() const noexcept>;

  using Clock = std::chrono::steady_clock;
  FutureScheduler() = default;
  ~FutureScheduler();
  void Shutdown();
  FutureScheduler(const FutureScheduler&) = delete;
  FutureScheduler& operator=(const FutureScheduler&) = delete;
  FutureScheduler(FutureScheduler&&) = delete;
  FutureScheduler& operator=(FutureScheduler&&) = delete;

  void PostMicrotask(absl::AnyInvocable<void()> task);
  template <class Action>
  void PostUnscopedMicrotask(Action&& action) {
    PublishMicrotask([&] {
      if (HasMicrotasks()) {
        microtasks_.emplace_back(std::nullopt, nullptr, std::forward<Action>(action));
      } else {
        first_microtask_ = std::forward<Action>(action);
      }
    });
  }
  template <class Action>
  void PostMicrotaskOnOwner(Action&& action) {
    if (IsUnscoped()) {
      PostUnscopedMicrotask(std::forward<Action>(action));
    } else if (run_ == nullptr || !run_->closed) {
      EnqueueMicrotask(context_, run_, std::forward<Action>(action));
    }
  }
  // 已被私有观察者消费的错误仍保留一个 pump checkpoint 槽。
  void PostObservedErrorCheckpoints(std::uint32_t count) {
    if (count != 0) {
      EnqueueObservedErrorCheckpoints(count);
    }
  }
  // 仅所属线程在当前微任务内使用；排队续延及调用者的逐任务边界都具有优先权。
  [[nodiscard]] bool CanContinueMicrotask() const noexcept {
    return !HasMicrotasks() && !has_microtask_boundary_ && (run_ == nullptr || !run_->closed);
  }
  [[nodiscard]] bool CanDrainPrivateMicrotasks() const noexcept {
    return CanContinueMicrotask() && !HasCheckpoint() && !HasReactiveWork();
  }
  [[nodiscard]] std::optional<ExecutionContext> context() const noexcept { return context_; }
  void SetExecutionContext(std::optional<ExecutionContext> context) noexcept { context_ = context; }
  [[nodiscard]] std::uint64_t NewErrorIdentity() noexcept {
    return next_error_identity_.fetch_add(1, std::memory_order_relaxed);
  }
  ErrorCallback SetUnhandledErrorHandler(ErrorCallback callback);
  // 所属线程安装、替换或传入空回调清除。替换、清除与 Shutdown 等待在途通知返回。
  // 回调可在多个发布线程同步并发执行，只投递宿主事件，不重入 Vela 或等待所属线程。
  // 安装时已有排队工作或定时器也会发出通知。
  void SetWakeupCallback(WakeupCallback callback);
  [[nodiscard]] Completer CreateHostCompleter();
  [[nodiscard]] Timer After(std::chrono::milliseconds delay, absl::AnyInvocable<void()> callback);
  [[nodiscard]] Timer Periodic(std::chrono::milliseconds interval,
                               absl::AnyInvocable<void()> callback);
  template <class Action, class... Arguments>
  [[nodiscard]] Timer ScheduleOwnedTimer(std::chrono::milliseconds delay,
                                         std::chrono::milliseconds interval,
                                         Arguments&&... arguments) {
    return ScheduleTimer(delay, interval,
                         std::make_shared<Timer::OwnedState<Action>>(
                             Timer::Access::Shared, std::forward<Arguments>(arguments)...));
  }
  template <class Action, class... Arguments>
  void PostOwnedTimer(std::chrono::milliseconds delay,
                      std::chrono::milliseconds interval,
                      Arguments&&... arguments) {
    EnqueueTimer(delay, interval,
                 std::make_shared<Timer::OwnedState<Action>>(
                     Timer::Access::Scheduler, std::forward<Arguments>(arguments)...));
  }
  [[nodiscard]] bool IsUnscoped() const noexcept { return run_ == nullptr && !context_; }
  using ManagedTimerAction = void (*)(HeapObject&);
  using ManagedTimerDiscard = void (*)(HeapObject&) noexcept;
  void PostManagedImmediateTimer(HeapObject& anchor,
                                 ManagedTimerAction action,
                                 ManagedTimerDiscard discard = nullptr);
  // 默认排空本轮微任务；pending 在每个执行单元之间限定调用者的完成边界。
  [[nodiscard]] FuturePumpStep PumpOne(FuturePumpMode mode = FuturePumpMode::AvailableWork,
                                       const std::function<bool()>& pending = {});
  // 所属线程在排空就绪工作后查询。零延时定时器的截止时间为当前时刻。
  [[nodiscard]] std::optional<Clock::time_point> NextTimerDeadline() const noexcept;
  [[nodiscard]] FuturePumpResult PumpUntil(Future& root,
                                           FuturePumpMode mode = FuturePumpMode::AvailableWork);
  [[nodiscard]] bool IsOwnerThread() const noexcept;
  [[nodiscard]] static bool CanSchedule(std::chrono::milliseconds duration) noexcept;
  void AddSuspendedFrame(std::size_t saved_bytes) noexcept;
  void RemoveSuspendedFrame(std::size_t saved_bytes) noexcept;
  [[nodiscard]] std::size_t suspended_frame_count() const noexcept { return suspended_frames_; }
  [[nodiscard]] std::size_t saved_state_bytes() const noexcept { return saved_state_bytes_; }
  [[nodiscard]] ExternalResources& external_resources() noexcept { return external_resources_; }
  // 输入续延已发布到结果 Future 的尾部；队列在执行或清理前精确追踪其拥有者。
  void PostManagedMicrotask(ManagedFutureAwait& await);
  void AppendExternalResources(std::vector<ExternalResourceInfo>& result) const;
  [[nodiscard]] std::weak_ptr<std::counting_semaphore<>> wakeup() const noexcept { return wakeup_; }

 private:
  friend class Heap;
  friend class Isolate;
  friend class ReactiveGraph;
  friend class Future;
  friend class Timer;
  friend class HostEventSource;
  friend class FutureCompletionEndpoint;
  friend class FutureObservation;
  friend class FutureRunScope;
  void CloseRun(FutureTaskRun& run);
  static void CloseRunFutures(FutureTaskRun& run);
  void CloseRunObservations(const FutureTaskRun& run);
  void CloseRunEndpoints(const FutureTaskRun& run);
  void CloseObservations();
  absl::flat_hash_set<FutureObservation::State*> observations_;
  ReactiveContext* reactivity_ = nullptr;
  Heap* heap_ = nullptr;
  ExternalResources external_resources_;
  std::atomic_size_t host_accesses_{0};
  void RetireCompletionEndpoint(std::uint64_t identity);
  std::uint64_t next_completion_identity_ = 0;
  absl::flat_hash_map<std::uint64_t, std::shared_ptr<FutureCompletionEndpoint::State>>
      completion_endpoints_;
  struct EventTime final {
    Clock::time_point deadline;
    std::uint64_t sequence;
  };
  struct Event final {
    EventTime time;
    std::chrono::milliseconds interval{0};
    std::shared_ptr<Timer::State> state;
  };
  struct ManagedTimer final {
    EventTime time;
    HeapObject* anchor = nullptr;
    ManagedTimerAction action = nullptr;
    ManagedTimerDiscard discard = nullptr;
  };
  struct EventOrder final {
    bool operator()(const EventTime& left, const EventTime& right) const noexcept {
      return left.deadline != right.deadline ? left.deadline > right.deadline
                                             : left.sequence > right.sequence;
    }
  };
  enum class TimerQueue : std::uint8_t { Empty, Deadline, Immediate, Managed };
  enum class MicrotaskKind : std::uint8_t { None, Managed, Inline, Queued, Reactive, Checkpoint };
  [[nodiscard]] bool HasReactiveWork() const noexcept;
  [[nodiscard]] MicrotaskKind NextMicrotask() const noexcept;
  [[nodiscard]] bool HasQueuedMicrotaskWork() const noexcept;
  [[nodiscard]] bool HasPendingWakeup() const noexcept;
  void DrainMicrotasks(const std::function<bool()>& pending);
  void DrainMicrotasks(const std::function<bool()>& pending, MicrotaskKind next);
  [[nodiscard]] bool HasMicrotasks() const noexcept {
    return first_managed_microtask_ != nullptr || first_microtask_ || !microtasks_.empty();
  }
  template <class Action>
  void EnqueueMicrotask(const std::optional<ExecutionContext>& context,
                        std::shared_ptr<FutureTaskRun> run,
                        Action&& action) {
    PublishMicrotask(
        [&] { microtasks_.emplace_back(context, std::move(run), std::forward<Action>(action)); });
  }
  template <class Enqueue>
  void PublishMicrotask(Enqueue enqueue) {
    enqueue();
    NotifyHostOnOwner(WakeupReason::Microtask);
  }
  void TraceManagedMicrotasks(Heap& heap) const noexcept;
  void DiscardMicrotasks() noexcept;
  void ExecuteManagedMicrotask(ManagedFutureAwait& await);
  [[nodiscard]] Timer ScheduleTimer(std::chrono::milliseconds delay,
                                    std::chrono::milliseconds interval,
                                    std::shared_ptr<Timer::State> state);
  void EnqueueTimer(std::chrono::milliseconds delay,
                    std::chrono::milliseconds interval,
                    std::shared_ptr<Timer::State> state);
  [[nodiscard]] EventTime NextEventTime(std::chrono::milliseconds delay);
  void Fire(Event event, const std::function<bool()>& pending);
  void FireManagedTimer(const std::function<bool()>& pending);
  [[nodiscard]] ManagedTimer TakeManagedTimer();
  void TraceManagedTimers(Heap& heap) const noexcept;
  void PushEvent(Event event);
  [[nodiscard]] Event RemoveEvent(std::size_t index);
  [[nodiscard]] Event RemoveImmediateEvent(std::size_t index);
  void CompactImmediateEvents();
  [[nodiscard]] TimerQueue NextTimerQueue() const noexcept;
  void RemoveTimerEvent(const Timer::State& state);
  void ReorderEvent(std::size_t index) noexcept;
  void SwapEvents(std::size_t first, std::size_t second) noexcept;
  void NotifyUnhandledError(const Future& future, ::vela::runtime::Value error);
  // 生产者只发布不可变消息；消费者独占本地队列与 Future/GC 状态。
  struct Message final {
    Message* next = nullptr;
    std::shared_ptr<FutureTaskRun> run;
    absl::AnyInvocable<void()> action;
  };
  static_assert(std::atomic<Message*>::is_always_lock_free);
  [[nodiscard]] bool HasIncomingMessages() const noexcept {
    return incoming_.load(std::memory_order_acquire) != nullptr;
  }
  void ReceiveMessages();
  void PostInRun(absl::AnyInvocable<void()> task, std::shared_ptr<FutureTaskRun> run);
  void NotifyHost() noexcept;
  enum class WakeupReason : std::uint8_t { None, Microtask, Timer };
  void NotifyHostOnOwner(WakeupReason reason) noexcept {
    if (wakeup_callback_) {
      if (!draining_microtasks_) {
        // 只有所属线程能替换回调，因此本地通知不需要登记在途调用。
        wakeup_callback_();
      } else if (reason > deferred_wakeup_) {
        deferred_wakeup_ = reason;
      }
    }
  }
  std::atomic<Message*> incoming_{nullptr};
  struct Task final {
    std::optional<ExecutionContext> context;
    std::shared_ptr<FutureTaskRun> run;
    absl::AnyInvocable<void()> action;
    ManagedFutureAwait* managed = nullptr;
  };
  struct Checkpoint final {
    Task task;
    std::size_t count = 1;
  };
  void ExecuteTask(Task task);
  template <class Action>
  void ExecuteAction(const std::optional<ExecutionContext>& context,
                     std::shared_ptr<FutureTaskRun> task_run,
                     Action action);
  [[nodiscard]] FuturePumpStep PumpNext(FuturePumpMode mode, const std::function<bool()>& pending);
  // 等待或移除已取消事件后没有执行结果，需要重新选择事件。
  [[nodiscard]] std::optional<FuturePumpStep> PumpDeadline(FuturePumpMode mode,
                                                           const std::function<bool()>& pending);
  void EnqueueObservedErrorCheckpoints(std::uint32_t count);
  void PostErrorCheckpoint(Task task);
  void DrainCheckpoint(const std::function<bool()>& pending);
  [[nodiscard]] bool HasCheckpoint() const noexcept {
    return observed_checkpoints_ != 0 || !checkpoints_.empty();
  }
  std::deque<Task> host_events_;
  std::shared_ptr<std::counting_semaphore<>> wakeup_ =
      std::make_shared<std::counting_semaphore<>>(0);
  std::mutex wakeup_mutex_;
  std::condition_variable wakeup_idle_;
  std::size_t wakeups_in_flight_ = 0;
  bool accepting_wakeups_ = false;
  WakeupCallback wakeup_callback_;
  std::atomic_size_t host_sources_{0};
  std::size_t suspended_frames_ = 0;
  std::size_t saved_state_bytes_ = 0;
  // 无运行归属的队首任务内联保存，后续任务依旧按 FIFO 进入队列。
  ManagedFutureAwait* first_managed_microtask_ = nullptr;
  absl::AnyInvocable<void()> first_microtask_;
  std::deque<Task> microtasks_;
  bool has_microtask_boundary_ = false;
  bool draining_microtasks_ = false;
  WakeupReason deferred_wakeup_ = WakeupReason::None;
  std::size_t observed_checkpoints_ = 0;
  std::deque<Checkpoint> checkpoints_;
  std::deque<Event> immediate_events_;
  std::size_t first_immediate_index_ = 0;
  std::size_t live_immediate_events_ = 0;
  std::vector<ManagedTimer> managed_timers_;
  std::size_t first_managed_timer_ = 0;
  std::vector<Event> events_;
  std::uint64_t next_sequence_ = 0;
  ErrorCallback unhandled_error_handler_;
  const std::thread::id owner_ = std::this_thread::get_id();
  std::optional<ExecutionContext> context_;
  std::shared_ptr<FutureTaskRun> run_;
  std::atomic_uint64_t next_error_identity_{1};
};

inline Future::Future(Isolate& isolate,
                      FutureScheduler& scheduler,
                      std::optional<std::int64_t> value)
    : local_isolate_(&isolate),
      local_integer_(value.value_or(0)),
      rooting_(value ? Rooting::LocalSucceeded : Rooting::LocalPending) {
  if (scheduler.run_ != nullptr || scheduler.context_) [[unlikely]] {
    InitializeManagedShared(isolate, value);
  }
}

}  // namespace vela::runtime
