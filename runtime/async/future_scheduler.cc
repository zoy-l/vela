#include "runtime/async/future.h"
#include "runtime/isolate/external_resources.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/functional/any_invocable.h>

#include "runtime/async/execution_context.h"
#include "runtime/heap/heap.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/graph.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {
bool CanWaitForEvents(FuturePumpMode mode, std::size_t host_sources) noexcept {
  return mode == FuturePumpMode::WaitForCompletion ||
         (mode == FuturePumpMode::WaitForHost && host_sources != 0);
}
}  // namespace

void Timer::Cancel() noexcept {
  if (state_ != nullptr) {
    Close(state_);
  }
}

void Timer::Close(const std::shared_ptr<State>& owned) noexcept {
  auto& state = *owned;
  if (state.access == Access::Scheduler) {
    if (auto* scheduler = std::exchange(state.scheduler, nullptr)) {
      auto retired = std::move(state.callback);
      scheduler->RemoveTimerEvent(state);
    }
    return;
  }
  absl::AnyInvocable<void()> retired;
  FutureScheduler* scheduler = nullptr;
  {
    const std::scoped_lock lock(state.mutex);
    scheduler = state.scheduler;
    if (scheduler == nullptr) {
      return;
    }
    if (!scheduler->IsOwnerThread()) {
      if (!state.cancelled.exchange(true)) {
        scheduler->PostMicrotask([state = owned] { Close(state); });
      }
      return;
    }
    state.cancelled = true;
    state.scheduler = nullptr;
    retired.swap(state.callback);
  }
  scheduler->RemoveTimerEvent(state);
}

FutureScheduler::~FutureScheduler() {
  Shutdown();
}

void FutureScheduler::Shutdown() {
  assert(IsOwnerThread());
  SetWakeupCallback({});
  CloseObservations();
  for (const auto& [identity, state] : completion_endpoints_) {
    FutureCompletionEndpoint::Close(*state, FutureCompletionEndpoint::CloseReason::Shutdown);
  }
  completion_endpoints_.clear();
  ReceiveMessages();
  host_events_.clear();
  DiscardMicrotasks();
  observed_checkpoints_ = 0;
  checkpoints_.clear();
  for (auto next = NextTimerQueue(); next != TimerQueue::Empty; next = NextTimerQueue()) {
    if (next == TimerQueue::Managed) {
      const auto timer = TakeManagedTimer();
      if (timer.discard != nullptr) {
        timer.discard(*timer.anchor);
      }
    } else {
      const auto event = next == TimerQueue::Immediate ? RemoveImmediateEvent(0) : RemoveEvent(0);
      Timer::Close(event.state);
    }
  }
  // 宿主可在上面的事件关闭完成前投递取消；所有定时器断开后再收走这些消息。
  ReceiveMessages();
  host_events_.clear();
}

FutureRunScope::FutureRunScope(FutureScheduler& scheduler)
    : scheduler_(&scheduler), previous_(scheduler.run_), run_(std::make_shared<FutureTaskRun>()) {
  scheduler.run_ = run_;
}

FutureRunScope::~FutureRunScope() {
  Close();
}

void FutureRunScope::Close() {
  if (!run_->closed) {
    scheduler_->CloseRun(*run_);
    scheduler_->run_ = previous_;
  }
}

