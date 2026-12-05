#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <expected>
#include <limits>
#include <memory>
#include <mutex>
#include <semaphore>
#include <utility>

#include <bit>

#include <absl/functional/any_invocable.h>

#include "base/execution_status.h"
#include "runtime/native/native_stack.h"

namespace vela::runtime {

class NativeExecution;
class NativeDebugger;
enum class NativeSafepointError : std::uint8_t { AlreadyPending, Stopped };

inline constexpr std::uint8_t kNativeStopRequested = 1U << 0U;

// 外部线程只发布 external；本地发布与调试器标志由 Isolate 线程独占。
// Load 也只在所属线程调用，跨线程动作仍通过原子字和队列锁同步。
struct NativeSafepointRequests final {
  std::atomic<std::uint8_t> external{0};
  // 独立原子读取防止跨轮合并丢失轮询事实；单线程写入只需 load/store，不需要 RMW。
  std::atomic<std::uint8_t> owner{0};

  void SetOwnerBits(std::uint8_t bits) noexcept {
    owner.store(static_cast<std::uint8_t>(owner.load(std::memory_order_relaxed) | bits),
                std::memory_order_relaxed);
  }
  void ClearOwnerBits(std::uint8_t bits) noexcept {
    const auto mask = ~static_cast<std::uint32_t>(bits);
    owner.store(static_cast<std::uint8_t>(owner.load(std::memory_order_relaxed) & mask),
                std::memory_order_relaxed);
  }

  [[nodiscard]] std::uint8_t Load(
      std::memory_order order = std::memory_order_seq_cst) const noexcept {
    return static_cast<std::uint8_t>(external.load(order) | owner.load(std::memory_order_relaxed));
  }
};

// 请求地址随队列固定；借用深度只由 Isolate 线程读写，生成代码与运行时共用这一状态。
struct NativeControlState final {
  static constexpr auto kUnknownStackLimit = std::numeric_limits<std::uintptr_t>::max();

  const NativeSafepointRequests* requests = nullptr;
  std::uint64_t host_borrows = 0;
  NativeExecution* host_execution = nullptr;
  std::uint64_t initializations = 0;
  std::uint64_t reactive_scopes = 0;
  std::uint64_t observation_epoch = 0;
  std::uintptr_t callback_stack_limit = kUnknownStackLimit;
  std::uintptr_t cached_stack_bytes = 0;
  mutable NativeStackPool stack_pool{*this};
};

inline constexpr std::size_t kNativeControlCacheLineBytes = 64;

// 请求字和热控制字段共处同一缓存行，避免依赖宿主栈帧的物理布局。
struct alignas(kNativeControlCacheLineBytes) NativeSafepointQueue final {
  NativeSafepointRequests requests;
  NativeControlState control;
  std::mutex mutex;
  std::deque<absl::AnyInvocable<void()>> actions;
  bool closed = false;
  std::weak_ptr<std::counting_semaphore<>> wakeup;
};

[[nodiscard]] inline std::uintptr_t CachedNativeStackLimit(
    const NativeControlState& control) noexcept {
  const auto limit = control.callback_stack_limit;
  // 普通线程栈覆盖 Isolate 的寿命；独立段只在借用期间发布到当前缓存。
  std::byte stack_slot{};
  const auto position = std::bit_cast<std::uintptr_t>(&stack_slot);
  const auto lower = limit - kNativeStackReserveBytes;
  if (position - lower >= control.cached_stack_bytes) [[unlikely]] {
    return NativeControlState::kUnknownStackLimit;
  }
  return limit;
}

[[nodiscard]] inline std::expected<std::uintptr_t, ExecutionStatus> CurrentNativeStackLimit(
    const NativeControlState& control) noexcept {
  const auto limit = CachedNativeStackLimit(control);
  if (limit != NativeControlState::kUnknownStackLimit) [[likely]] {
    return limit;
  }
  return CurrentNativeStackLimit();
}

// 跨线程只拥有队列控制状态；关闭后投递不会访问已退休的 Isolate。
class NativeSafepointEndpoint final {
 public:
  void RequestStop() const noexcept;
  [[nodiscard]] std::expected<void, NativeSafepointError> Post(
      absl::AnyInvocable<void()> action) const;

