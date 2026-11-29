#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>

#include <benchmark/benchmark.h>

namespace vela::benchmarks::production {

// 两端在安排计时器前记录目标时刻，在回调入口采样；探针不分配，不保留任务引用。
class DeadlineProbe final {
 public:
  static std::int64_t Now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  }
  static std::int64_t Target(std::int64_t milliseconds) {
    return Now() + std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::milliseconds(milliseconds))
                       .count();
  }
  void Arrived(std::int64_t deadline) {
    const auto late = std::max(std::int64_t{0}, Now() - deadline);
    ++count_;
    sum_ += late;
    maximum_ = std::max(maximum_, late);
  }
  void Reset() { count_ = sum_ = maximum_ = 0; }
  void Report(benchmark::State& state) const {
    state.counters["timer_callbacks"] = static_cast<double>(count_);
    state.counters["timer_lateness_mean_ns"] =
        count_ == 0 ? 0 : static_cast<double>(sum_) / static_cast<double>(count_);
    state.counters["timer_lateness_max_ns"] = static_cast<double>(maximum_);
  }

 private:
  std::int64_t count_ = 0;
  std::int64_t sum_ = 0;
  std::int64_t maximum_ = 0;
};
}