void FutureScheduler::CloseRun(FutureTaskRun& run) {
  assert(IsOwnerThread());
  run.closed = true;
  if (reactivity_ != nullptr && reactivity_->graph() != nullptr) {
    reactivity_->graph()->CloseRun(run);
  }
  CloseRunEndpoints(run);
  CloseRunObservations(run);
  ReceiveMessages();
  // 捕获对象的析构可能向其它运行投递端点清理，先移走任务，避免重入正在压缩的队列。
  std::vector<Task> retired;
  const auto retire = [&run, &retired](Task& task) {
    if (task.run.get() != &run) {
      return false;
    }
    retired.push_back(std::move(task));
    return true;
  };
  std::erase_if(host_events_, retire);
  std::erase_if(microtasks_, retire);
  std::erase_if(checkpoints_, [&](Checkpoint& checkpoint) { return retire(checkpoint.task); });
  std::vector<std::shared_ptr<Timer::State>> timers;
  const auto retain_timer = [&run, &timers](const Event& event) {
    if (event.state != nullptr && event.state->run.get() == &run) {
      timers.push_back(event.state);
    }
  };
  for (const auto& event : immediate_events_) {
    retain_timer(event);
  }
  for (const auto& event : events_) {
    retain_timer(event);
  }
  for (const auto& timer : timers) {
    Timer::Close(timer);
  }
  CloseRunFutures(run);
}

void FutureScheduler::RetireCompletionEndpoint(std::uint64_t identity) {
  const auto found = completion_endpoints_.find(identity);
  FutureCompletionEndpoint::Close(*found->second, FutureCompletionEndpoint::CloseReason::Retired);
  completion_endpoints_.erase(found);
}

void FutureScheduler::AppendExternalResources(std::vector<ExternalResourceInfo>& result) const {
  external_resources_.AppendTo(result);
  const auto accesses = host_accesses_.load(std::memory_order_acquire);
  if (accesses != 0) {
    result.push_back(
        {.kind = ExternalResourceKind::HostAccess, .identity = 0, .references = accesses});
  }
}

void FutureScheduler::AddSuspendedFrame(std::size_t saved_bytes) noexcept {
  ++suspended_frames_;
  saved_state_bytes_ += saved_bytes;
}

void FutureScheduler::RemoveSuspendedFrame(std::size_t saved_bytes) noexcept {
  --suspended_frames_;
  saved_state_bytes_ -= saved_bytes;
}

void FutureScheduler::PostMicrotask(absl::AnyInvocable<void()> task) {
  if (IsOwnerThread()) {
    PostMicrotaskOnOwner(std::move(task));
    return;
  }
  PostInRun(std::move(task), nullptr);
}

void FutureScheduler::PostManagedMicrotask(ManagedFutureAwait& await) {
  PublishMicrotask([&] {
    if (HasMicrotasks()) {
      microtasks_.push_back({.context = {}, .run = {}, .action = {}, .managed = &await});
    } else {
      first_managed_microtask_ = &await;
    }
    if (heap_->IsCollecting()) {
      const auto value = Value::Object(await.output);
      heap_->WriteRootBarrier(std::span(&value, 1));
    }
  });
}

void FutureScheduler::TraceManagedMicrotasks(Heap& heap) const noexcept {
  if (const auto* first = first_managed_microtask_) {
    heap.MarkObject(*first->output);
  }
  for (const auto& task : microtasks_) {
    if (const auto* await = task.managed) {
      heap.MarkObject(*await->output);
    }
  }
}

void FutureScheduler::DiscardMicrotasks() noexcept {
  if (const auto* first = std::exchange(first_managed_microtask_, nullptr)) {
    heap_->ReleaseFutureFrame(*first->output);
  }
  for (auto& task : microtasks_) {
    if (const auto* await = std::exchange(task.managed, nullptr)) {
      heap_->ReleaseFutureFrame(*await->output);
    }
  }
  first_microtask_ = nullptr;
  microtasks_.clear();
}

void FutureScheduler::EnqueueObservedErrorCheckpoints(std::uint32_t count) {
  if (run_ != nullptr && run_->closed) {
    return;
  }
  if (run_ == nullptr && checkpoints_.empty()) {
    const auto was_empty = observed_checkpoints_ == 0;
    observed_checkpoints_ += count;
    if (was_empty) {
      NotifyHostOnOwner(WakeupReason::Microtask);
    }
    return;
  }
  if (!checkpoints_.empty()) {
    auto& tail = checkpoints_.back();
    if (!tail.task.action && tail.task.run == run_) {
      tail.count += count;
      return;
    }
  }
  checkpoints_.push_back({.task = {.context = {}, .run = run_, .action = {}}, .count = count});
  NotifyHostOnOwner(WakeupReason::Microtask);
}

