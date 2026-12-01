#include "runtime/async/future.h"
#include <absl/functional/any_invocable.h>
#include "base/execution_status.h"
#include "runtime/async/execution_context.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/intrusive_link_internal.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/isolate/isolate.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "runtime/heap/host_memory.h"

namespace vela::runtime {
ExecutionStatus FutureCompletionStatus(FutureCompletionError error) noexcept {
  switch (error) {
    case FutureCompletionError::AlreadyCompleted:
      return ExecutionStatus::FutureAlreadyCompleted;
    case FutureCompletionError::SelfAdoption:
      return ExecutionStatus::FutureSelfAdoption;
    case FutureCompletionError::DifferentIsolate:
      return ExecutionStatus::InvalidIsolate;
    case FutureCompletionError::Closed:
      return ExecutionStatus::ExecutionStopped;
  }
  std::unreachable();
}

struct alignas(std::max_align_t) Future::SharedState final {
  SharedState() = default;
  ~SharedState() {
    for (const auto& weak : runs) {
      if (const auto owner = weak.lock()) {
        owner->futures.erase(this);
      }
    }
  }
  SharedState(const SharedState&) = delete;
  SharedState& operator=(const SharedState&) = delete;
  SharedState(SharedState&&) = delete;
  SharedState& operator=(SharedState&&) = delete;
  struct Waiter final {
    absl::AnyInvocable<void(const FutureResult&)> callback;
    std::shared_ptr<std::vector<::vela::runtime::Value>> references;
    std::optional<ExecutionContext> context;
    std::shared_ptr<FutureTaskRun> run;
    std::weak_ptr<FutureObservation::State> subscription;
    ManagedFutureAwait* managed = nullptr;
    [[nodiscard]] bool IsVacant() const {
      return managed == nullptr && !callback && subscription.expired();
    }
  };
  void CancelWaiter(std::size_t index);
  void ReindexWaiters();
  ExternalResource external;
  std::atomic_size_t retained_count{0};
  std::atomic_bool completion_requested{false};
  FutureResult completion{.value = Value::Null(), .diagnostic = {}};
  enum class ErrorObservation : std::uint8_t { Unobserved, ReportedUnhandled, Observed };
  ErrorObservation error_observation = ErrorObservation::Unobserved;
  ManagedFutureAwait* first_awaiter = nullptr;
  HeapObject* frame_owner = nullptr;
  std::vector<Waiter> waiters;
  std::size_t cancelled_waiters = 0;
  FutureScheduler* scheduler = nullptr;
  std::optional<ExecutionContext> creation_context;
  std::shared_ptr<FutureTaskRun> run;
  std::vector<std::weak_ptr<FutureTaskRun>> runs;
  Heap* heap = nullptr;
  Root root{*this};
  std::shared_ptr<std::vector<::vela::runtime::Value>> retained;
  std::weak_ptr<SharedState> adopted;
};

// 普通销毁先析构状态，再释放控制块。宿主线程交接析构时，控制块和所属线程
// 各释放一次；后到者释放整块存储。
struct alignas(std::max_align_t) Future::StateAllocation final {
  [[nodiscard]] SharedState* state() noexcept { return StorageAfter<SharedState>(*this); }

  void Free() noexcept {
    std::destroy_at(this);
    ::operator delete(static_cast<void*>(this));
  }

  void ReleaseDeferred() noexcept {
    if (released_.exchange(true, std::memory_order_acq_rel)) {
      Free();
    }
  }

  void Defer() noexcept { deferred_ = true; }
  [[nodiscard]] bool IsDeferred() const noexcept { return deferred_; }

 private:
  bool deferred_ = false;
  std::atomic_bool released_{false};
};

struct Future::StateDeleter final {
  void operator()([[maybe_unused]] SharedState* ignored) const {
    auto* state = allocation->state();
    auto* owner = state->scheduler;
    if (owner == nullptr || owner->IsOwnerThread()) {
      std::destroy_at(state);
      return;
    }
    allocation->Defer();
    const auto destroy = [](StateAllocation* storage) {
      std::destroy_at(storage->state());
      storage->ReleaseDeferred();
    };
    // 即使关闭调度器时丢弃任务，捕获的所有权也会析构状态。
    owner->PostMicrotask(
        [storage = std::unique_ptr<StateAllocation, decltype(destroy)>(allocation, destroy)] {});
  }

