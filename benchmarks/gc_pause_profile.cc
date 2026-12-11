#include "benchmarks/gc_pause_profile.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <ratio>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <cstdio>
#include <print>
#else
#include <cstdlib>
#endif

#include <benchmark/benchmark.h>

#include "runtime/heap/heap.h"
#include "runtime/value/value.h"

namespace vela::benchmarks {
namespace {

constexpr std::size_t kReservedOverruns = 64;

std::string_view PhaseName(runtime::GcPhase phase) {
  switch (phase) {
    case runtime::GcPhase::Idle:
      return "start";
    case runtime::GcPhase::Roots:
      return "roots";
    case runtime::GcPhase::Mark:
      return "mark";
    case runtime::GcPhase::Sweep:
      return "sweep";
  }
  std::unreachable();
}

}  // namespace

double SortedGcPercentile(std::span<const double> sorted, GcPercentile percentile) {
  constexpr std::size_t kPercent = 100;
  return sorted[(sorted.size() - 1) * static_cast<std::size_t>(percentile) / kPercent];
}

#ifndef _WIN32
std::optional<std::string> GcPauseProfile::EnvironmentValue(const char* name) {
  const auto* data = std::getenv(name);
  return data == nullptr ? std::nullopt : std::optional<std::string>(data);
}
#endif

GcPauseProfile::GcPauseProfile()
#ifdef _WIN32
    : record_thread_cycles_(EnvironmentValue("VELA_GC_THREAD_CYCLES").has_value())
#endif
{
#ifdef _WIN32
  if (record_thread_cycles_) {
    BeginThreadProfiling();
  }
  if (EnvironmentValue("VELA_GC_HIGH_HIGHEST_PRIORITY").has_value()) {
    ConfigureHighHighestPriority();
    high_highest_priority_verified_ = true;
    [[maybe_unused]] static const auto kReported = [] {
      std::println(stderr,
                   "verified GC benchmark priority: process=High (128), thread=Highest (2)");
      return true;
    }();
  }
  if (EnvironmentValue("VELA_GC_PRO_AUDIO_PRIORITY").has_value()) {
    ConfigureProAudioPriority();
    pro_audio_priority_verified_ = true;
  }
#endif
  overruns_.reserve(kReservedOverruns);
}

GcPauseProfile::~GcPauseProfile() {
#ifdef _WIN32
  if (record_thread_cycles_) {
    EndThreadProfiling();
  }
#endif
}

double GcPauseProfile::Start(runtime::Heap& heap, runtime::GcCollection collection) {
  return Measure(heap, Action::Start, collection, 0);
}

double GcPauseProfile::Step(runtime::Heap& heap, std::size_t budget) {
  return Measure(heap, Action::Step, runtime::GcCollection::kFull, budget);
}

double GcPauseProfile::FinishCycle(runtime::Heap& heap, std::size_t budget) {
  double elapsed = 0;
  while (heap.IsCollecting()) {
    elapsed += Step(heap, budget);
  }
  return elapsed;
}

double GcPauseProfile::Collect(runtime::Heap& heap, std::size_t budget) {
  const auto started = Start(heap, runtime::GcCollection::kFull);
  return started + FinishCycle(heap, budget);
}

double GcPauseProfile::MeasureFirstStep(runtime::Heap& heap, std::size_t budget) {
  Start(heap, runtime::GcCollection::kFull);
  const auto first_step_ns = Step(heap, 1);
  FinishCycle(heap, budget);
  return first_step_ns;
}

void GcPauseProfile::MeasureCollection(benchmark::State& state,
                                       runtime::Heap& heap,
                                       std::size_t budget) {
  state.SetIterationTime(Collect(heap, budget) / static_cast<double>(std::nano::den));
}

double GcPauseProfile::PublishRoots(runtime::Heap& heap, std::span<const runtime::Value> values) {
  return Measure(heap, Action::PublishRoots, runtime::GcCollection::kFull, 0, values);
}

double GcPauseProfile::ReadControl(runtime::Heap& heap, std::span<const runtime::Value> values) {
  return Measure(heap, Action::Control, runtime::GcCollection::kFull, 0, values);
}

void GcPauseProfile::ReportScannedReferences(benchmark::State& state,
                                             const runtime::Heap& heap,
                                             std::size_t references) {
  state.counters["references"] = static_cast<double>(references);
  state.counters["heap_live_bytes"] = static_cast<double>(heap.allocated_bytes());
}

double GcPauseProfile::Measure(runtime::Heap& heap,
                               Action action,
                               runtime::GcCollection collection,
                               std::size_t budget,
                               std::span<const runtime::Value> values) {
  using Clock = std::chrono::steady_clock;
  if (action == Action::Start) {
    cycle_started_ = Clock::now();
  }
  const auto phase = action == Action::Control ? runtime::GcPhase::Roots : heap.phase();
  const auto objects = heap.object_count();
#ifdef _WIN32
  if (pro_audio_priority_verified_) {
    WaitForProAudioPriority();
  }
  const auto performance_before =
      record_thread_cycles_ ? ReadThreadPerformance() : ThreadPerformance{};
#endif
  const auto started = Clock::now();
  if (action == Action::Start) {
    heap.StartCollection(collection);
  } else if (action == Action::Step) {
    heap.Step(budget);
  } else if (action == Action::PublishRoots) {
    heap.WriteRootBarrier(values);
  } else {
    std::uint64_t checksum = 0;
    for (const auto value : values) {
      checksum += static_cast<std::uint64_t>(value.kind());
    }
    benchmark::DoNotOptimize(checksum);
  }
  const auto stopped = Clock::now();
#ifdef _WIN32
  const auto ending_priority = pro_audio_priority_verified_ ? ReadCurrentPriority() : 0;
  if (pro_audio_priority_verified_ && ending_priority != kGcProAudioPriority) {
    ++priority_changed_calls_;
  }
  const auto performance_after =
      record_thread_cycles_ ? ReadThreadPerformance() : ThreadPerformance{};
#endif
  const auto elapsed = std::chrono::duration<double, std::nano>(stopped - started).count();
  if (cycle_started_ != Clock::time_point{} && !heap.IsCollecting()) {
    cycle_wall_ns_ +=
        std::chrono::duration<double, std::nano>(Clock::now() - cycle_started_).count();
    ++completed_cycles_;
    cycle_started_ = {};
  }
  const Sample sample{
      .sequence = sequence_++,
      .before = phase,
      .after = heap.phase(),
      .objects = objects,
      .wall_ns = elapsed,
      .monotonic_start_ns =
          std::chrono::duration_cast<std::chrono::nanoseconds>(started.time_since_epoch()).count(),
#ifdef _WIN32
      .thread_cycles = performance_after.cycles - performance_before.cycles,
      .context_switches = performance_after.context_switches - performance_before.context_switches,
      .ending_priority = ending_priority,
#endif
  };
  const auto index = static_cast<std::size_t>(phase);
  ++counts_[index];
  if (elapsed > maximum_[index].wall_ns) {
    maximum_[index] = sample;
  }
  if (elapsed >= kGcPauseLimitNs) {
    overruns_.push_back(sample);
  }
  return elapsed;
}

void GcPauseProfile::Report(benchmark::State& state, std::string_view prefix) const {
  state.counters["high_highest_priority_verified"] = high_highest_priority_verified_ ? 1 : 0;
  state.counters["pro_audio_priority_verified"] = pro_audio_priority_verified_ ? 1 : 0;
  state.counters["scheduling_wait_ns"] = scheduling_wait_ns_;
  state.counters["priority_waits"] = static_cast<double>(priority_waits_);
  state.counters["priority_changed_calls"] = static_cast<double>(priority_changed_calls_);
  state.counters["completed_cycles"] = static_cast<double>(completed_cycles_);
  if (completed_cycles_ != 0) {
    state.counters["cycle_wall_ns"] = cycle_wall_ns_ / static_cast<double>(completed_cycles_);
  }
  state.counters["hard_limit_ns"] = kGcPauseLimitNs;
  state.counters["hard_limit_violations"] = static_cast<double>(overruns_.size());
  state.counters["hard_limit_passed"] = overruns_.empty() ? 1 : 0;
  state.counters["thread_cycles_recorded"] = record_thread_cycles_ ? 1 : 0;
  for (std::size_t index = 0; index < maximum_.size(); ++index) {
    const auto name = std::string(PhaseName(static_cast<runtime::GcPhase>(index)));
    const auto& sample = maximum_[index];
    state.counters[name + "_maximum_ns"] = sample.wall_ns;
    state.counters[name + "_samples"] = static_cast<double>(counts_[index]);
  }
  const auto directory = EnvironmentValue("VELA_GC_PAUSE_DIR");
  if (!directory) {
    return;
  }
  const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto path = std::filesystem::path(*directory) /
                    (std::string(prefix) + "-" + std::to_string(stamp) + ".csv");
  std::ofstream output(path);
  output << "benchmark,kind,sequence,before,after,objects,wall_ns,monotonic_start_ns,thread_cycles,"
            "context_switches,ending_priority\n";
  auto name = state.name();
  for (std::size_t index = 0; index < state.range_size(); ++index) {
    name += '/' + std::to_string(state.range(index));
  }
  const auto write = [&output, &name](std::string_view kind, const Sample& sample) {
    output << name << ',' << kind << ',' << sample.sequence << ',' << PhaseName(sample.before)
           << ',' << PhaseName(sample.after) << ',' << sample.objects << ',' << sample.wall_ns
           << ',' << sample.monotonic_start_ns << ',' << sample.thread_cycles << ','
           << sample.context_switches << ',' << sample.ending_priority << '\n';
  };
  for (const auto& sample : maximum_) {
    write("maximum", sample);
  }
  for (const auto& sample : overruns_) {
    write("overrun", sample);
  }
  if (!output) {
    state.SkipWithError("cannot write GC pause samples");
  }
}

}  // namespace vela::benchmarks