void FutureScheduler::PostErrorCheckpoint(Task task) {
  checkpoints_.push_back({.task = std::move(task)});
  NotifyHostOnOwner(WakeupReason::Microtask);
}

void FutureScheduler::PostInRun(absl::AnyInvocable<void()> task,
                                std::shared_ptr<FutureTaskRun> run) {
  if (IsOwnerThread()) {
    if (run == nullptr || !run->closed) {
      EnqueueMicrotask(context_, std::move(run), std::move(task));
    }
    return;
  }
  auto message = std::make_unique<Message>();
  message->run = std::move(run);
  message->action = std::move(task);
  auto* head = incoming_.load(std::memory_order_relaxed);
  while (true) {
    message->next = head;
    if (incoming_.compare_exchange_weak(head, message.get(), std::memory_order_release,
                                        std::memory_order_relaxed)) {
      break;
    }
  }
  std::ignore = message.release();
  wakeup_->release();
  NotifyHost();
}

void FutureScheduler::ReceiveMessages() {
  if (!HasIncomingMessages()) {
    return;
  }
  auto* message = incoming_.exchange(nullptr, std::memory_order_acquire);
  Message* ordered = nullptr;
  while (message != nullptr) {
    auto* next = message->next;
    message->next = ordered;
    ordered = message;
    message = next;
  }
  while (ordered != nullptr) {
    std::unique_ptr<Message> current(ordered);
    ordered = ordered->next;
    if (current->run == nullptr || !current->run->closed) {
      host_events_.push_back({
          .context = std::nullopt,
          .run = std::move(current->run),
          .action = std::move(current->action),
      });
    }
  }
}

FutureScheduler::ErrorCallback FutureScheduler::SetUnhandledErrorHandler(ErrorCallback callback) {
  assert(IsOwnerThread());
  return std::exchange(unhandled_error_handler_, std::move(callback));
}

void FutureScheduler::SetWakeupCallback(WakeupCallback callback) {
  assert(IsOwnerThread());
  {
    std::unique_lock lock(wakeup_mutex_);
    // 先停止登记，等待已登记的发布线程归还旧回调的借用。
    accepting_wakeups_ = false;
    wakeup_idle_.wait(lock, [this] { return wakeups_in_flight_ == 0; });
    wakeup_callback_.swap(callback);
    accepting_wakeups_ = static_cast<bool>(wakeup_callback_);
  }
  // 等待期间发布的消息仍在队列中，安装后统一检查。
  if (wakeup_callback_ && HasPendingWakeup()) {
    wakeup_callback_();
  }
}

void FutureScheduler::NotifyHost() noexcept {
  {
    const std::scoped_lock lock(wakeup_mutex_);
    if (!accepting_wakeups_) {
      return;
    }
    ++wakeups_in_flight_;
  }
  wakeup_callback_();
  const std::scoped_lock lock(wakeup_mutex_);
  if (--wakeups_in_flight_ == 0 && !accepting_wakeups_) {
    wakeup_idle_.notify_one();
  }
}

void FutureScheduler::NotifyUnhandledError(const Future& future, ::vela::runtime::Value error) {
  if (unhandled_error_handler_) {
    unhandled_error_handler_(future, error);
  }
}

HostEventSource::HostEventSource(FutureScheduler& scheduler) : scheduler_(&scheduler) {
  ++scheduler_->host_sources_;
}

HostEventSource::~HostEventSource() {
  Release();
}

void HostEventSource::Release() noexcept {
  if (live_.exchange(false)) {
    --scheduler_->host_sources_;
    scheduler_->wakeup_->release();
  }
}

Completer FutureScheduler::CreateHostCompleter() {
  return {Future(this), std::make_shared<HostEventSource>(*this)};
}