  StateAllocation* allocation = nullptr;
};

template <class T>
struct Future::StateAllocator final {
  using value_type = T;
  explicit StateAllocator(StateAllocation** output) noexcept : allocated(output) {}
  template <class U>
  explicit StateAllocator(const StateAllocator<U>& other) noexcept : allocated(other.allocated) {}

  template <class U>
  bool operator==([[maybe_unused]] const StateAllocator<U>& other) const noexcept {
    return true;
  }

  T* allocate(std::size_t count) {
    static_assert(alignof(T) <= alignof(SharedState));
    auto* memory = ::operator new(kControlOffset + (count * sizeof(T)));
    auto* allocation = std::construct_at(static_cast<StateAllocation*>(memory));
    *allocated = allocation;
    auto* state = std::construct_at(allocation->state());
    return StorageAfter<T>(*state);
  }

  void deallocate(T* pointer, std::size_t count) {
    auto control_bytes = std::as_writable_bytes(std::span(pointer, count));
    void* memory = std::prev(control_bytes.data(), static_cast<std::ptrdiff_t>(kControlOffset));
    auto* allocation = static_cast<StateAllocation*>(memory);
    if (allocation->IsDeferred()) {
      allocation->ReleaseDeferred();
    } else {
      allocation->Free();
    }
  }

  // 创建控制块期间借用；释放按固定布局定位块头。
  StateAllocation** allocated;

 private:
  static constexpr auto kControlOffset = sizeof(StateAllocation) + sizeof(SharedState);
};

std::shared_ptr<Future::SharedState> Future::AllocateState() {
  StateAllocation* allocation = nullptr;
  std::shared_ptr<SharedState> owner(nullptr, StateDeleter{},
                                     StateAllocator<SharedState>(&allocation));
  std::get_deleter<StateDeleter>(owner)->allocation = allocation;
  return {std::move(owner), allocation->state()};
}

struct FutureObservation::State final
    : public std::enable_shared_from_this<FutureObservation::State> {
  State(Future source,
        FutureScheduler& owner,
        absl::AnyInvocable<void(const FutureResult&)> action,
        HostMemory reservation)
      : future(std::move(source)),
        scheduler(&owner),
        callback(std::move(action)),
        context(owner.context()),
        run(owner.run_),
        memory(std::move(reservation)) {}

  void Cancel() noexcept {
    if (!future) {
      return;
    }
    auto source = std::move(*future);
    future.reset();
    assert(scheduler->IsOwnerThread());
    scheduler->observations_.erase(this);
    if (waiter_index) {
      source.state_->CancelWaiter(*waiter_index);
      waiter_index.reset();
    }
    callback = {};
    memory = {};
  }

  void Invoke() {
    if (!future) {
      return;
    }
    auto source = future->Retained();
    auto action = std::move(callback);
    Cancel();
    action(source.result());
  }

  void Enqueue() {
    scheduler->microtasks_.push_back({
        .context = context,
        .run = run,
        .action = [self = shared_from_this()] { self->Invoke(); },
    });
  }

  std::optional<Future> future;
  FutureScheduler* scheduler;
  std::optional<std::size_t> waiter_index;
  absl::AnyInvocable<void(const FutureResult&)> callback;
  std::optional<ExecutionContext> context;
  std::shared_ptr<FutureTaskRun> run;
  HostMemory memory;
};

void Future::SharedState::CancelWaiter(std::size_t index) {
  waiters[index] = {};
  ++cancelled_waiters;
  if (cancelled_waiters < waiters.size() - cancelled_waiters) {
    return;
  }
  // 取消槽达到一半才稳定压缩，保留登记顺序，并把重复取消的成本摊到新增槽上。
  std::erase_if(waiters, [](const Waiter& waiter) { return waiter.IsVacant(); });
  ReindexWaiters();
}

void Future::SharedState::ReindexWaiters() {
  for (std::size_t position = 0; position < waiters.size(); ++position) {
    if (const auto observation = waiters[position].subscription.lock()) {
      observation->waiter_index = position;
    }
  }
  cancelled_waiters = 0;
}

FutureObservation::~FutureObservation() {
  Cancel();
}

FutureObservation::FutureObservation(FutureObservation&& other) noexcept
    : state_(std::move(other.state_)) {}

FutureObservation& FutureObservation::operator=(FutureObservation&& other) noexcept {
  if (this != &other) {
    Cancel();
    state_ = std::move(other.state_);
  }
  return *this;
}

void FutureObservation::Cancel() noexcept {
  if (state_ != nullptr) {
    state_->Cancel();
    state_.reset();
  }
}

void FutureScheduler::CloseObservations() {
  while (!observations_.empty()) {
    (*observations_.begin())->Cancel();
  }
}

void FutureScheduler::CloseRunObservations(const FutureTaskRun& run) {
  std::vector<std::shared_ptr<FutureObservation::State>> retired;
  for (auto* observation : observations_) {
    if (observation->run.get() == &run) {
      retired.push_back(observation->shared_from_this());
    }
  }
  for (const auto& observation : retired) {
    observation->Cancel();
  }
}

void FutureScheduler::CloseRunFutures(FutureTaskRun& run) {
  auto futures = std::move(run.futures);
  for (const auto& [identity, weak] : futures) {
    const auto state = weak.lock();
    if (state == nullptr) {
      continue;
    }
    // 先移交被撤销回调，再压缩索引；捕获对象的析构可能取消同一个 Future 的其它观察。
    std::vector<Future::SharedState::Waiter> retired;
    std::erase_if(state->waiters, [&run, &retired](Future::SharedState::Waiter& waiter) {
      if (waiter.run.get() == &run || waiter.IsVacant()) {
        retired.push_back(std::move(waiter));
        return true;
      }
      return false;
    });
    state->ReindexWaiters();
    if (state->run.get() == &run) {
      state->retained.reset();
      state->adopted.reset();
    }
    std::erase_if(state->runs, [&run](const auto& weak_run) {
      const auto owner = weak_run.lock();
      return owner == nullptr || owner.get() == &run;
    });
  }
}

bool FutureRunScope::IsOwnerOf(const Future& future) const noexcept {
  return future.state_ != nullptr && future.state_->run == run_;
}

// 微任务独占监听器：回调、稳定根及结果句柄共用一次分配，取消排队也能立即释放根。
struct Future::Observer final {
  Observer(Future source,
           absl::AnyInvocable<void(const FutureResult&)> action,
           std::shared_ptr<std::vector<::vela::runtime::Value>> values)
      : future(std::move(source)), callback(std::move(action)), references(std::move(values)) {
    if (auto* heap = future.state_->heap; heap != nullptr && references != nullptr) {
      roots.Attach(*heap, references->data(), references->size());
    }
  }

