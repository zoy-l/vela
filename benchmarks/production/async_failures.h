#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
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

inline constexpr std::string_view kFailureMessage = "failed";

template <bool Counted>
static FailureResult<Counted> MakeFailure() {
  return std::unexpected(
      AsyncFailure<Counted>{.code = kSuccess, .message = CountedString<Counted>(kFailureMessage)});
}
template <bool Counted>
static FailureTask<Counted> FailingStage(Scheduler<Counted>* scheduler) {
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return MakeFailure<Counted>();
}
template <bool Counted>
static FailureTask<Counted> ForwardingStage(Scheduler<Counted>* scheduler) {
  co_return co_await FailingStage(scheduler);
}
template <bool Counted>
static bool IsExpectedFailure(const FailureResult<Counted>& result) {
  return !result && result.error().code == kSuccess && result.error().message == kFailureMessage;
}
template <bool Counted>
static Task<Counted> PropagateFailure(Scheduler<Counted>* scheduler) {
  const auto result = co_await ForwardingStage(scheduler);
  co_return IsExpectedFailure(result) ? kSuccess : 0;
}
template <bool Counted>
static Task<Counted> RecoverError(Scheduler<Counted>* scheduler, FailureTask<Counted>* source) {
  const auto failure = co_await source->AwaitQueued();
  const auto value = IsExpectedFailure(failure) ? kSuccess : 0;
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return value;
}

template <bool Counted>
static Task<Counted> RecoverFailure(Scheduler<Counted>* scheduler) {
  auto ready = Ready(scheduler, MakeFailure<Counted>());
  auto recovered = RecoverError(scheduler, &ready);
  co_return co_await recovered.AwaitQueued();
}

template <bool Counted>
static FailureTask<Counted> FinalizeError(Scheduler<Counted>* scheduler,
                                          FailureTask<Counted>* source,
                                          bool* finalized) {
  auto failure = co_await source->AwaitQueued();
  *finalized = true;
  // whenComplete 转发原错误，随后才恢复调用方的 await。
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return failure;
}

template <bool Counted>
static Task<Counted> FinalizeFailure(Scheduler<Counted>* scheduler) {
  bool finalized = false;
  auto ready = Ready(scheduler, MakeFailure<Counted>());
  const auto result = co_await FinalizeError(scheduler, &ready, &finalized);
  co_return finalized&& IsExpectedFailure(result) ? kSuccess : 0;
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
      Ready(scheduler, FailureResult<Counted>(kEarly)),
      Ready(scheduler, MakeFailure<Counted>()),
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