Timer FutureScheduler::After(std::chrono::milliseconds delay, absl::AnyInvocable<void()> callback) {
  return ScheduleTimer(delay, {}, std::make_shared<Timer::State>(std::move(callback)));
}

Timer FutureScheduler::Periodic(std::chrono::milliseconds interval,
                                absl::AnyInvocable<void()> callback) {
  return ScheduleTimer(interval, interval, std::make_shared<Timer::State>(std::move(callback)));
}

Timer FutureScheduler::ScheduleTimer(std::chrono::milliseconds delay,
                                     std::chrono::milliseconds interval,
                                     std::shared_ptr<Timer::State> state) {
  Timer handle(state);
  EnqueueTimer(delay, interval, std::move(state));
  return handle;
}

void FutureScheduler::EnqueueTimer(std::chrono::milliseconds delay,
                                   std::chrono::milliseconds interval,
                                   std::shared_ptr<Timer::State> state) {
  assert(IsOwnerThread());
  auto& timer = *state;
  timer.scheduler = this;
  timer.context = context_;
  timer.run = run_;
  const auto immediate = delay == std::chrono::milliseconds::zero();
  Event event{
      .time = NextEventTime(delay),
      .interval = interval,
      .state = std::move(state),
  };
  if (immediate) {
    timer.immediate = true;
    timer.event_index = first_immediate_index_ + immediate_events_.size();
    immediate_events_.push_back(std::move(event));
    ++live_immediate_events_;
  } else {
    PushEvent(std::move(event));
  }
  NotifyHostOnOwner(WakeupReason::Timer);
}

FutureScheduler::EventTime FutureScheduler::NextEventTime(std::chrono::milliseconds delay) {
  // 没有既存 deadline 时，之后新注册的正延时事件总晚于当前零延时事件。
  const auto deadline =
      delay.count() == 0 && events_.empty() ? Clock::time_point::min() : Clock::now() + delay;
  return {.deadline = deadline, .sequence = next_sequence_++};
}

void FutureScheduler::PostManagedImmediateTimer(HeapObject& anchor,
                                                ManagedTimerAction action,
                                                ManagedTimerDiscard discard) {
  assert(IsOwnerThread() && heap_ != nullptr && IsUnscoped());
  auto& timers = managed_timers_;
  if (timers.size() == timers.capacity() && first_managed_timer_ > 0 &&
      first_managed_timer_ >= timers.size() / 2) {
    timers.erase(timers.begin(),
                 timers.begin() + static_cast<std::ptrdiff_t>(first_managed_timer_));
    first_managed_timer_ = 0;
  }
  timers.push_back(
      {.time = NextEventTime({}), .anchor = &anchor, .action = action, .discard = discard});
  if (heap_->IsCollecting()) {
    const auto root = Value::Object(&anchor);
    heap_->WriteRootBarrier(std::span(&root, 1));
  }
  NotifyHostOnOwner(WakeupReason::Timer);
}

FutureScheduler::ManagedTimer FutureScheduler::TakeManagedTimer() {
  const auto timer = managed_timers_[first_managed_timer_++];
  if (first_managed_timer_ == managed_timers_.size()) {
    managed_timers_.clear();
    first_managed_timer_ = 0;
  }
  return timer;
}

void FutureScheduler::TraceManagedTimers(Heap& heap) const noexcept {
  for (const auto& timer : std::span(managed_timers_).subspan(first_managed_timer_)) {
    heap.MarkObject(*timer.anchor);
  }
}

void FutureScheduler::FireManagedTimer(const std::function<bool()>& pending) {
  const auto timer = TakeManagedTimer();
  const auto anchor = Value::Object(timer.anchor);
  auto** head = heap_->native_stack_roots_head();
  NativeStackRoots roots{.values = &anchor, .count = 1, .previous = *head};
  // 出队与挂链之间没有分配；队列发布时已经执行了本引用的写屏障。
  *head = &roots;
  ExecuteAction({}, {}, [&timer] { timer.action(*timer.anchor); });
  *head = roots.previous;
  DrainMicrotasks(pending);
}