 private:
  friend class NativeControl;
  explicit NativeSafepointEndpoint(std::shared_ptr<NativeSafepointQueue> queue);
  std::shared_ptr<NativeSafepointQueue> queue_;
};

// 停止请求可来自任意线程；宿主借用计数及安全点检查只在 Isolate 所属线程操作。
// 重入脚本仍处于外层宿主借用内，必须等最外层 binding 正常返回后才能停止旧运行。
class NativeControl final {
 public:
  explicit NativeControl(std::weak_ptr<std::counting_semaphore<>> wakeup = {});
  ~NativeControl();
  NativeControl(const NativeControl&) = delete;
  NativeControl& operator=(const NativeControl&) = delete;
  NativeControl(NativeControl&&) = delete;
  NativeControl& operator=(NativeControl&&) = delete;
  [[nodiscard]] NativeSafepointEndpoint endpoint() const;
  [[nodiscard]] NativeControlState& state() noexcept { return queue_->control; }
  void SetDebugger(NativeDebugger* debugger) noexcept;
  void RequestStop() const noexcept;
  void EnterInitialization() noexcept;
  void ExitInitialization() noexcept;
  [[nodiscard]] ExecutionStatus Poll() const noexcept {
    return IsStopRequested() && !HasHostBorrow() ? ExecutionStatus::ExecutionStopped
                                                 : ExecutionStatus::Returned;
  }
  [[nodiscard]] bool HasHostBorrow() const noexcept { return queue_->control.host_borrows != 0; }
  [[nodiscard]] bool IsStopRequested() const noexcept {
    return (queue_->requests.external.load(std::memory_order_acquire) & kNativeStopRequested) != 0;
  }
  [[nodiscard]] bool HasReadySafepoint() const noexcept;
  [[nodiscard]] bool CanPublish() const noexcept;
  [[nodiscard]] bool IsInitializing() const noexcept;
  [[nodiscard]] bool IsProcessingSafepoint() const noexcept { return processing_; }
  // 所属线程提交的一次性动作；宿主重入与初始化结束后在精确保根的安全点执行。
  [[nodiscard]] std::expected<void, NativeSafepointError> ScheduleSafepoint(
      absl::AnyInvocable<void()> action) {
    if (IsStopRequested()) {
      return std::unexpected(NativeSafepointError::Stopped);
    }
    auto& pending = publications_[pending_slot_];
    if (pending) {
      return std::unexpected(NativeSafepointError::AlreadyPending);
    }
    pending = std::move(action);
    queue_->requests.SetOwnerBits(kPendingPublication);
    return {};
  }
  void CancelSafepoint() noexcept;
  [[nodiscard]] ExecutionStatus ProcessSafepoint(NativeExecution* execution = nullptr);

 private:
  static constexpr std::uint8_t kPendingPublication = 1U << 2U;
  [[nodiscard]] bool CanProcessSafepoint() const noexcept;
  std::shared_ptr<NativeSafepointQueue> queue_;
  // 正在执行的动作保留在原槽；重入提交只能填入另一槽，下一次安全点才会取走。
  std::array<absl::AnyInvocable<void()>, 2> publications_;
  std::uint8_t pending_slot_ = 0;
  bool processing_ = false;
  NativeDebugger* debugger_ = nullptr;
  bool debugging_ = false;
};

// 初始化可以调用脚本或宿主；该作用域覆盖成功、异常及停止返回，禁止跨版本提交半成品。
class NativeInitializationScope final {
 public:
  explicit NativeInitializationScope(NativeControl& control) noexcept;
  ~NativeInitializationScope();
  NativeInitializationScope(const NativeInitializationScope&) = delete;
  NativeInitializationScope& operator=(const NativeInitializationScope&) = delete;
  NativeInitializationScope(NativeInitializationScope&&) = delete;
  NativeInitializationScope& operator=(NativeInitializationScope&&) = delete;

 private:
  NativeControl* control_;
};

extern "C" std::uint8_t vela_native_v3_safepoint(NativeExecution* execution) noexcept;

}  // namespace vela::runtime
