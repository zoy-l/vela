#include "runtime/native/native_stack.h"

#include <windows.h>  // IWYU pragma: keep

#include <fibersapi.h>
#include <minwindef.h>
#include <winbase.h>
#include <winnt.h>

#include <cstdint>
#include <memory>
#include <new>
#include <utility>

#include "base/execution_status.h"

namespace vela::runtime {

struct NativeStackSegment final {
  NativeStackSegment* next = nullptr;
  void* fiber = nullptr;
  void* caller = nullptr;
  NativeStackEntry entry = nullptr;
  void* argument = nullptr;
  std::uint8_t status = 0;
};

namespace {

void WINAPI RunSegment(void* argument) {
  auto& segment = *static_cast<NativeStackSegment*>(argument);
  for (;;) {
    segment.status = segment.entry(segment.argument);
    SwitchToFiber(segment.caller);
  }
}

}  // namespace

void NativeStackPool::ReleaseSegments() noexcept {
  auto* segment = std::exchange(first_, nullptr);
  while (segment != nullptr) {
    const std::unique_ptr<NativeStackSegment> owned(segment);
    segment = owned->next;
    DeleteFiber(owned->fiber);
  }
  current_ = nullptr;
  segment_count_ = 0;
}

std::uint8_t NativeStackPool::CallOnSegment(NativeStackEntry entry, void* argument) noexcept {
  auto*& slot = current_ == nullptr ? first_ : current_->next;
  if (slot == nullptr) {
    std::unique_ptr<NativeStackSegment> segment(new (std::nothrow) NativeStackSegment);
    if (segment == nullptr) {
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    segment->fiber = CreateFiberEx(kNativeStackReserveBytes, kNativeStackSegmentBytes,
                                   FIBER_FLAG_FLOAT_SWITCH, &RunSegment, segment.get());
    if (segment->fiber == nullptr) {
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    slot = segment.release();
    ++segment_count_;
  }
  // 不把嵌入方线程永久改成 Fiber；已经处在宿主 Fiber 中时沿用其身份。
  const bool converted = IsThreadAFiber() == 0;
  void* caller =
      converted ? ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH) : GetCurrentFiber();
  if (caller == nullptr) {
    return static_cast<std::uint8_t>(ExecutionStatus::NativeFailure);
  }
  auto* segment = slot;
  auto* previous = current_;
  segment->caller = caller;
  segment->entry = entry;
  segment->argument = argument;
  current_ = segment;
  SwitchToFiber(segment->fiber);
  current_ = previous;
  const auto status = segment->status;
  segment->caller = nullptr;
  segment->entry = nullptr;
  segment->argument = nullptr;
  if (converted) {
    ConvertFiberToThread();
  }
  return status;
}

}  // namespace vela::runtime
