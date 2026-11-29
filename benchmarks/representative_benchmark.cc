#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "benchmark/benchmark.h"

#include "benchmarks/heap_metrics.h"
#include "benchmarks/representative_native/workloads.h"
#include "benchmarks/source.h"
#include "benchmarks/workload.h"
#include "benchmarks/workload_benchmark.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/jit/compiler.h"
#include "compiler/jit/source_compiler.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"

namespace vela::benchmarks {
namespace {

constexpr std::string_view kInputModule = "workloads/input.vela";
constexpr std::string_view kSetupEntry = "benchmarkSetup";
constexpr std::string_view kWorkloadEntry = "benchmarkEntry";

using Problem = WorkloadProblem;

struct Sources final {
  std::string path;
  std::string workload;
  std::string input;

  compiler::jit::SourceResult Compile(compiler::jit::Compiler& compiler) const {
    const auto modules = std::to_array<frontend::SourceInput>({
        {.path = path, .text = workload},
        {.path = kInputModule, .text = input},
    });
    return compiler::jit::CompileModules(compiler, modules, path);
  }
};

std::optional<Sources> LoadSources(benchmark::State& state,
                                   const Workload& workload,
                                   Problem problem) {
  const auto path = "workloads/" + std::string(workload.name) + ".vela";
  auto source = LoadBenchmarkSource(state, path);
  auto input = LoadBenchmarkSource(state, kInputModule);
  auto entry = LoadBenchmarkSource(state, "workloads/entry.vela.inc");
  if (!source || !input || !entry) {
    return std::nullopt;
  }
  // 包装入口只提供负载规模；保留独立脚本中的 main，便于直接运行相同实现。
  source->append("\nfunc ")
      .append(kSetupEntry)
      .append("(): void { data.prepare(")
      .append(std::to_string(problem.size))
      .append("); }\n")
      .append(*entry);
  return Sources{.path = path, .workload = std::move(*source), .input = std::move(*input)};
}

void Compile(benchmark::State& state, Workload workload, Problem problem) {
  const auto sources = LoadSources(state, workload, problem);
  if (!sources) {
    return;
  }
  auto compiler = compiler::jit::Compiler::Create();
  if (!compiler) {
    state.SkipWithError(frontend::DiagnosticsText(compiler.error()));
    return;
  }
  for (auto iteration : state) {
    auto compiled = sources->Compile(**compiler);
    if (!compiled.Succeeded()) {
      state.SkipWithError(frontend::DiagnosticsText(compiled.diagnostics));
      return;
    }
    benchmark::DoNotOptimize(compiled);
  }
  state.counters["source_bytes"] =
      static_cast<double>(sources->workload.size() + sources->input.size());
}

void Jit(benchmark::State& state, Workload workload, Problem problem) {
  const auto sources = LoadSources(state, workload, problem);
  if (!sources) {
    return;
  }
  runtime::Isolate isolate;
  auto compiler = compiler::jit::Compiler::Create();
  if (!compiler) {
    state.SkipWithError(frontend::DiagnosticsText(compiler.error()));
    return;
  }
  const auto compiled = sources->Compile(**compiler);
  if (!compiled.Succeeded()) {
    state.SkipWithError(frontend::DiagnosticsText(compiled.diagnostics));
    return;
  }
  const auto loaded = runtime::NativeInstance::Instantiate(isolate, compiled.code.image);
  if (!loaded) {
    state.SkipWithError(loaded.error().message);
    return;
  }
  auto& instance = **loaded;
  const auto setup_entry = instance.FindFunction(kSetupEntry);
  const auto workload_entry = instance.FindFunction(kWorkloadEntry);
  if (!setup_entry || !workload_entry) {
    state.SkipWithError("Missing workload entry");
    return;
  }
  const auto setup = runtime::ExecuteNativeFunction(instance, *setup_entry);
  if (!setup.Succeeded()) {
    state.SkipWithError("Input preparation failed: " + setup.message);
    return;
  }
  const auto entry = *workload_entry;
  const auto warm = runtime::ExecuteNativeFunction(instance, entry);
  if (!IsExpectedWorkloadResult(warm, problem)) {
    state.SkipWithError("Warm-up failed or checksum mismatched: " + warm.message);
    return;
  }
  auto& heap = isolate.heap();
  // 先结束初始化和 warm-up 的垃圾周期，之后让生产 GC 自行触发，不按样本强制清理。
  heap.FinishCollection();
  heap.Collect();
  const auto baseline_bytes = heap.allocated_bytes();
  state.counters["baseline_bytes"] = static_cast<double>(baseline_bytes);
  heap.ResetAllocationStatistics();
  for (auto iteration : state) {
    auto result = runtime::ExecuteNativeFunction(instance, entry);
    benchmark::DoNotOptimize(result);
    if (!IsExpectedWorkloadResult(result, problem)) {
      state.SkipWithError("Execution failed or checksum mismatched: " + result.message);
      return;
    }
  }
  const auto statistics = heap.allocation_statistics();
  const auto iterations = static_cast<double>(state.iterations());
  state.counters["allocation_bytes_per_iteration"] =
      static_cast<double>(statistics.bytes) / iterations;
  state.counters["allocation_count_per_iteration"] =
      static_cast<double>(statistics.count) / iterations;
  state.counters["peak_live_growth_bytes"] =
      static_cast<double>(statistics.peak_live_bytes - baseline_bytes);
  const auto retained = ReportHeap(state, heap);
  if (retained != baseline_bytes) {
    state.SkipWithError("Execution retained temporary heap values after collection");
    return;
  }
  state.counters["result"] = static_cast<double>(problem.expected);
}

void FirstJit(benchmark::State& state, Workload workload, Problem problem) {
  const auto sources = LoadSources(state, workload, problem);
  if (!sources) {
    return;
  }
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    state.PauseTiming();
    {
      runtime::Isolate isolate;
      auto compiler = compiler::jit::Compiler::Create();
      if (!compiler) {
        state.SkipWithError(frontend::DiagnosticsText(compiler.error()));
        return;
      }
      const auto compiled = sources->Compile(**compiler);
      if (!compiled.Succeeded()) {
        state.ResumeTiming();
        state.SkipWithError(frontend::DiagnosticsText(compiled.diagnostics));
        return;
      }
      const auto loaded = runtime::NativeInstance::Instantiate(isolate, compiled.code.image);
      if (!loaded) {
        state.SkipWithError(loaded.error().message);
        return;
      }
      auto& instance = **loaded;
      const auto setup_entry = instance.FindFunction(kSetupEntry);
      const auto workload_entry = instance.FindFunction(kWorkloadEntry);
      if (!setup_entry || !workload_entry) {
        state.SkipWithError("Missing workload entry");
        return;
      }
      const auto setup = runtime::ExecuteNativeFunction(instance, *setup_entry);
      if (!setup.Succeeded()) {
        state.ResumeTiming();
        state.SkipWithError("Input preparation failed: " + setup.message);
        return;
      }
      const auto entry = *workload_entry;
      state.ResumeTiming();
      auto result = runtime::ExecuteNativeFunction(instance, entry);
      benchmark::DoNotOptimize(result);
      state.PauseTiming();
      if (!IsExpectedWorkloadResult(result, problem)) {
        state.ResumeTiming();
        state.SkipWithError("First execution failed or checksum mismatched: " + result.message);
        return;
      }
    }
    state.ResumeTiming();
  }
}

int RegisterWorkloads() {
  const auto register_workloads = [](std::span<const Workload> workloads) {
    for (const auto& workload : workloads) {
      for (const auto problem : workload.problems) {
        const auto suffix = std::string(workload.name) + "/" + std::to_string(problem.size);
        benchmark::RegisterBenchmark("compare/cpp/" + suffix, RunCppWorkload, workload, problem)
            ->UseRealTime();
        benchmark::RegisterBenchmark("compare/jit/" + suffix, Jit, workload, problem)
            ->UseRealTime();
        benchmark::RegisterBenchmark("compile/representative/" + suffix, Compile, workload, problem)
            ->UseRealTime();
        benchmark::RegisterBenchmark("first/jit/" + suffix, FirstJit, workload, problem)
            ->UseRealTime();
      }
    }
  };
  register_workloads(kRepresentativeWorkloads);
  return 0;
}

[[maybe_unused]] const int kRegistered = RegisterWorkloads();

}  // namespace
}  // namespace vela::benchmarks
