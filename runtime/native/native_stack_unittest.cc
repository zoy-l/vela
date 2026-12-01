#include "runtime/native/native_stack.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <thread>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"

namespace vela::runtime {
namespace {

struct SegmentProbe final {
  NativeControl* control = nullptr;
  std::span<NativeStackBounds, 2> bounds;
  std::thread::id thread;
  std::size_t depth = 0;
};

std::uint8_t ProbeSegment(void* argument) noexcept {
  auto& probe = *static_cast<SegmentProbe*>(argument);
  const auto bounds = CurrentNativeStackBounds();
  EXPECT_TRUE(bounds);
  if (!bounds) {
    return static_cast<std::uint8_t>(bounds.error());
  }
  probe.bounds[probe.depth] = *bounds;
  const auto address = std::bit_cast<std::uintptr_t>(&probe);
  // 参数包仍在旧段；当前局部变量位于新段，两个地址都保持有效。
  const auto local = std::bit_cast<std::uintptr_t>(&bounds);
  EXPECT_GE(local, bounds->lower);
  EXPECT_LT(local, bounds->upper);
  EXPECT_TRUE(address < bounds->lower || address >= bounds->upper);
  EXPECT_EQ(std::this_thread::get_id(), probe.thread);
  const auto limit = bounds->lower + kNativeStackReserveBytes;
  auto& control = probe.control->state();
  EXPECT_EQ(CachedNativeStackLimit(control), limit);
  NativeControl nested;
  EXPECT_EQ(CurrentNativeStackLimit(nested.state()), limit);
  if (probe.depth == 0) {
    SegmentProbe child{
        .control = probe.control,
        .bounds = probe.bounds,
        .thread = probe.thread,
        .depth = 1,
    };
    EXPECT_EQ(control.stack_pool.Invoke(&ProbeSegment, &child),
              static_cast<std::uint8_t>(ExecutionStatus::Returned));
    EXPECT_EQ(CachedNativeStackLimit(control), limit);
  }
  return static_cast<std::uint8_t>(ExecutionStatus::Returned);
}

TEST(NativeStackTest, NestedSegmentsPreserveOldFramesAndReuseTheirCapacityOnTheSameThread) {
  NativeControl control;
  const auto limit = CurrentNativeStackLimit(control.state());
  ASSERT_TRUE(limit);
  std::array<NativeStackBounds, 2> bounds{};
  SegmentProbe probe{.control = &control, .bounds = bounds, .thread = std::this_thread::get_id()};
  EXPECT_EQ(control.state().stack_pool.segment_count(), 0U);
  ASSERT_EQ(control.state().stack_pool.Invoke(&ProbeSegment, &probe),
            static_cast<std::uint8_t>(ExecutionStatus::Returned));
  EXPECT_EQ(control.state().stack_pool.segment_count(), 2U);
  EXPECT_NE(bounds[0].lower, bounds[1].lower);
  const auto first = bounds;
  ASSERT_EQ(control.state().stack_pool.Invoke(&ProbeSegment, &probe),
            static_cast<std::uint8_t>(ExecutionStatus::Returned));
  EXPECT_EQ(control.state().stack_pool.segment_count(), 2U);
  EXPECT_EQ(bounds[0].lower, first[0].lower);
  EXPECT_EQ(bounds[1].lower, first[1].lower);
  EXPECT_EQ(CurrentNativeStackLimit(control.state()), limit);
}

std::uint8_t StopOnSegment(void* argument) noexcept {
  auto& control = *static_cast<NativeControl*>(argument);
  control.RequestStop();
  return static_cast<std::uint8_t>(ExecutionStatus::ExecutionStopped);
}

TEST(NativeStackTest, FailureRestoresBudgetsWithoutClearingTheStopRequest) {
  NativeControl control;
  const auto limit = CurrentNativeStackLimit(control.state());
  ASSERT_TRUE(limit);
  EXPECT_EQ(control.state().stack_pool.Invoke(&StopOnSegment, &control),
            static_cast<std::uint8_t>(ExecutionStatus::ExecutionStopped));
  EXPECT_EQ(CurrentNativeStackLimit(control.state()), limit);
  EXPECT_TRUE(control.IsStopRequested());
  EXPECT_FALSE(control.HasHostBorrow());
}

TEST(NativeStackTest, HostGrowthKeepsTheParentBudgetAndReturnsTheObservedTrace) {
  constexpr std::uint64_t kParentDepth = 7;
  constexpr std::uint64_t kFirstPosition = 42;
  constexpr std::uint64_t kSecondPosition = 84;
  NativeControl control;
  const auto limit = CurrentNativeStackLimit(control.state());
  ASSERT_TRUE(limit);
  NativeHostContext parent{
      .control = &control.state(),
      .depth = kParentDepth,
      .stack_limit = *limit,
  };
  const auto entry = +[](void* argument, NativeHostContext* context) noexcept -> std::uint8_t {
    const auto& parent = *static_cast<NativeHostContext*>(argument);
    auto& active = *context;
    EXPECT_NE(&active, &parent);
    EXPECT_NE(active.stack_limit, parent.stack_limit);
    EXPECT_EQ(active.stack_limit, CachedNativeStackLimit(*active.control));
    EXPECT_EQ(active.depth, parent.depth);
    active.trace_count = 2;
    active.trace[0] = kFirstPosition;
    active.trace[1] = kSecondPosition;
    return kNativeHostObserve;
  };
  EXPECT_EQ(vela_native_v1_grow_host_stack(&parent, entry, &parent), kNativeHostObserve);
  EXPECT_EQ(parent.stack_limit, *limit);
  EXPECT_EQ(parent.trace_count, 2U);
  EXPECT_EQ(parent.trace[0], kFirstPosition);
  EXPECT_EQ(parent.trace[1], kSecondPosition);
  EXPECT_EQ(CurrentNativeStackLimit(control.state()), limit);
}

TEST(NativeStackTest, ClosingControlReleasesSegmentsEvenWhenAnExternalEndpointSurvives) {
  std::optional<NativeSafepointEndpoint> endpoint;
  const NativeControlState* retained = nullptr;
  {
    NativeControl control;
    endpoint.emplace(control.endpoint());
    retained = &control.state();
    const auto entry = +[](void*) noexcept -> std::uint8_t {
      return static_cast<std::uint8_t>(ExecutionStatus::Returned);
    };
    ASSERT_EQ(control.state().stack_pool.Invoke(entry, nullptr),
              static_cast<std::uint8_t>(ExecutionStatus::Returned));
    EXPECT_EQ(control.state().stack_pool.segment_count(), 1U);
  }
  // endpoint 保活的是关闭后的控制状态，栈段已随执行所有者释放。
  ASSERT_NE(retained, nullptr);
  EXPECT_EQ(retained->stack_pool.segment_count(), 0U);
  endpoint->RequestStop();
}

}  // namespace
}  // namespace vela::runtime