  void Invoke() { callback(future.state_->completion); }

  Future future;
  absl::AnyInvocable<void(const FutureResult&)> callback;
  std::shared_ptr<std::vector<::vela::runtime::Value>> references;
  RootRange roots{std::nullopt};
};

Future::Future(FutureScheduler* scheduler) : Future(scheduler, Rooting::External) {}

Future::Future(FutureScheduler* scheduler, Rooting rooting) : rooting_(rooting) {
  InitializeShared(scheduler);
}

void Future::InitializeShared(FutureScheduler* scheduler) {
  state_ = AllocateState();
  state_->scheduler = scheduler;
  if (scheduler != nullptr) {
    state_->creation_context = scheduler->context();
    state_->run = scheduler->run_;
    TrackRun(state_->run);
  }
  if (rooting_ == Rooting::External) {
    RegisterExternal();
  }
  Retain();
}

void Future::InitializeManagedShared(Isolate& isolate, std::optional<std::int64_t> value) {
  local_isolate_ = nullptr;
  rooting_ = Rooting::Traced;
  InitializeShared(&isolate.scheduler());
  AttachHeap(isolate.heap());
  if (value) {
    SetSharedInteger(*value);
  }
}

void Future::SetSharedInteger(std::int64_t value) const noexcept {
  auto& shared = *state_;
  shared.completion.value = ::vela::runtime::Value::Integer(value);
  shared.completion.state = FutureState::Succeeded;
  shared.error_observation = SharedState::ErrorObservation::Observed;
  shared.completion_requested.store(true, std::memory_order_relaxed);
}

void Future::SetFrameOwner(HeapObject* owner) noexcept {
  has_frame_ = owner != nullptr;
  if (state_ != nullptr) {
    state_->frame_owner = owner;
  }
}

const std::shared_ptr<Future::SharedState>& Future::ShareState() const {
  if (local_isolate_ != nullptr) {
    auto& isolate = *local_isolate_;
    state_ = AllocateState();
    state_->scheduler = &isolate.scheduler();
    state_->heap = &isolate.heap();
    state_->root.Attach(isolate.heap());
    state_->first_awaiter = std::exchange(local_awaiter_, nullptr);
    if (has_frame_) {
      state_->frame_owner = StorageAfter<ManagedFutureAwait>(*this)->output;
    }
    if (rooting_ == Rooting::LocalSucceeded) {
      SetSharedInteger(local_integer_);
    } else if (rooting_ == Rooting::LocalObserved) {
      state_->error_observation = SharedState::ErrorObservation::Observed;
    }
    // 本地 Future 建立时没有任务归属和执行上下文，首次共享保留该归属。
    rooting_ = Rooting::Traced;
    local_isolate_ = nullptr;
  }
  return state_;
}

Future::Future(std::shared_ptr<SharedState> state, Rooting rooting)
    : state_(std::move(state)), rooting_(rooting) {
  Retain();
}

void Future::RegisterExternal() const noexcept {
  auto* scheduler = state_->scheduler;
  auto& external = state_->external;
  if (scheduler != nullptr && !external.IsRegistered()) {
    external.Attach(scheduler->external_resources(), ExternalResourceKind::Future);
  }
}

void Future::Release() noexcept {
  if (state_ == nullptr) {
    return;
  }
  auto* scheduler = state_->scheduler;
  const auto host_thread = scheduler != nullptr && !scheduler->IsOwnerThread();
  // 计数归零与最后一个 shared_ptr 的延迟销毁投递之间仍会借用调度器。
  // Reload 读取句柄计数后再读取 host_accesses，不能越过这段宿主析构。
  if (host_thread) {
    scheduler->host_accesses_.fetch_add(1, std::memory_order_relaxed);
  }
  Unroot();
  state_.reset();
  if (host_thread) {
    scheduler->wakeup_->release();
    scheduler->host_accesses_.fetch_sub(1, std::memory_order_release);
  }
}

void Future::Unroot() noexcept {
  if (rooting_ == Rooting::External) {
    state_->external.Release();
  } else if (rooting_ == Rooting::Retained) {
    --state_->retained_count;
  }
}

void Future::Retain() noexcept {
  if (rooting_ == Rooting::External) {
    state_->external.Retain();
  } else if (rooting_ == Rooting::Retained) {
    ++state_->retained_count;
  }
}

Future Future::Copy() const {
  const auto& shared = ShareState();
  return Future(shared, rooting_);
}

Future::Future(const Future& other) : Future(other.Copy()) {}

Future& Future::operator=(const Future& other) {
  if (this != &other) {
    *this = other.Copy();
  }
  return *this;
}

Future::Future(Future&& other) noexcept
    : state_(std::move(other.state_)),
      local_isolate_(std::exchange(other.local_isolate_, nullptr)),
      local_awaiter_(std::exchange(other.local_awaiter_, nullptr)),
      local_integer_(other.local_integer_),
      rooting_(other.rooting_) {}

Future& Future::operator=(Future&& other) noexcept {
  if (this != &other) {
    Release();
    state_ = std::move(other.state_);
    local_isolate_ = std::exchange(other.local_isolate_, nullptr);
    local_awaiter_ = std::exchange(other.local_awaiter_, nullptr);
    local_integer_ = other.local_integer_;
    rooting_ = other.rooting_;
  }
  return *this;
}

Future Future::Internal() const& {
  return Future(ShareState(), Rooting::Traced);
}
Future Future::Internal() && noexcept {
  if (local_isolate_ == nullptr) {
    Unroot();
    rooting_ = Rooting::Traced;
  }
  return std::move(*this);
}
Future Future::PendingInternal(FutureScheduler& scheduler) {
  return {&scheduler, Rooting::Traced};
}
Future Future::Rooted() const {
  const auto& state = ShareState();
  RegisterExternal();
  return Future(state, Rooting::External);
}

Future Future::Retained() const {
  return Future(ShareState(), Rooting::Retained);
}

void Future::TrackRun(const std::shared_ptr<FutureTaskRun>& run) const {
  if (run != nullptr && run->futures.try_emplace(state_.get(), state_).second) {
    state_->runs.emplace_back(run);
  }
}

void Future::KeepAlive(std::shared_ptr<std::vector<::vela::runtime::Value>> references) {
  auto& state = *ShareState();
  state.retained = std::move(references);
  if (auto* heap = state.heap; heap != nullptr) {
    heap->WriteRootBarrier(*this);
  }
}

Future::Root::~Root() {
  internal::UnlinkIntrusive(*this, &Root::next_, &Root::previous_link_);
}

void Future::Root::Attach(Heap& heap) noexcept {
  internal::PrependIntrusive(*this, heap.future_roots_, &Root::next_, &Root::previous_link_);
}

void Future::Root::Trace(Heap& heap) const noexcept {
  if (state_->external.references() != 0 || state_->retained_count != 0) {
    TraceState(*state_, heap);
  }
}

Future Future::Value(::vela::runtime::Value value, FutureScheduler* scheduler) {
  Future future(scheduler);
  if (const auto completion = future.Complete(value); !completion) {
    const auto status = FutureCompletionStatus(completion.error());
    std::ignore = future.CompleteError(::vela::runtime::Value::Null(),
                                       {
                                           .message = std::string(ExecutionStatusName(status)),
                                           .stack_trace = {},
                                           .status = status,
                                           .origin = {},
                                       });
  }
  return future;
}

Future Future::Error(::vela::runtime::Value error, FutureScheduler* scheduler) {
  Future future(scheduler);
  std::ignore = future.CompleteError(error);
  return future;
}

void Future::Trace(Heap& heap) const noexcept {
  if (local_awaiter_ != nullptr) {
    heap.MarkObject(*local_awaiter_->output);
  } else if (state_ != nullptr) {
    TraceState(*state_, heap);
  }
}

void Future::TraceState(const SharedState& initial, Heap& heap) noexcept {
  const auto* state = &initial;
  std::shared_ptr<SharedState> adopted;
  while (state != nullptr) {
    if (state->frame_owner != nullptr) {
      heap.MarkObject(*state->frame_owner);
    }
    if (state->completion.state != FutureState::Pending) {
      heap.MarkValue(state->completion.value);
    }
    if (state->retained != nullptr) {
      for (const auto value : *state->retained) {
        heap.MarkValue(value);
      }
    }
    if (const auto* awaiter = state->first_awaiter) {
      heap.MarkObject(*awaiter->output);
    }
    for (const auto& waiter : state->waiters) {
      if (const auto* awaiter = waiter.managed) {
        heap.MarkObject(*awaiter->output);
      }
      if (waiter.references != nullptr) {
        for (const auto value : *waiter.references) {
          heap.MarkValue(value);
        }
      }
    }
    adopted = state->adopted.lock();
    state = adopted.get();
  }
}

void Future::AttachHeap(Heap& heap) {
  if (local_isolate_ != nullptr) {
    assert(&local_isolate_->heap() == &heap);
    return;
  }
  if (state_->heap == nullptr) {
    state_->heap = &heap;
    state_->root.Attach(heap);
    heap.WriteRootBarrier(*this);
  }
}

Heap& Future::heap() const noexcept {
  if (local_isolate_ != nullptr) {
    return local_isolate_->heap();
  }
  assert(state_->heap != nullptr);
  return *state_->heap;
}

std::expected<void, ExecutionStatus> Future::Bind(FutureScheduler& scheduler, Heap& heap) {
  if (local_isolate_ != nullptr) {
    return &scheduler == &local_isolate_->scheduler() && &heap == &local_isolate_->heap()
               ? std::expected<void, ExecutionStatus>()
               : std::unexpected(ExecutionStatus::InvalidIsolate);
  }
  if ((state_->scheduler != nullptr && state_->scheduler != &scheduler) ||
      (state_->heap != nullptr && state_->heap != &heap)) {
    return std::unexpected(ExecutionStatus::InvalidIsolate);
  }
  const auto newly_bound = state_->scheduler == nullptr;
  state_->scheduler = &scheduler;
  if (newly_bound) {
    state_->creation_context = scheduler.context();
    state_->run = scheduler.run_;
    TrackRun(state_->run);
    if (state_->external.references() != 0) {
      RegisterExternal();
    }
  }
  if (newly_bound && state_->completion.state == FutureState::Failed &&
      state_->completion.diagnostic.origin.identity == 0) {
    state_->completion.diagnostic.origin.identity = scheduler.NewErrorIdentity();
  }
  AttachHeap(heap);
  if (newly_bound && state_->completion.state == FutureState::Failed &&
      state_->error_observation == SharedState::ErrorObservation::Unobserved) {
    QueueUnhandledError();
  }
  return {};
}

Future Future::Sleep(std::chrono::milliseconds delay, FutureScheduler& scheduler) {
  Future result(&scheduler);
  static_cast<void>(scheduler.After(delay, [result = result.Retained()] mutable {
    std::ignore = result.Complete(::vela::runtime::Value::Null());
  }));
  return result;
}

FutureState Future::state() const noexcept {
  if (local_isolate_ != nullptr) {
    return rooting_ == Rooting::LocalSucceeded ? FutureState::Succeeded : FutureState::Pending;
  }
  return state_->completion.state;
}

std::optional<Value> Future::SharedSucceededValue() const noexcept {
  const auto& result = state_->completion;
  return result.state == FutureState::Succeeded ? std::optional(result.value) : std::nullopt;
}

const FutureResult& Future::result() const noexcept {
  return ShareState()->completion;
}

bool Future::IsCompleted() const noexcept {
  return local_isolate_ != nullptr ? rooting_ == Rooting::LocalSucceeded
                                   : state_->completion_requested.load();
}

std::optional<FutureDiagnostic> Future::error_diagnostic() const {
  return state() == FutureState::Failed ? std::optional(state_->completion.diagnostic)
                                        : std::nullopt;
}

void Future::MarkObserved() const noexcept {
  if (rooting_ == Rooting::LocalPending) {
    rooting_ = Rooting::LocalObserved;
  } else if (state_ != nullptr) {
    state_->error_observation = SharedState::ErrorObservation::Observed;
  }
}

bool Future::CanObserveSharedAwait(const FutureScheduler& scheduler) const noexcept {
  return state_->scheduler == &scheduler && state_->heap != nullptr;
}

void Future::ObserveAdditionalManagedAwait(ManagedFutureAwait& await) const {
  if (local_isolate_ != nullptr && rooting_ == Rooting::LocalSucceeded) {
    local_isolate_->scheduler().PostManagedMicrotask(await);
    return;
  }
  auto& state = *ShareState();
  MarkObserved();
  if (state.completion.state != FutureState::Pending) {
    state.scheduler->PostManagedMicrotask(await);
  } else if (state.first_awaiter == nullptr && state.waiters.empty()) {
    state.first_awaiter = &await;
  } else {
    state.waiters.push_back({.callback = {},
                             .references = {},
                             .context = {},
                             .run = {},
                             .subscription = {},
                             .managed = &await});
  }
}

void Future::ObserveResult(absl::AnyInvocable<void(const FutureResult&)> callback,
                           std::shared_ptr<std::vector<::vela::runtime::Value>> references) const {
  auto& state = *ShareState();
  if (auto* heap = state.heap; heap != nullptr && references != nullptr) {
    heap->WriteRootBarrier(*references);
  }
  const auto context = state.scheduler != nullptr ? state.scheduler->context() : std::nullopt;
  const auto run = state.scheduler != nullptr ? state.scheduler->run_ : nullptr;
  if (run != nullptr) {
    if (run->closed) {
      return;
    }
    TrackRun(run);
  }
  MarkObserved();
  if (state.completion.state == FutureState::Pending) {
    state.waiters.push_back({
        .callback = std::move(callback),
        .references = std::move(references),
        .context = context,
        .run = run,
        .subscription = {},
    });
    return;
  }
  NotifyObserver(std::move(callback), std::move(references), context, run);
}

std::expected<FutureObservation, ExecutionStatus> Future::SubscribeResult(
    absl::AnyInvocable<void(const FutureResult&)> callback) const {
  auto& scheduler = *ShareState()->scheduler;
  assert(scheduler.IsOwnerThread());
  HostMemory memory(heap(), sizeof(FutureObservation::State));
  if (!memory.IsReserved()) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  auto observation = std::make_shared<FutureObservation::State>(
      Retained(), scheduler, std::move(callback), std::move(memory));
  TrackRun(scheduler.run_);
  scheduler.observations_.insert(observation.get());
  MarkObserved();
  if (state_->completion.state == FutureState::Pending) {
    observation->waiter_index = state_->waiters.size();
    state_->waiters.push_back({
        .callback = {},
        .references = {},
        .context = {},
        .run = scheduler.run_,
        .subscription = observation,
    });
  } else {
    observation->Enqueue();
  }
  return FutureObservation(std::move(observation));
}

void Future::NotifyObserver(absl::AnyInvocable<void(const FutureResult&)> callback,
                            std::shared_ptr<std::vector<::vela::runtime::Value>> references,
                            std::optional<ExecutionContext> context,
                            std::shared_ptr<FutureTaskRun> run) const {
  if (run != nullptr && run->closed) {
    return;
  }
  auto observer =
      std::make_unique<Observer>(Retained(), std::move(callback), std::move(references));
  if (state_->scheduler != nullptr) {
    state_->scheduler->microtasks_.push_back({
        .context = context,
        .run = std::move(run),
        .action = [observer = std::move(observer)] { observer->Invoke(); },
    });
  } else {
    observer->Invoke();
  }
}

std::expected<void, FutureCompletionError> Future::Complete(::vela::runtime::Value value) {
  if (local_isolate_ != nullptr && value.IsInteger()) {
    return CompleteInteger(value.AsInteger());
  }
  return Settle({.state = FutureState::Succeeded, .value = value, .diagnostic = {}});
}

std::expected<void, FutureCompletionError> Future::CompleteInteger(std::int64_t value) {
  if (local_isolate_ == nullptr) [[unlikely]] {
    return Settle({.state = FutureState::Succeeded,
                   .value = ::vela::runtime::Value::Integer(value),
                   .diagnostic = {}});
  }
  if (rooting_ == Rooting::LocalSucceeded) {
    return std::unexpected(FutureCompletionError::AlreadyCompleted);
  }
  local_integer_ = value;
  rooting_ = Rooting::LocalSucceeded;
  if (auto* awaiter = std::exchange(local_awaiter_, nullptr)) {
    local_isolate_->scheduler().PostManagedMicrotask(*awaiter);
  }
  return {};
}

std::expected<void, FutureCompletionError> Future::CompleteError(::vela::runtime::Value error) {
  return CompleteError(error, {});
}

std::optional<ExecutionContext> Future::creation_context() const noexcept {
  return local_isolate_ != nullptr ? std::nullopt : state_->creation_context;
}

bool Future::IsRunClosed() const noexcept {
  return state_ != nullptr && state_->run != nullptr && state_->run->closed;
}

std::expected<void, FutureCompletionError> Future::CompleteError(::vela::runtime::Value error,
                                                                 FutureDiagnostic diagnostic) {
  return Settle(
      {.state = FutureState::Failed, .value = error, .diagnostic = std::move(diagnostic)});
}

std::expected<void, FutureCompletionError> Future::Settle(FutureResult result) {
  assert(result.state != FutureState::Pending);
  const auto& state = *ShareState();
  if (result.state == FutureState::Succeeded) {
    const auto value = result.value;
    if ((state.scheduler == nullptr || state.scheduler->IsOwnerThread()) && value.IsObject()) {
      if (const auto* source = Heap::GetFuture(*value.AsObject())) {
        return Adopt(*source);
      }
    }
    return RequestCompletion(std::move(result));
  }
  auto& diagnostic = result.diagnostic;
  if (!diagnostic.origin.captured) {
    auto* scheduler = state.scheduler;
    diagnostic.origin.context = scheduler != nullptr && scheduler->IsOwnerThread()
                                    ? scheduler->context()
                                    : state.creation_context;
    diagnostic.origin.captured = true;
  }
  if (diagnostic.origin.identity == 0 && state.scheduler != nullptr) {
    diagnostic.origin.identity = state.scheduler->NewErrorIdentity();
  }
  return RequestCompletion(std::move(result));
}

std::expected<void, FutureCompletionError> Future::RequestCompletion(FutureResult&& result) {
  if (state_->completion_requested.exchange(true, std::memory_order_acq_rel)) {
    return std::unexpected(FutureCompletionError::AlreadyCompleted);
  }
  if (state_->scheduler != nullptr && !state_->scheduler->IsOwnerThread()) {
    Future self(state_, Rooting::Retained);
    state_->scheduler->PostInRun(
        [self = std::move(self), result = std::move(result)] mutable {
          self.Publish(std::move(result));
        },
        state_->run);
    return {};
  }
  Publish(std::move(result));
  return {};
}

void Future::Publish(FutureResult result) {
  if (result.state == FutureState::Succeeded && result.value.IsObject()) {
    if (const auto* source = Heap::GetFuture(*result.value.AsObject())) {
      if (const auto checked = CheckAdoption(*source); checked) {
        Follow(*source);
      } else {
        const auto status = FutureCompletionStatus(checked.error());
        Publish({
            .state = FutureState::Failed,
            .value = ::vela::runtime::Value::Null(),
            .diagnostic =
                {
                    .message = std::string(ExecutionStatusName(status)),
                    .stack_trace = {},
                    .status = status,
                    .origin = {.context = state_->creation_context, .captured = true},
                },
        });
      }
      return;
    }
  }
  state_->completion = std::move(result);
  if (state_->completion.state != FutureState::Failed) {
    MarkObserved();
  }
  state_->retained.reset();
  state_->adopted.reset();
  if (auto* heap = state_->heap; heap != nullptr) {
    heap->WriteRootBarrier(std::span(&state_->completion.value, 1));
  }
  auto waiters = std::move(state_->waiters);
  state_->cancelled_waiters = 0;
  if (auto* awaiter = std::exchange(state_->first_awaiter, nullptr)) {
    state_->scheduler->PostManagedMicrotask(*awaiter);
  }
  for (auto& waiter : waiters) {
    if (auto* awaiter = waiter.managed) {
      state_->scheduler->PostManagedMicrotask(*awaiter);
    } else if (const auto observation = waiter.subscription.lock()) {
      observation->waiter_index.reset();
      if (observation->future) {
        observation->Enqueue();
      }
    } else if (waiter.callback) {
      NotifyObserver(std::move(waiter.callback), std::move(waiter.references), waiter.context,
                     std::move(waiter.run));
    }
  }
  if (state_->scheduler != nullptr &&
      state_->error_observation == SharedState::ErrorObservation::Unobserved) {
    QueueUnhandledError();
  }
}

std::expected<void, FutureCompletionError> Future::Adopt(const Future& source) {
  if (const auto checked = CheckAdoption(source); !checked) {
    return checked;
  }
  if (state_->completion_requested.exchange(true, std::memory_order_acq_rel)) {
    return std::unexpected(FutureCompletionError::AlreadyCompleted);
  }
  Follow(source);
  return {};
}

std::expected<void, FutureCompletionError> Future::CheckAdoption(const Future& source) const {
  const auto& target = *ShareState();
  auto* source_isolate = source.local_isolate_;
  const auto* source_scheduler =
      source_isolate != nullptr ? &source_isolate->scheduler() : source.state_->scheduler;
  const auto* source_heap =
      source_isolate != nullptr ? &source_isolate->heap() : source.state_->heap;
  if ((target.scheduler != nullptr && source_scheduler != nullptr &&
       target.scheduler != source_scheduler) ||
      (target.heap != nullptr && source_heap != nullptr && target.heap != source_heap)) {
    return std::unexpected(FutureCompletionError::DifferentIsolate);
  }
  for (auto dependency = source.ShareState(); dependency != nullptr;
       dependency = dependency->adopted.lock()) {
    if (state_ == dependency) {
      return std::unexpected(FutureCompletionError::SelfAdoption);
    }
  }
  return {};
}

void Future::Follow(const Future& source) {
  state_->adopted = source.state_;
  state_->retained.reset();
  auto target = Internal();
  source.ObserveResult([target](const FutureResult& result) mutable { target.Publish(result); });
}

void Future::QueueUnhandledError() const {
  state_->scheduler->PostErrorCheckpoint({
      .context = state_->creation_context,
      .run = state_->run,
      .action = [self = Retained()] { self.ReportUnhandledError(); },
  });
}

void Future::ReportUnhandledError() const {
  if (state_->completion.state != FutureState::Failed ||
      state_->error_observation != SharedState::ErrorObservation::Unobserved) {
    return;
  }
  state_->error_observation = SharedState::ErrorObservation::ReportedUnhandled;
  if (auto* scheduler = state_->scheduler) {
    scheduler->NotifyUnhandledError(*this, state_->completion.value);
  }
}

std::expected<void, FutureCompletionError> Completer::Complete(::vela::runtime::Value value) {
  return Settle({.state = FutureState::Succeeded, .value = value, .diagnostic = {}});
}

FutureCompletionEndpoint Completer::Detach() && {
  auto* scheduler = future_.state_->scheduler;
  assert(scheduler != nullptr && scheduler->IsOwnerThread());
  future_ = future_.Retained();
  return FutureCompletionEndpoint::Create(*scheduler, std::move(*this));
}
std::expected<void, FutureCompletionError> Completer::CompleteError(::vela::runtime::Value error) {
  return CompleteError(error, {});
}
std::expected<void, FutureCompletionError> Completer::CompleteError(::vela::runtime::Value error,
                                                                    FutureDiagnostic diagnostic) {
  return Settle(
      {.state = FutureState::Failed, .value = error, .diagnostic = std::move(diagnostic)});
}

std::expected<void, FutureCompletionError> Completer::Settle(FutureResult result) {
  const auto completion = future_.Settle(std::move(result));
  if (completion && producer_ != nullptr) {
    producer_->Release();
  }
  return completion;
}

}  // namespace vela::runtime
