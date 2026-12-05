#include "runtime/native/native_control.h"
#include "runtime/native/native_stack.h"

#include <atomic>
#include <cstdint>
#include <deque>
#include <expected>
#include <memory>
#include <mutex>
#include <semaphore>
#include <utility>

#include <absl/functional/any_invocable.h>

#include "base/execution_status.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_debugger.h"

namespace vela::runtime {
namespace {

constexpr std::uint8_t kQueuedAction = 1U << 1U;
constexpr std::uint8_t kDebuggerAttached = 1U << 3U;

[[clang::noinline]] absl::AnyInvocable<void()> TakeQueuedSafepoint(NativeSafepointQueue& queue) {
  const std::scoped_lock lock(queue.mutex);
  auto queued = std::move(queue.actions.front());
  queue.actions.pop_front();
  if (queue.actions.empty()) {
    queue.requests.external.fetch_and(static_cast<std::uint8_t>(~kQueuedAction),
                                      std::memory_order_release);
  }
  return queued;
}

}  // namespace

NativeSafepointEndpoint::NativeSafepointEndpoint(std::shared_ptr<NativeSafepointQueue> queue)
    : queue_(std::move(queue)) {}

void NativeSafepointEndpoint::RequestStop() const noexcept {
  queue_->requests.external.fetch_or(kNativeStopRequested, std::memory_order_release);
  const std::scoped_lock lock(queue_->mutex);
  queue_->closed = true;
  if (const auto wakeup = queue_->wakeup.lock()) {
    wakeup->release();
  }
}

std::expected<void, NativeSafepointError> NativeSafepointEndpoint::Post(
    absl::AnyInvocable<void()> action) const {
  const std::scoped_lock lock(queue_->mutex);
  if (queue_->closed) {
    return std::unexpected(NativeSafepointError::Stopped);
  }
  queue_->actions.push_back(std::move(action));
  queue_->requests.external.fetch_or(kQueuedAction, std::memory_order_release);
  if (const auto wakeup = queue_->wakeup.lock()) {
    wakeup->release();
  }
  return {};
}

NativeControl::NativeControl(std::weak_ptr<std::counting_semaphore<>> wakeup)
    : queue_(std::make_shared<NativeSafepointQueue>()) {
  auto& control = queue_->control;
  control.requests = &queue_->requests;
  if (const auto bounds = CurrentNativeStackBounds()) {
    if (const auto limit = NativeStackLimit(*bounds)) {
      control.callback_stack_limit = *limit;
      if (IsOnNativeThreadStack()) {
        control.cached_stack_bytes = bounds->upper - bounds->lower;
      }
    }
  }
  queue_->wakeup = std::move(wakeup);
}

NativeControl::~NativeControl() {
  // 关闭后的端点可独立存活；携带所有权的动作仍在所属线程释放。
  std::deque<absl::AnyInvocable<void()>> retired;
  {
    const std::scoped_lock lock(queue_->mutex);
    queue_->closed = true;
    retired.swap(queue_->actions);
    queue_->requests.external.fetch_and(static_cast<std::uint8_t>(~kQueuedAction),
                                        std::memory_order_relaxed);
  }
  // 外部端点可以继续持有已关闭的队列，但不应延长执行栈缓存的寿命。
  queue_->control.stack_pool.ReleaseSegments();
}

NativeSafepointEndpoint NativeControl::endpoint() const {
  return NativeSafepointEndpoint(queue_);
}

void NativeControl::SetDebugger(NativeDebugger* debugger) noexcept {
  debugger_ = debugger;
  if (debugger != nullptr) {
    queue_->requests.SetOwnerBits(kDebuggerAttached);
  } else {
    queue_->requests.ClearOwnerBits(kDebuggerAttached);
  }
}

void NativeControl::RequestStop() const noexcept {
  endpoint().RequestStop();
}

void NativeControl::EnterInitialization() noexcept {
  ++queue_->control.initializations;
}

void NativeControl::ExitInitialization() noexcept {
  --queue_->control.initializations;
}

bool NativeControl::CanPublish() const noexcept {
  return !IsStopRequested() && !HasHostBorrow() && !IsInitializing() &&
         queue_->control.reactive_scopes == 0;
}

bool NativeControl::IsInitializing() const noexcept {
  return queue_->control.initializations != 0;
}

void NativeControl::CancelSafepoint() noexcept {
  publications_[pending_slot_] = {};
  queue_->requests.ClearOwnerBits(kPendingPublication);
}

ExecutionStatus NativeControl::ProcessSafepoint(NativeExecution* execution) {
  if (!CanProcessSafepoint()) {
    return Poll();
  }
  processing_ = true;
  auto& queue = *queue_;
  const auto publish = [&] {
    if (auto& action = publications_[pending_slot_]; action && CanPublish()) {
      pending_slot_ ^= 1U;
      ++queue.control.observation_epoch;
      queue.requests.ClearOwnerBits(kPendingPublication);
      action();
      action = {};
    }
  };
  const auto finish = [&] {
    processing_ = false;
    auto* debugger = debugger_;
    if (debugger != nullptr && execution != nullptr && execution->current_frame() != nullptr &&
        !debugging_ && !IsStopRequested()) {
      debugging_ = true;
      ++queue.control.observation_epoch;
      const NativeDebugContext context(*execution);
      debugger->AtSafepoint(context);
      debugging_ = false;
    }
    return Poll();
  };
  if ((queue.requests.external.load(std::memory_order_acquire) & kQueuedAction) != 0) {
    auto queued = TakeQueuedSafepoint(queue);
    if (queued) {
      ++queue.control.observation_epoch;
      queued();
    } else {
      publish();
    }
    return finish();
  }
  publish();
  return finish();
}

NativeInitializationScope::NativeInitializationScope(NativeControl& control) noexcept
    : control_(&control) {
  control_->EnterInitialization();
}

NativeInitializationScope::~NativeInitializationScope() {
  control_->ExitInitialization();
}

bool NativeControl::CanProcessSafepoint() const noexcept {
  return !IsStopRequested() && !HasHostBorrow() && !processing_;
}

bool NativeControl::HasReadySafepoint() const noexcept {
  const auto requests = queue_->requests.Load(std::memory_order_acquire);
  return (requests & kNativeStopRequested) == 0 && !HasHostBorrow() && !processing_ &&
         ((requests & kQueuedAction) != 0 ||
          ((requests & kPendingPublication) != 0 && !IsInitializing()));
}

extern "C" std::uint8_t vela_native_v3_safepoint(NativeExecution* execution) noexcept {
  return static_cast<std::uint8_t>(
      execution->isolate().native_control().ProcessSafepoint(execution));
}

}  // namespace vela::runtime
