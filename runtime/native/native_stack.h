#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <expected>

#include "base/execution_status.h"

namespace vela::runtime {

struct NativeControlState;
struct NativeStackSegment;
struct NativeHostContext;
class NativeExecution;
using NativeStackEntry = std::uint8_t (*)(void*) noexcept;
using NativeStackContinuation = std::uint8_t (*)(void*, NativeExecution*) noexcept;
using NativeHostStackContinuation = std::uint8_t (*)(void*, NativeHostContext*) noexcept;

// 为异常构造、宿主返回和展开保留栈空间；生成代码在每次原生入口检查同一边界。
inline constexpr std::size_t kNativeStackReserveBytes = std::size_t{64} * 1024;
inline constexpr std::size_t kNativeStackSegmentBytes = std::size_t{1024} * 1024;

[[nodiscard, clang::always_inline]] inline bool HasNativeStackBudget(
    std::uintptr_t limit) noexcept {
  std::byte position{};
  return limit != 0 && std::bit_cast<std::uintptr_t>(&position) > limit;
}

struct NativeStackBounds final {
  std::uintptr_t lower;
  std::uintptr_t upper;
};

[[nodiscard]] std::expected<NativeStackBounds, ExecutionStatus> CurrentNativeStackBounds() noexcept;

[[nodiscard]] bool IsOnNativeThreadStack() noexcept;

// 栈段由控制状态独占，在同一线程同步借用；空闲段按嵌套深度复用，不保留用户帧。
class NativeStackPool final {
 public:
  explicit NativeStackPool(NativeControlState& control) noexcept : control_(&control) {}
  ~NativeStackPool();
  NativeStackPool(const NativeStackPool&) = delete;
  NativeStackPool& operator=(const NativeStackPool&) = delete;
  NativeStackPool(NativeStackPool&&) = delete;
  NativeStackPool& operator=(NativeStackPool&&) = delete;

  [[nodiscard]] std::uint8_t Invoke(NativeStackEntry entry, void* argument) noexcept;
  [[nodiscard]] std::size_t segment_count() const noexcept { return segment_count_; }

 private:
  friend class NativeControl;
  void ReleaseSegments() noexcept;
  static std::uint8_t InvokeEntry(void* argument) noexcept;
  [[nodiscard]] std::uint8_t CallOnSegment(NativeStackEntry entry, void* argument) noexcept;

  NativeControlState* control_;
  NativeStackSegment* first_ = nullptr;
  NativeStackSegment* current_ = nullptr;
  std::size_t segment_count_ = 0;
};

[[nodiscard]] inline std::expected<std::uintptr_t, ExecutionStatus> NativeStackLimit(
    NativeStackBounds bounds) noexcept {
  if (bounds.upper - bounds.lower <= kNativeStackReserveBytes) {
    return std::unexpected(ExecutionStatus::StackOverflow);
  }
  return bounds.lower + kNativeStackReserveBytes;
}

[[nodiscard]] inline std::expected<std::uintptr_t, ExecutionStatus>
CurrentNativeStackLimit() noexcept {
  const auto bounds = CurrentNativeStackBounds();
  if (!bounds) {
    return std::unexpected(bounds.error());
  }
  return NativeStackLimit(*bounds);
}

extern "C" std::uint8_t vela_native_v1_grow_stack(NativeExecution* execution,
                                                  NativeStackContinuation entry,
                                                  void* argument) noexcept;
extern "C" std::uint8_t vela_native_v1_grow_host_stack(NativeHostContext* context,
                                                       NativeHostStackContinuation entry,
                                                       void* argument) noexcept;
extern "C" std::uint8_t vela_native_v1_grow_callback_stack(const NativeControlState* control,
                                                           NativeStackEntry entry,
                                                           void* argument) noexcept;

}  // namespace vela::runtime
