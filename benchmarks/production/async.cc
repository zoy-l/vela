#include "benchmarks/production/async.h"
#include "benchmarks/production/async_failures.h"
#include "benchmarks/production/async_runtime.h"
#include "benchmarks/production/deadline_probe.h"

#include <cstddef>
#include <cstdint>
#include <numeric>
#include <vector>

#include <benchmark/benchmark.h>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"

namespace vela::benchmarks::production {

template <bool Counted>
static Task<Counted> Completed(Scheduler<Counted>* scheduler) {
  auto ready = Ready(scheduler, kSuccess);
  co_return co_await ready.AwaitQueued();
}

template <bool Counted>
static Task<Counted> Microtask(Scheduler<Counted>* scheduler) {
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  // 回调产生的完成值经一次转交后，再恢复等待者。
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return kSuccess;
}

template <bool Counted>
static Task<Counted> Suspended(Scheduler<Counted>* scheduler) {
  auto pending = Microtask(scheduler);
  co_return co_await pending.AwaitQueued();
}

template <bool Counted>
using ThenValues = std::vector<std::int64_t, Allocator<std::int64_t, Counted>>;

template <bool Counted>
static Task<Counted> Then(Scheduler<Counted>* scheduler,
                          Task<Counted>* previous,
                          ThenValues<Counted>* values) {
  const auto value = co_await previous->AwaitQueued();
  values->push_back(value);
  const auto next = value + 1;
  // then 的回调计算和返回值转发分别入队。
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return next;
}

template <bool Counted>
static Task<Counted> ThenChain(Scheduler<Counted>* scheduler,
                               std::size_t count,
                               ThenValues<Counted>* values) {
  values->clear();
  std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>> tasks;
  tasks.reserve(count + 1);
  tasks.push_back(Ready(scheduler, std::int64_t{0}));
  for (std::size_t index = 0; index < count; ++index) {
    tasks.push_back(Then(scheduler, &tasks.back(), values));
  }
  co_return co_await tasks.back().AwaitQueued();
}

template <bool Counted>
static Task<Counted> WaitEvent([[maybe_unused]] Scheduler<Counted>* scheduler,
                               Event<Counted>* event) {
  const std::vector<std::int64_t, Allocator<std::int64_t, Counted>> live{40, 2};
  co_await *event;
  co_return live[0] + live[1];
}

template <bool Counted>
static Task<Counted> SignalEvent(Scheduler<Counted>* scheduler, Event<Counted>* event) {
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = {},
      .cancellation = {},
  };
  event->Signal(scheduler);
  co_return 0;
}

template <bool Counted>
static Task<Counted> TimerTask(Scheduler<Counted>* scheduler, std::int64_t* total) {
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = {},
      .cancellation = {},
  };
  ++*total;
  co_return 0;
}

template <bool Counted>
static Task<Counted> TimerBarrier(Scheduler<Counted>* scheduler, const std::int64_t* total) {
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = {},
      .cancellation = {},
  };
  co_return *total;
}

template <bool Counted>
static Task<Counted> PendingValue([[maybe_unused]] Scheduler<Counted>* scheduler,
                                  Event<Counted>* event) {
  co_await *event;
  co_return 0;
}

template <bool Counted>
static Task<Counted> TimeoutResult(Scheduler<Counted>* scheduler, const Task<Counted>* source) {
  co_await typename Scheduler<Counted>::Delay{
      .scheduler = scheduler,
      .duration = {},
      .cancellation = {},
  };
  const auto value = source->IsDone() ? source->value() : kSuccess;
  // 回调的返回值经队列交付，再恢复等待 timeout 的协程。
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return value;
}

template <bool Counted>
static Task<Counted> TimeoutReplacement(Scheduler<Counted>* scheduler) {
  Event<Counted> event;
  const auto source = PendingValue(scheduler, &event);
  auto result = TimeoutResult(scheduler, &source);
  co_return co_await result.AwaitQueued();
}

template <bool Counted>
static Task<Counted> Gather([[maybe_unused]] Scheduler<Counted>* scheduler,
                            std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>>* tasks) {
  std::vector<std::int64_t, Allocator<std::int64_t, Counted>> values;
  values.reserve(tasks->size());
  for (auto& task : *tasks) {
    values.push_back(co_await task);
  }
  std::int64_t total = 0;
  for (const auto value : values) {
    total += value;
  }
  co_return total;
}