void FutureScheduler::ExecuteManagedMicrotask(ManagedFutureAwait& await) {
  auto& output = *await.output;
  const auto unscoped = IsUnscoped();
  // Completing a local integer Future only publishes state and enqueues its observer.
  using Completion = ManagedFutureAwait::Completion;
  auto completion = unscoped ? await.CompleteConstant() : Completion::NeedsResume;
  if (completion == Completion::Completed) {
    heap_->ReleaseFutureFrame(output);
    return;
  }
  if (completion == Completion::Rescheduled) {
    return;
  }
  const auto anchor = Value::Object(&output);
  auto** head = heap_->native_stack_roots_head();
  NativeStackRoots roots{.values = &anchor, .count = 1, .previous = *head};
  // 队列迁移到活动根链期间不执行分配，回调退出后立即注销帧。
  *head = &roots;
  if (unscoped) [[likely]] {
    // 托管续延只来自绑定了堆和响应式上下文的 Isolate。
    const ReactiveTaskScope reactive(*reactivity_);
    completion = await.Resume();
    context_.reset();
  } else {
    ExecuteAction({}, {}, [&] { completion = await.Resume(); });
  }
  if (completion != Completion::Rescheduled) {
    heap_->ReleaseFutureFrame(output);
  }
  *head = roots.previous;
}

void FutureScheduler::ExecuteTask(Task task) {
  if (task.managed != nullptr) {
    ExecuteManagedMicrotask(*task.managed);
  } else {
    ExecuteAction(task.context, std::move(task.run), [&task] { task.action(); });
  }
}

template <class Action>
void FutureScheduler::ExecuteAction(const std::optional<ExecutionContext>& context,
                                    std::shared_ptr<FutureTaskRun> task_run,
                                    Action action) {
  if (task_run != nullptr && task_run->closed) {
    return;
  }
  std::optional<ReactiveTaskScope> reactive_scope;
  if (reactivity_ != nullptr) {
    reactive_scope.emplace(*reactivity_);
  }
  if (task_run == nullptr && run_ == nullptr && !context && !context_) {
    action();
    context_.reset();
    return;
  }
  const auto* active_run = task_run.get();
  auto previous = std::exchange(run_, std::move(task_run));
  const ExecutionContextScope scope(*this, context);
  action();
  // 回调可关闭当前运行并恢复其外层；不能再把已关闭的归属写回调度器。
  if (run_.get() == active_run && (previous == nullptr || !previous->closed)) {
    run_ = std::move(previous);
  }
}

bool FutureScheduler::HasReactiveWork() const noexcept {
  const auto* graph = reactivity_ == nullptr ? nullptr : reactivity_->graph();
  return graph != nullptr && graph->HasPending();
}

FutureScheduler::MicrotaskKind FutureScheduler::NextMicrotask() const noexcept {
  if (first_managed_microtask_ != nullptr) {
    return MicrotaskKind::Managed;
  }
  if (first_microtask_) {
    return MicrotaskKind::Inline;
  }
  if (!microtasks_.empty()) {
    return MicrotaskKind::Queued;
  }
  if (HasReactiveWork()) {
    return MicrotaskKind::Reactive;
  }
  return HasCheckpoint() ? MicrotaskKind::Checkpoint : MicrotaskKind::None;
}

bool FutureScheduler::HasQueuedMicrotaskWork() const noexcept {
  const auto* graph = reactivity_ == nullptr ? nullptr : reactivity_->graph();
  // 更新边界或挂起波次可阻止当前交付，宿主仍需看到已入队的工作。
  return (graph != nullptr && graph->HasQueuedWork()) || NextMicrotask() != MicrotaskKind::None;
}

