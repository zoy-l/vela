#include "benchmarks/production/soak.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <ios>
#include <ratio>
#include <span>
#include <string>
#include <string_view>

#include <benchmark/benchmark.h>
#include <yyjson.h>

#include "base/json.h"
#include "base/path.h"
#include "benchmarks/process_memory.h"
#include "benchmarks/production/contract.h"
#include "benchmarks/production/measurement.h"

namespace vela::benchmarks::production {

static std::string TimelineFilename(std::string_view backend, std::string_view workload) {
  auto filename = std::string(backend) + "_" + std::string(workload) + ".jsonl";
  std::ranges::replace(filename, '/', '_');
  return filename;
}

SoakSamples::SoakSamples(const Options& options,
                         std::string_view backend,
                         std::string_view workload)
    : samples_(kWindowCapacity),
      output_(Utf8Path(options.timeline_directory) / TimelineFilename(backend, workload),
              std::ios::binary),
      started_(Clock::now()),
      next_snapshot_(started_ + std::chrono::seconds(1)),
      ready_(output_.is_open()) {
  if (ready_) {
    Snapshot();
  }
}

void SoakSamples::Write(std::string_view text) {
  output_.write(text.data(), static_cast<std::streamsize>(text.size()));
  output_.put('\n');
  ready_ = ready_ && output_.good();
}

void SoakSamples::CloseWindow() {
  if (used_ == 0) {
    return;
  }
  auto values = std::span(samples_).first(used_);
  std::ranges::sort(values);
  constexpr std::size_t kP95 = 95;
  constexpr std::size_t kP99 = 99;
  p95_ = NearestRank(values, kP95);
  p99_ = NearestRank(values, kP99);
  worst_p99_ = std::max(worst_p99_, p99_);
  JsonOutput json;
  auto* document = json.document();
  auto* root = yyjson_mut_obj(document);
  yyjson_mut_doc_set_root(document, root);
  AddJsonField(document, root, "kind", yyjson_mut_str(document, "window"));
  AddJsonField(document, root, "call_end", yyjson_mut_uint(document, calls_));
  AddJsonField(document, root, "samples", yyjson_mut_uint(document, used_));
  AddJsonField(document, root, "p95_ns", yyjson_mut_real(document, p95_));
  AddJsonField(document, root, "p99_ns", yyjson_mut_real(document, p99_));
  AddJsonField(document, root, "maximum_ns", yyjson_mut_real(document, values.back()));
  const auto text = json.Serialize();
  if (text) {
    Write(*text);
  } else {
    ready_ = false;
  }
  ++windows_;
  used_ = 0;
}

void SoakSamples::Snapshot() {
  const auto resident = CurrentResidentBytes();
  const auto peak = PeakResidentBytes();
  if (!resident || !peak) {
    ready_ = false;
    return;
  }
  const auto elapsed = std::chrono::duration<double>(Clock::now() - started_).count();
  JsonOutput json;
  auto* document = json.document();
  auto* root = yyjson_mut_obj(document);
  yyjson_mut_doc_set_root(document, root);
  AddJsonField(document, root, "kind", yyjson_mut_str(document, "resident"));
  AddJsonField(document, root, "elapsed_seconds", yyjson_mut_real(document, elapsed));
  AddJsonField(document, root, "calls", yyjson_mut_uint(document, calls_));
  AddJsonField(document, root, "resident_bytes", yyjson_mut_uint(document, *resident));
  AddJsonField(document, root, "peak_resident_bytes", yyjson_mut_uint(document, *peak));
  const auto text = json.Serialize();
  if (text) {
    Write(*text);
  } else {
    ready_ = false;
  }
  ++snapshots_;
}

void SoakSamples::Record(benchmark::State& state, Clock::time_point started) {
  const auto now = Clock::now();
  const auto elapsed = std::chrono::duration<double, std::nano>(now - started).count();
  samples_[used_++] = elapsed;
  ++calls_;
  state.SetIterationTime(elapsed / static_cast<double>(std::nano::den));
  if (used_ == kWindowCapacity || now >= next_snapshot_) {
    state.PauseTiming();
    if (used_ == kWindowCapacity) {
      CloseWindow();
    }
    if (now >= next_snapshot_) {
      Snapshot();
      next_snapshot_ = now + std::chrono::seconds(1);
    }
    state.ResumeTiming();
  }
}

void SoakSamples::Report(benchmark::State& state) {
  CloseWindow();
  Snapshot();
  output_.flush();
  if (!ready_ || !output_.good()) {
    state.SkipWithError("Soak timeline output failed");
    return;
  }
  state.counters["soak_calls"] = static_cast<double>(calls_);
  state.counters["soak_wall_seconds"] =
      std::chrono::duration<double>(Clock::now() - started_).count();
  state.counters["soak_windows"] = static_cast<double>(windows_);
  state.counters["soak_rss_snapshots"] = static_cast<double>(snapshots_);
  state.counters["last_window_p95_ns"] = p95_;
  state.counters["last_window_p99_ns"] = p99_;
  state.counters["worst_window_p99_ns"] = worst_p99_;
}
}