template <bool Counted>
class AsyncReference final {
 public:
  explicit AsyncReference(const Case& problem) : problem_(problem) {
    if (problem_.kind == Kind::AsyncChain) {
      callback_values_.reserve(static_cast<std::size_t>(problem_.size));
    }
  }

  std::int64_t Run() {
    auto& scheduler = scheduler_;
    const auto count = static_cast<std::size_t>(problem_.size);
    const auto kind = problem_.kind;
    switch (kind) {
      case Kind::AsyncCancelToken:
        return Single(CancelToken(&scheduler));
      case Kind::AsyncTimerCancel:
        return Single(CancelTimers(&scheduler, problem_.size));
      case Kind::AsyncDeadline:
        return Single(DeadlineTimers(&scheduler, &probe_, problem_.size));
      case Kind::AsyncNoAwait:
        return Single(Ready(&scheduler, kSuccess));
      case Kind::AsyncCompleted:
        return Single(Completed(&scheduler));
      case Kind::AsyncSuspend:
        return Single(Suspended(&scheduler));
      case Kind::AsyncChain:
        return RunThenChain(count);
      case Kind::AsyncFailure:
        return Single(PropagateFailure(&scheduler));
      case Kind::AsyncRecover:
        return Single(RecoverFailure(&scheduler));
      case Kind::AsyncFinally:
        return Single(FinalizeFailure(&scheduler));
      case Kind::AsyncWaitFailure:
        return Single(WaitFailureCleanup(&scheduler));
      case Kind::AsyncTimeout:
        return Single(TimeoutReplacement(&scheduler));
      case Kind::AsyncConcurrent:
        return RunConcurrent(count);
      case Kind::AsyncTimers:
        return RunTimers(count);
      default:
        return -1;
    }
  }
  void ResetMetrics() { probe_.Reset(); }
  void ReportMetrics(benchmark::State& state) const {
    if (problem_.kind == Kind::AsyncDeadline) {
      probe_.Report(state);
    }
  }

 private:
  std::int64_t RunThenChain(std::size_t count) {
    const auto result = Single(ThenChain(&scheduler_, count, &callback_values_));
    const auto callbacks = callback_values_.size();
    const auto total =
        std::accumulate(callback_values_.begin(), callback_values_.end(), std::int64_t{0});
    callback_values_.clear();
    const auto count_value = static_cast<std::int64_t>(count);
    const auto expected_total = count_value * (count_value - 1) / 2;
    return result == problem_.expected && callbacks == count && total == expected_total ? result
                                                                                        : -1;
  }

  std::int64_t RunConcurrent(std::size_t count) {
    Event<Counted> event;
    std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>> tasks;
    tasks.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      tasks.push_back(WaitEvent(&scheduler_, &event));
    }
    const auto producer = SignalEvent(&scheduler_, &event);
    const auto value = Single(Gather(&scheduler_, &tasks));
    return producer.IsDone() ? value : -1;
  }

  std::int64_t RunTimers(std::size_t count) {
    std::int64_t total = 0;
    std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>> tasks;
    tasks.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
      tasks.push_back(TimerTask(&scheduler_, &total));
    }
    return Single(TimerBarrier(&scheduler_, &total));
  }

  std::int64_t Single(Task<Counted> task) {
    scheduler_.Drain();
    return task.IsDone() ? task.value() : -1;
  }
  Case problem_;
  DeadlineProbe probe_;
  Scheduler<Counted> scheduler_;
  ThenValues<Counted> callback_values_;
};

void RunAsync(benchmark::State& state, const Case& problem, const Options& options) {
  if (options.measurement == Measurement::Allocations) {
    AllocationLedger ledger;
    const AllocationScope scope(ledger);
    AsyncReference<true> reference(problem);
    RunReference<Measurement::Allocations>(state, problem, reference, options);
  } else {
    AsyncReference<false> reference(problem);
    if (options.measurement == Measurement::Latency) {
      RunReference<Measurement::Latency>(state, problem, reference, options);
    } else {
      RunReference<Measurement::Throughput>(state, problem, reference, options);
    }
  }
}

}  // namespace vela::benchmarks::production