bool FutureScheduler::HasPendingWakeup() const noexcept {
  return HasQueuedMicrotaskWork() || !host_events_.empty() || HasIncomingMessages() ||
         NextTimerQueue() != TimerQueue::Empty;
}

void FutureScheduler::DrainCheckpoint(const std::function<bool()>& pending) {
  if (observed_checkpoints_ != 0) {
    // 队首无回调检查点与队列共享顺序；逐步 pump 仍观察每一次边界。
    observed_checkpoints_ = pending ? observed_checkpoints_ - 1 : 0;
    return;
  }
  auto& checkpoint = checkpoints_.front();
  if (!checkpoint.task.action) {
    // 逐任务 pump 仍消耗每个原检查点。
    if (!pending || --checkpoint.count == 0) {
      checkpoints_.pop_front();
    }
    return;
  }
  auto task = std::move(checkpoint.task);
  checkpoints_.pop_front();
  ExecuteTask(std::move(task));
}

void FutureScheduler::DrainMicrotasks(const std::function<bool()>& pending) {
  DrainMicrotasks(pending, NextMicrotask());
}

void FutureScheduler::DrainMicrotasks(const std::function<bool()>& pending, MicrotaskKind next) {
  const auto previous_boundary = std::exchange(has_microtask_boundary_, static_cast<bool>(pending));
  const auto was_draining = std::exchange(draining_microtasks_, true);
  for (; next != MicrotaskKind::None; next = NextMicrotask()) {
    if (pending) {
      if (!pending()) {
        break;
      }
      // 调用者的边界函数可能执行用户代码，返回后按当前优先级重新选择。
      next = NextMicrotask();
    }
    switch (next) {
      case MicrotaskKind::None:
        break;
      case MicrotaskKind::Managed:
        ExecuteManagedMicrotask(*std::exchange(first_managed_microtask_, nullptr));
        break;
      case MicrotaskKind::Inline: {
        auto action = std::move(first_microtask_);
        first_microtask_ = nullptr;
        ExecuteTask({.context = {}, .run = {}, .action = std::move(action)});
        break;
      }
      case MicrotaskKind::Queued: {
        auto task = std::move(microtasks_.front());
        microtasks_.pop_front();
        ExecuteTask(std::move(task));
        break;
      }
      case MicrotaskKind::Reactive:
        reactivity_->graph()->DeliverWave();
        break;
      case MicrotaskKind::Checkpoint:
        DrainCheckpoint(pending);
        break;
    }
  }
  has_microtask_boundary_ = previous_boundary;
  draining_microtasks_ = was_draining;
  if (!was_draining && deferred_wakeup_ != WakeupReason::None) {
    const auto reason = std::exchange(deferred_wakeup_, WakeupReason::None);
    // 最后一个定时器也可能已被取消，宿主仍需重新查询截止时间。
    if (reason == WakeupReason::Timer || HasQueuedMicrotaskWork()) {
      NotifyHostOnOwner(reason);
    }
  }
}

FuturePumpStep FutureScheduler::PumpOne(FuturePumpMode mode, const std::function<bool()>& pending) {
  assert(IsOwnerThread());
  const ExternalResource execution(external_resources_, ExternalResourceKind::Execution);
  return PumpNext(mode, pending);
}

