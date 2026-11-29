#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string_view>
#include <vector>

#include <benchmark/benchmark.h>

#include "benchmarks/production/contract.h"

namespace vela::benchmarks::production {

// 固定大小的窗口避免长跑采样自身造成持续内存增长；每个窗口和 RSS 快照写入独立 JSONL。
class SoakSamples final {
 public:
  using Clock = std::chrono::steady_clock;
  SoakSamples(const Options& options, std::string_view backend, std::string_view workload);
  [[nodiscard]] bool IsReady() const { return ready_; }
  void Record(benchmark::State& state, Clock::time_point started);
  void Report(benchmark::State& state);

 private:
  void CloseWindow();
  void Snapshot();
  void Write(std::string_view text);
  static constexpr std::size_t kWindowCapacity = 65536;
  std::vector<double> samples_;
  std::ofstream output_;
  Clock::time_point started_;
  Clock::time_point next_snapshot_;
  std::size_t used_ = 0;
  std::uint64_t calls_ = 0;
  std::uint64_t windows_ = 0;
  std::uint64_t snapshots_ = 0;
  double p95_ = 0;
  double p99_ = 0;
  double worst_p99_ = 0;
  bool ready_ = false;
};
}
