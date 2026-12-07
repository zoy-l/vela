#include "runtime/native/native_stack.h"

#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>

#include "base/execution_status.h"
#include "runtime/native/native_stack_internal.h"

namespace vela::runtime {

struct NativeStackSegment final {
  struct Unmap final {
    std::size_t bytes;

    void operator()(void* address) const noexcept { munmap(address, bytes); }
  };

  NativeStackSegment* next = nullptr;
  std::unique_ptr<void, Unmap> mapping;
  NativeStackBounds bounds;
};

namespace {

const NativeStackBounds*& ActiveBoundsSlot() noexcept {
  constinit thread_local const NativeStackBounds* active_bounds = nullptr;
  return active_bounds;
}

}  // namespace

const NativeStackBounds* ActiveNativeStackBounds() noexcept {
  return ActiveBoundsSlot();
}

bool IsOnNativeThreadStack() noexcept {
  return ActiveNativeStackBounds() == nullptr;
}

void NativeStackPool::ReleaseSegments() noexcept {
  auto* segment = std::exchange(first_, nullptr);
  while (segment != nullptr) {
    const std::unique_ptr<NativeStackSegment> owned(segment);
    segment = owned->next;
  }
  current_ = nullptr;
  segment_count_ = 0;
}

std::uint8_t NativeStackPool::CallOnSegment(NativeStackEntry entry, void* argument) noexcept {
  auto*& slot = current_ == nullptr ? first_ : current_->next;
  if (slot == nullptr) {
    const auto page_size = sysconf(_SC_PAGESIZE);
    if (page_size <= 0) {
      return static_cast<std::uint8_t>(ExecutionStatus::NativeFailure);
    }
    const auto guard_bytes = static_cast<std::size_t>(page_size);
    const auto mapping_bytes = kNativeStackSegmentBytes + (2 * guard_bytes);
    auto* mapping = mmap(nullptr, mapping_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    std::unique_ptr<void, NativeStackSegment::Unmap> owned(mapping, {.bytes = mapping_bytes});
    const auto lower = std::bit_cast<std::uintptr_t>(mapping) + guard_bytes;
    if (mprotect(std::bit_cast<void*>(lower), kNativeStackSegmentBytes, PROT_READ | PROT_WRITE) != 0) {
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    std::unique_ptr<NativeStackSegment> segment(new (std::nothrow) NativeStackSegment{
        .mapping = std::move(owned),
        .bounds = {.lower = lower, .upper = lower + kNativeStackSegmentBytes},
    });
    if (segment == nullptr) {
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    slot = segment.release();
    ++segment_count_;
  }
  auto* segment = slot;
  auto*& active_bounds = ActiveBoundsSlot();
  auto* previous = std::exchange(current_, segment);
  const auto* previous_bounds = std::exchange(active_bounds, &segment->bounds);
  const auto status =
      vela_native_call_on_stack(entry, argument, std::bit_cast<void*>(segment->bounds.upper));
  active_bounds = previous_bounds;
  current_ = previous;
  return status;
}

}  // namespace vela::runtime
