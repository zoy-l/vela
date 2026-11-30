#include "benchmarks/production/async.h"
#include "benchmarks/production/async_failures.h"
#include "benchmarks/production/async_runtime.h"
#include "benchmarks/production/deadline_probe.h"

#include <cstddef>
#include <cstdint>
#include <vector>

#include <benchmark/benchmark.h>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"

namespace vela::benchmarks::production {

template <bool Counted>
static Task<Counted> Immediate([[maybe_unused]] Scheduler<Counted>* scheduler, std::int64_t value) {
  co_return value;
}

template <bool Counted>
static Task<Counted> NoAwait(Scheduler<Counted>* scheduler, [[maybe_unused]] std::size_t count) {
  return Immediate(scheduler, kSuccess);
}

template <bool Counted>
static Task<Counted> Completed(Scheduler<Counted>* scheduler, [[maybe_unused]] std::size_t count) {
  auto ready = Immediate(scheduler, kSuccess);
  co_return co_await ready.AwaitQueued();
}

template <bool Counted>
static Task<Counted> Microtask(Scheduler<Counted>* scheduler) {
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return kSuccess;
}

template <bool Counted>
static Task<Counted> Suspended(Scheduler<Counted>* scheduler, [[maybe_unused]] std::size_t count) {
  auto pending = Microtask(scheduler);
  co_return co_await pending.AwaitQueued();
}

template <bool Counted>
static Task<Counted> Then(Scheduler<Counted>* scheduler, Task<Counted>* previous) {
  const auto value = co_await previous->AwaitQueued();
  const auto next = value + 1;
  // then 的回调计算和返回值转发分别入队。
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return next;
}

template <bool Counted>
static Task<Counted> ThenChain(Scheduler<Counted>* scheduler, std::size_t count) {
  std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>> tasks;
  tasks.reserve(count + 1);
  tasks.push_back(Immediate(scheduler, 0));
  for (std::size_t index = 0; index < count; ++index) {
    tasks.push_back(Then(scheduler, &tasks.back()));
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
  explicit AsyncReference(const Case& problem)
      : problem_(problem), entry_(FindEntry(problem.kind)) {
    benchmark::DoNotOptimize(entry_);
  }
  std::int64_t Run() {
    auto& scheduler = scheduler_;
    const auto count = static_cast<std::size_t>(problem_.size);
    if (entry_ != nullptr) {
      return Single(scheduler, entry_(&scheduler, count));
    }
    const auto kind = problem_.kind;
    switch (kind) {
      case Kind::AsyncFailure:
      case Kind::AsyncRecover:
      case Kind::AsyncFinally:
        return Single(scheduler, FailureFlow(&scheduler, kind));
      case Kind::AsyncWaitFailure:
        return Single(scheduler, WaitFailureCleanup(&scheduler));
      case Kind::AsyncCancelToken:
        return Single(scheduler, CancelToken(&scheduler));
      case Kind::AsyncTimerCancel:
        return Single(scheduler, CancelTimers(&scheduler, problem_.size));
      case Kind::AsyncTimeout:
        return Single(scheduler, TimeoutReplacement(&scheduler));
      case Kind::AsyncDeadline:
        return Single(scheduler, DeadlineTimers(&scheduler, &probe_, problem_.size));
      default:
        break;
    }
    std::vector<Task<Counted>, Allocator<Task<Counted>, Counted>> tasks;
    tasks.reserve(count + 1);
    if (kind == Kind::AsyncConcurrent) {
      Event<Counted> event;
      for (std::size_t index = 0; index < count; ++index) {
        tasks.push_back(WaitEvent(&scheduler, &event));
      }
      const auto producer = SignalEvent(&scheduler, &event);
      const auto aggregate = Gather(&scheduler, &tasks);
      scheduler.Drain();
      return producer.IsDone() && aggregate.IsDone() ? aggregate.value() : -1;
    }
    std::int64_t total = 0;
    for (std::size_t index = 0; index < count; ++index) {
      tasks.push_back(TimerTask(&scheduler, &total));
    }
    return Single(scheduler, TimerBarrier(&scheduler, &total));
  }
  void ResetMetrics() { probe_.Reset(); }
  void ReportMetrics(benchmark::State& state) const {
    if (problem_.kind == Kind::AsyncDeadline) {
      probe_.Report(state);
    }
  }

 private:
  using Entry = Task<Counted> (*)(Scheduler<Counted>*, std::size_t);

  static Entry FindEntry(Kind kind) {
    switch (kind) {
      case Kind::AsyncNoAwait:
        return &NoAwait<Counted>;
      case Kind::AsyncCompleted:
        return &Completed<Counted>;
      case Kind::AsyncSuspend:
        return &Suspended<Counted>;
      case Kind::AsyncChain:
        return &ThenChain<Counted>;
      default:
        return nullptr;
    }
  }

  static std::int64_t Single(Scheduler<Counted>& scheduler, Task<Counted> task) {
    scheduler.Drain();
    return task.IsDone() ? task.value() : -1;
  }
  Case problem_;
  DeadlineProbe probe_;
  Entry entry_;
  Scheduler<Counted> scheduler_;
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