FuturePumpStep FutureScheduler::PumpNext(FuturePumpMode mode,
                                         const std::function<bool()>& pending) {
  auto* graph = reactivity_ == nullptr ? nullptr : reactivity_->graph();
  if (graph != nullptr) {
    graph->ResumePending();
  }
  while (true) {
    if (pending && !pending()) {
      return FuturePumpStep::Idle;
    }
    if (const auto next = NextMicrotask(); next != MicrotaskKind::None) {
      DrainMicrotasks(pending, next);
      return FuturePumpStep::Executed;
    }
    ReceiveMessages();
    if (!host_events_.empty()) {
      auto event = std::move(host_events_.front());
      host_events_.pop_front();
      ExecuteTask(std::move(event));
      DrainMicrotasks(pending);
      return FuturePumpStep::Executed;
    }
    const auto next = NextTimerQueue();
    if (next == TimerQueue::Empty) {
      if (!CanWaitForEvents(mode, host_sources_.load())) {
        return FuturePumpStep::Idle;
      }
      wakeup_->acquire();
      continue;
    }
    if (next == TimerQueue::Managed) {
      FireManagedTimer(pending);
      return FuturePumpStep::Executed;
    }
    if (next == TimerQueue::Immediate) {
      auto event = RemoveImmediateEvent(0);
      if (event.state->cancelled.load()) {
        Timer::Close(event.state);
        continue;
      }
      Fire(std::move(event), pending);
      return FuturePumpStep::Executed;
    }
    if (const auto step = PumpDeadline(mode, pending)) {
      return *step;
    }
  }
}

std::optional<FuturePumpStep> FutureScheduler::PumpDeadline(FuturePumpMode mode,
                                                            const std::function<bool()>& pending) {
  const auto& next = events_.front();
  if (next.state->cancelled.load()) {
    const auto event = RemoveEvent(0);
    Timer::Close(event.state);
    return std::nullopt;
  }
  const auto deadline = next.time.deadline;
  if (deadline > Clock::now()) {
    if (mode == FuturePumpMode::ReadyWork) {
      return FuturePumpStep::Idle;
    }
    std::ignore = wakeup_->try_acquire_until(deadline);
    return std::nullopt;
  }
  Fire(RemoveEvent(0), pending);
  return FuturePumpStep::Executed;
}

void FutureScheduler::Fire(Event event, const std::function<bool()>& pending) {
  auto& state = *event.state;
  auto callback = std::move(state.callback);
  if (callback && !state.cancelled.load()) {
    ExecuteAction(state.context, state.run, [&callback] { callback(); });
    DrainMicrotasks(pending);
  }
  if (event.interval.count() > 0 && !state.cancelled.load() &&
      (state.run == nullptr || !state.run->closed)) {
    state.callback = std::move(callback);
    event.time = NextEventTime(event.interval);
    PushEvent(std::move(event));
  } else if (state.access == Timer::Access::Shared) {
    Timer::Close(event.state);
  }
}

void FutureScheduler::PushEvent(Event event) {
  const auto index = events_.size();
  auto& state = *event.state;
  state.immediate = false;
  state.event_index = index;
  events_.push_back(std::move(event));
  ReorderEvent(index);
}

FutureScheduler::Event FutureScheduler::RemoveEvent(std::size_t index) {
  auto event = std::move(events_[index]);
  const auto last = events_.size() - 1;
  if (index != last) {
    events_[index] = std::move(events_.back());
    events_[index].state->event_index = index;
  }
  events_.pop_back();
  event.state->event_index = Timer::State::kNotQueued;
  if (index < events_.size()) {
    ReorderEvent(index);
  }
  return event;
}

FutureScheduler::Event FutureScheduler::RemoveImmediateEvent(std::size_t index) {
  auto event = std::move(immediate_events_[index]);
  event.state->event_index = Timer::State::kNotQueued;
  --live_immediate_events_;
  while (!immediate_events_.empty() && immediate_events_.front().state == nullptr) {
    immediate_events_.pop_front();
    ++first_immediate_index_;
  }
  while (!immediate_events_.empty() && immediate_events_.back().state == nullptr) {
    immediate_events_.pop_back();
  }
  if (immediate_events_.size() - live_immediate_events_ > live_immediate_events_) {
    CompactImmediateEvents();
  }
  return event;
}

void FutureScheduler::CompactImmediateEvents() {
  // 两端都被存活事件占用时，仍要回收中间空槽并修复存活句柄的索引。
  auto& events = immediate_events_;
  const auto empty_slots =
      std::ranges::remove_if(events, [](const Event& event) { return event.state == nullptr; });
  events.erase(empty_slots.begin(), empty_slots.end());
  first_immediate_index_ = 0;
  std::size_t index = 0;
  for (auto& event : events) {
    event.state->event_index = index++;
  }
}

