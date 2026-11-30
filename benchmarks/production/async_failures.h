#pragma once

#include <cstdint>
#include <expected>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/async_runtime.h"
#include "benchmarks/production/contract.h"

namespace vela::benchmarks::production {

template <bool Counted>
struct AsyncFailure final {
  std::int64_t code;
  CountedString<Counted> message;
};
template <bool Counted>
using FailureResult = std::expected<std::int64_t, AsyncFailure<Counted>>;
template <bool Counted>
using FailureTask = Task<Counted, FailureResult<Counted>>;

template <bool Counted>
static FailureTask<Counted> FailingStage(Scheduler<Counted>* scheduler) {
  co_await typename Scheduler<Counted>::Yield{.scheduler = scheduler};
  co_return std::unexpected(AsyncFailure<Counted>{.code = kSuccess, .message = "failed"});
}
template <bool Counted>
static FailureTask<Counted> ForwardingStage(Scheduler<Counted>* scheduler) {
  co_return co_await FailingStage(scheduler);
}
template <bool Counted>
static Task<Counted> FailureFlow(Scheduler<Counted>* scheduler) {
  const auto result = co_await ForwardingStage(scheduler);
  if (result) {
    co_return 0;
  }
  const auto& failure = result.error();
  co_return failure.code == kSuccess&& failure.message == "failed" ? kSuccess : 0;
}

}  // namespace vela::benchmarks::production
