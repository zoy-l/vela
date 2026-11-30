#include "runtime/native/native_stack.h"

#include <sys/mman.h>
#include <unistd.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>

#include "base/execution_status.h"
#include "runtime/native/native_stack_internal.h"

namespace vela::runtime {

struct NativeStackSegment final {
  NativeStackSegment* next = nullptr;
  void* mapping = nullptr;
  std::size_t mapping_bytes = 0;
  NativeStackBounds bounds{};
};

namespace {

constinit thread_local const NativeStackBounds* active_bounds = nullptr;

}  // namespace

const NativeStackBounds* ActiveNativeStackBounds() noexcept {
  return active_bounds;
}

bool IsOnNativeThreadStack() noexcept {
  return active_bounds == nullptr;
}

void NativeStackPool::ReleaseSegments() noexcept {
  auto* segment = first_;
  while (segment != nullptr) {
    auto* next = segment->next;
    munmap(segment->mapping, segment->mapping_bytes);
    delete segment;
    segment = next;
  }
  first_ = nullptr;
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
    const auto mapping_bytes = kNativeStackSegmentBytes + 2 * guard_bytes;
    auto* mapping = mmap(nullptr, mapping_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    auto* stack = static_cast<std::byte*>(mapping) + guard_bytes;
    if (mprotect(stack, kNativeStackSegmentBytes, PROT_READ | PROT_WRITE) != 0) {
      munmap(mapping, mapping_bytes);
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    auto* segment = new (std::nothrow) NativeStackSegment;
    if (segment == nullptr) {
      munmap(mapping, mapping_bytes);
      return static_cast<std::uint8_t>(ExecutionStatus::OutOfMemory);
    }
    segment->mapping = mapping;
    segment->mapping_bytes = mapping_bytes;
    const auto lower = std::bit_cast<std::uintptr_t>(stack);
    segment->bounds = {.lower = lower, .upper = lower + kNativeStackSegmentBytes};
    slot = segment;
    ++segment_count_;
  }
  auto* segment = slot;
  auto* previous = current_;
  const auto* previous_bounds = active_bounds;
  current_ = segment;
  active_bounds = &segment->bounds;
  const auto status =
      vela_native_call_on_stack(entry, argument, std::bit_cast<void*>(segment->bounds.upper));
  active_bounds = previous_bounds;
  current_ = previous;
  return status;
}

}  // namespace vela::runtime
