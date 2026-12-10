#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <benchmark/benchmark.h>

#include "runtime/heap/heap.h"
#include "runtime/value/value.h"

namespace vela::benchmarks {

inline constexpr double kGcPauseLimitNs = 1000000;
inline constexpr std::int32_t kGcProAudioPriority = 26;

enum class GcPercentile : std::uint8_t { P95 = 95, P99 = 99 };
// 输入已排序且非空，沿用 GC 报告的向下取整样本位置。
double SortedGcPercentile(std::span<const double> sorted, GcPercentile percentile);

// 单步记录原始 GC 调用墙钟，不扣时；完整周期另计入调度等待和记录开销。
// 保存全部超限样本及各阶段最大样本，不能用分位数代替硬上限。
class GcPauseProfile final {
 public:
  GcPauseProfile();
  ~GcPauseProfile();
  GcPauseProfile(const GcPauseProfile&) = delete;
  GcPauseProfile& operator=(const GcPauseProfile&) = delete;
  GcPauseProfile(GcPauseProfile&&) = delete;
  GcPauseProfile& operator=(GcPauseProfile&&) = delete;
  double Start(runtime::Heap& heap, runtime::GcCollection collection);
  double Step(runtime::Heap& heap, std::size_t budget);
  double FinishCycle(runtime::Heap& heap, std::size_t budget);
  void MeasureCollection(benchmark::State& state, runtime::Heap& heap, std::size_t budget);
  double MeasureFirstStep(runtime::Heap& heap, std::size_t budget);
  double PublishRoots(runtime::Heap& heap, std::span<const runtime::Value> values);
  double ReadControl(runtime::Heap& heap, std::span<const runtime::Value> values);
  static void ReportScannedReferences(benchmark::State& state,
                                      const runtime::Heap& heap,
                                      std::size_t references);
  void Report(benchmark::State& state, std::string_view prefix) const;

 private:
  double Collect(runtime::Heap& heap, std::size_t budget);
  static std::optional<std::string> EnvironmentValue(const char* name);
  enum class Action : std::uint8_t { Start, Step, PublishRoots, Control };
  struct Sample final {
    std::uint64_t sequence = 0;
    runtime::GcPhase before = runtime::GcPhase::Idle;
    runtime::GcPhase after = runtime::GcPhase::Idle;
    std::size_t objects = 0;
    double wall_ns = 0;
    std::int64_t monotonic_start_ns = 0;
    std::uint64_t thread_cycles = 0;
    std::uint32_t context_switches = 0;
    std::int32_t ending_priority = 0;
  };
#ifdef _WIN32
  struct ThreadPerformance final {
    std::uint64_t cycles;
    std::uint32_t context_switches;
  };
  void BeginThreadProfiling() noexcept;
  void EndThreadProfiling() noexcept;
  [[nodiscard]] ThreadPerformance ReadThreadPerformance() const noexcept;
  static void ConfigureHighHighestPriority() noexcept;
  static void ConfigureProAudioPriority() noexcept;
  void WaitForProAudioPriority() noexcept;
  [[nodiscard]] static std::int32_t ReadCurrentPriority() noexcept;
  void* thread_profile_ = nullptr;
#endif
  double Measure(runtime::Heap& heap,
                 Action action,
                 runtime::GcCollection collection,
                 std::size_t budget,
                 std::span<const runtime::Value> values = {});
  std::array<Sample, 4> maximum_{};
  std::array<std::uint64_t, 4> counts_{};
  std::vector<Sample> overruns_;
  std::uint64_t sequence_ = 0;
  bool record_thread_cycles_ = false;
  bool high_highest_priority_verified_ = false;
  bool pro_audio_priority_verified_ = false;
  double scheduling_wait_ns_ = 0;
  std::uint64_t priority_waits_ = 0;
  std::uint64_t priority_changed_calls_ = 0;
  std::chrono::steady_clock::time_point cycle_started_;
  double cycle_wall_ns_ = 0;
  std::uint64_t completed_cycles_ = 0;
};

}  // namespace vela::benchmarks
