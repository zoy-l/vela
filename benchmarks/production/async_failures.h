#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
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
struct WaitCleanupState final {
  // 两个就绪输入按 FIFO 到达，失败后才完成第三个输入。
  void Receive(Scheduler<Counted>* scheduler, FailureResult<Counted> input) {
    if (!input) {
      sum += *result;
      result = std::move(input);
      settled.Signal(scheduler);
    } else if (result) {
      result = std::move(input);
    } else {
      sum += *input;
    }
  }

  FailureResult<Counted> result;
  Event<Counted> settled;
  std::int64_t sum = 0;
};

template <bool Counted>
static Task<Counted> ObserveReadyInput(Scheduler<Counted>* scheduler,
                                       WaitCleanupState<Counted>* state,
                                       FailureResult<Counted> input) {
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  state->Receive(scheduler, std::move(input));
  co_return 0;
}

template <bool Counted>
static Task<Counted> ObserveLateInput(Scheduler<Counted>* scheduler,
                                      WaitCleanupState<Counted>* state,
                                      Event<Counted>* completed,
                                      const std::int64_t* value) {
  co_await *completed;
  state->Receive(scheduler, *value);
  co_return 0;
}

template <bool Counted>
static Task<Counted> WaitFailureCleanup(Scheduler<Counted>* scheduler) {
  constexpr std::int64_t kEarly = 20;
  constexpr std::int64_t kLate = 22;
  WaitCleanupState<Counted> state;
  Event<Counted> completed;
  std::int64_t later = 0;
  const auto early = ObserveReadyInput(scheduler, &state, FailureResult<Counted>(kEarly));
  const auto failure = ObserveReadyInput(scheduler, &state, MakeFailure<Counted>());
  const auto late = ObserveLateInput(scheduler, &state, &completed, &later);
  co_await state.settled;
  if (!IsExpectedFailure(state.result)) {
    co_return 0;
  }
  later = kLate;
  completed.Signal(scheduler);
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return state.sum;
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