FutureScheduler::TimerQueue FutureScheduler::NextTimerQueue() const noexcept {
  const auto* immediate = immediate_events_.empty() ? nullptr : &immediate_events_.front().time;
  const auto* managed =
      managed_timers_.empty() ? nullptr : &managed_timers_[first_managed_timer_].time;
  const auto select_managed =
      managed != nullptr && (immediate == nullptr || managed->sequence < immediate->sequence);
  const auto* ready = select_managed ? managed : immediate;
  if (events_.empty()) {
    if (ready == nullptr) {
      return TimerQueue::Empty;
    }
  } else if (ready == nullptr || !EventOrder{}(events_.front().time, *ready)) {
    return TimerQueue::Deadline;
  }
  return select_managed ? TimerQueue::Managed : TimerQueue::Immediate;
}

std::optional<FutureScheduler::Clock::time_point> FutureScheduler::NextTimerDeadline()
    const noexcept {
  assert(IsOwnerThread());
  switch (NextTimerQueue()) {
    case TimerQueue::Empty:
      return std::nullopt;
    case TimerQueue::Deadline:
      return events_.front().time.deadline;
    case TimerQueue::Immediate:
    case TimerQueue::Managed:
      return Clock::now();
  }
  std::unreachable();
}

void FutureScheduler::RemoveTimerEvent(const Timer::State& state) {
  const auto index = state.event_index;
  if (index != Timer::State::kNotQueued) {
    std::ignore =
        state.immediate ? RemoveImmediateEvent(index - first_immediate_index_) : RemoveEvent(index);
    NotifyHostOnOwner(WakeupReason::Timer);
  }
}

void FutureScheduler::SwapEvents(std::size_t first, std::size_t second) noexcept {
  auto& first_event = events_[first];
  auto& second_event = events_[second];
  std::swap(first_event, second_event);
  first_event.state->event_index = first;
  second_event.state->event_index = second;
}

void FutureScheduler::ReorderEvent(std::size_t index) noexcept {
  const EventOrder order;
  while (index != 0) {
    const auto parent = (index - 1) / 2;
    if (!order(events_[parent].time, events_[index].time)) {
      break;
    }
    SwapEvents(parent, index);
    index = parent;
  }
  const auto size = events_.size();
  while (index < size / 2) {
    auto child = (index * 2) + 1;
    if (child + 1 < size && order(events_[child].time, events_[child + 1].time)) {
      ++child;
    }
    if (!order(events_[index].time, events_[child].time)) {
      break;
    }
    SwapEvents(index, child);
    index = child;
  }
}

bool FutureScheduler::IsOwnerThread() const noexcept {
  return owner_ == std::this_thread::get_id();
}

bool FutureScheduler::CanSchedule(std::chrono::milliseconds duration) noexcept {
  const auto count = duration.count();
  return count == 0 ||
         (count > 0 && duration <= std::chrono::duration_cast<std::chrono::milliseconds>(
                                       Clock::time_point::max() - Clock::now()));
}

FuturePumpResult FutureScheduler::PumpUntil(Future& root, FuturePumpMode mode) {
  assert(IsOwnerThread());
  if (!root.is_pending()) {
    return FuturePumpResult::Completed;
  }
  const ExternalResource execution(external_resources_, ExternalResourceKind::Execution);
  const std::function<bool()> pending;
  while (true) {
    if (HasMicrotasks()) {
      [[clang::always_inline]] DrainMicrotasks(pending);
    } else if (PumpNext(mode, pending) == FuturePumpStep::Idle) {
      return FuturePumpResult::Idle;
    }
    if (!root.is_pending()) {
      return FuturePumpResult::Completed;
    }
  }
}

}  // namespace vela::runtime
