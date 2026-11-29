#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <vector>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/async_runtime.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/deadline_probe.h"

namespace vela::benchmarks::production {

template <bool Counted>
struct AsyncFailure final {
  std::int64_t code = kSuccess;
  std::basic_string<char, std::char_traits<char>, Allocator<char, Counted>> message;
};
template <bool Counted>
using FailureResult = std::expected<std::int64_t, AsyncFailure<Counted>>;
template <bool Counted>
using FailureTask = Task<Counted, FailureResult<Counted>>;

template <bool Counted>
static FailureTask<Counted> ReadyFailure([[maybe_unused]] Scheduler<Counted>* scheduler) {
  co_return std::unexpected(AsyncFailure<Counted>{.message = "failed"});
}
template <bool Counted>
static FailureTask<Counted> FailingStage(Scheduler<Counted>* scheduler) {
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return std::unexpected(AsyncFailure<Counted>{.message = "failed"});
}
template <bool Counted>
static FailureTask<Counted> ForwardingStage(Scheduler<Counted>* scheduler) {
  co_return co_await FailingStage(scheduler);
}
template <bool Counted>
static bool IsExpectedFailure(const FailureResult<Counted>& result) {
  return !result && result.error().code == kSuccess && result.error().message == "failed";
}
template <bool Counted>
static Task<Counted> FailureFlow(Scheduler<Counted>* scheduler, Kind kind) {
  if (kind == Kind::AsyncFailure) {
    const auto result = co_await ForwardingStage(scheduler);
    co_return IsExpectedFailure(result) ? kSuccess : 0;
  }
  const auto result = co_await ReadyFailure(scheduler);
  // 已完成 Future 的 catch/finalizer 在下一次队列调度执行。
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  if (kind == Kind::AsyncFinally) {
    const bool finalized = true;
    co_return finalized&& IsExpectedFailure(result) ? kSuccess : 0;
  }
  co_return IsExpectedFailure(result) ? kSuccess : 0;
}
template <bool Counted>
static FailureTask<Counted> SuccessResult([[maybe_unused]] Scheduler<Counted>* scheduler,
                                          std::int64_t value) {
  co_return value;
}
template <bool Counted>
static FailureTask<Counted> LateCleanup([[maybe_unused]] Scheduler<Counted>* scheduler,
                                        Event<Counted>* event,
                                        std::int64_t* sum) {
  co_await *event;
  constexpr std::int64_t kLate = 22;
  *sum += kLate;
  co_return kLate;
}
template <bool Counted>
static Task<Counted> WaitFailureCleanup(Scheduler<Counted>* scheduler) {
  Event<Counted> event;
  std::int64_t sum = 0;
  constexpr std::int64_t kEarly = 20;
  std::array tasks{
      SuccessResult(scheduler, kEarly),
      ReadyFailure(scheduler),
      LateCleanup(scheduler, &event, &sum),
  };
  const auto first = co_await tasks[0];
  const auto error = co_await tasks[1];
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  if (!first || !IsExpectedFailure(error)) {
    co_return 0;
  }
  sum += *first;
  event.Signal(scheduler);
  const auto last = co_await tasks[2];
  co_return last ? sum : 0;
}
template <bool Counted>
static Task<Counted> CancelToken([[maybe_unused]] Scheduler<Counted>* scheduler) {
  const auto cancelled =
      std::allocate_shared<std::atomic_bool>(Allocator<std::atomic_bool, Counted>{}, false);
  if (cancelled->load()) {
    co_return 0;
  }
  cancelled->store(true);
  cancelled->store(true);
  co_return cancelled->load() ? kSuccess : 0;
}
template <bool Counted>
static Task<Counted> CancellableTimer(Scheduler<Counted>* scheduler,
                                      std::shared_ptr<std::atomic_bool> cancellation,
                                      std::int64_t* total) {
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = {},
      .cancellation = cancellation,
  };
  *total = 0;
  co_return 0;
}
template <bool Counted>
static Task<Counted> CancelTimers(Scheduler<Counted>* scheduler, std::int64_t count) {
  std::int64_t total = kSuccess;
  std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>> tasks;
  tasks.reserve(static_cast<std::size_t>(count));
  for (std::int64_t index = 0; index < count; ++index) {
    auto cancellation =
        std::allocate_shared<std::atomic_bool>(Allocator<std::atomic_bool, Counted>{}, false);
    tasks.push_back(CancellableTimer(scheduler, cancellation, &total));
    cancellation->store(true);
  }
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = {},
      .cancellation = {},
  };
  co_return total;
}
template <bool Counted>
static Task<Counted> PendingValue([[maybe_unused]] Scheduler<Counted>* scheduler,
                                  Event<Counted>* event) {
  co_await *event;
  co_return 0;
}
template <bool Counted>
static Task<Counted> TimeoutReplacement(Scheduler<Counted>* scheduler) {
  Event<Counted> event;
  const auto pending = PendingValue(scheduler, &event);
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = {},
      .cancellation = {},
  };
  co_return pending.IsDone() ? 0 : kSuccess;
}
template <bool Counted>
static Task<Counted> DeadlineTimer(Scheduler<Counted>* scheduler,
                                   DeadlineProbe* probe,
                                   std::int64_t* total) {
  const auto target = DeadlineProbe::Target(1);
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = std::chrono::milliseconds(1),
      .cancellation = {},
  };
  probe->Arrived(target);
  ++*total;
  co_return 0;
}
template <bool Counted>
static Task<Counted> DeadlineTimers(Scheduler<Counted>* scheduler,
                                    DeadlineProbe* probe,
                                    std::int64_t count) {
  std::int64_t total = 0;
  std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>> tasks;
  tasks.reserve(static_cast<std::size_t>(count));
  for (std::int64_t index = 0; index < count; ++index) {
    tasks.push_back(DeadlineTimer(scheduler, probe, &total));
  }
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = std::chrono::milliseconds(1),
      .cancellation = {},
  };
  co_return total;
}
}
