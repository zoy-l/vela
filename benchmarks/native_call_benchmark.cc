#include <cstdint>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>

#include "benchmark/benchmark.h"

#include "base/execution_status.h"
#include "base/native_program_mode.h"
#include "benchmarks/jit_benchmark.h"
#include "benchmarks/native_call/entries.h"
#include "benchmarks/native_call_kernels.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/jit/compiler.h"
#include "compiler/jit/source_compiler.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/value.h"

namespace vela::benchmarks {
namespace {

using native_call::Workload;

enum class CallPath : std::uint8_t { Direct, Indirect };
enum class ScriptPath : std::uint8_t { Native, Control };
enum class Execution : std::uint8_t { JitBaseline, JitOptimized, Aot };

constexpr double kArithmeticSeriesDivisor = 2.0;

template <Workload Case>
constexpr auto Kernel() {
  if constexpr (Case == Workload::Empty) {
    return NativeEmpty;
  } else if constexpr (Case == Workload::Integer) {
    return NativeInteger;
  } else if constexpr (Case == Workload::Double) {
    return NativeDouble;
  } else if constexpr (Case == Workload::Boolean) {
    return NativeBoolean;
  } else {
    return NativeStringBorrow;
  }
}

template <Workload Case>
using Sum = std::conditional_t<Case == Workload::Double, double, std::int64_t>;

template <Workload Case>
Sum<Case> Expected(std::int64_t count, std::string_view text) {
  if constexpr (Case == Workload::Double) {
    return (static_cast<double>(count * (count - 1)) / kArithmeticSeriesDivisor) +
           (static_cast<double>(count) * kNativeDoubleIncrement);
  } else if constexpr (Case == Workload::StringBorrow) {
    return count *
           (static_cast<std::int64_t>(text.size()) + static_cast<unsigned char>(text.front()));
  } else if constexpr (Case == Workload::Boolean) {
    return count / 2;
  } else {
    return count * (count + 1) / 2;
  }
}

void ReportCalls(benchmark::State& state, std::int64_t count) {
  state.counters["calls_per_iteration"] = static_cast<double>(count);
  state.SetItemsProcessed(state.iterations() * count);
}

template <Workload Case, CallPath Path>
void Cpp(benchmark::State& state, native_call::Case problem) {
  runtime::Isolate isolate;
  runtime::NativeContext context(isolate);
  auto target = Kernel<Case>();
  if constexpr (Path == CallPath::Indirect) {
    // 只在计时前隐藏函数指针目标，避免编译器把间接调用转回直接调用。
    benchmark::DoNotOptimize(target);
  }
  const auto invoke = [&](auto... arguments) {
    if constexpr (Path == CallPath::Direct) {
      return Kernel<Case>()(context, arguments...);
    } else {
      return target(context, arguments...);
    }
  };
  const auto count = state.range(0);
  const auto expected = Expected<Case>(count, problem.text);
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    Sum<Case> sum = 0;
    for (std::int64_t index = 0; index < count; ++index) {
      if constexpr (Case == Workload::Empty) {
        invoke();
        sum += index + 1;
      } else if constexpr (Case == Workload::Integer) {
        sum += invoke(index);
      } else if constexpr (Case == Workload::Double) {
        sum += invoke(static_cast<double>(index));
      } else if constexpr (Case == Workload::Boolean) {
        sum += static_cast<std::int64_t>(invoke(index % 2 == 0));
      } else {
        sum += invoke(problem.text);
      }
    }
    benchmark::DoNotOptimize(sum);
    if (sum != expected) {
      state.SkipWithError("Native C++ batch checksum mismatch");
      return;
    }
  }
  ReportCalls(state, count);
}

template <Workload Case>
bool IsExpected(runtime::Value result, Sum<Case> expected) {
  if constexpr (Case == Workload::Double) {
    return result.IsDouble() && result.AsDouble() == expected;
  } else {
    return result.IsInteger() && result.AsInteger() == expected;
  }
}

std::expected<void, std::string> RegisterNativeKernels(runtime::Isolate& isolate) {
  if (isolate.RegisterNative(runtime::NativeFunction::Bind<NativeEmpty>("callbench.empty")) &&
      isolate.RegisterNative(runtime::NativeFunction::Bind<NativeInteger>("callbench.integer")) &&
      isolate.RegisterNative(runtime::NativeFunction::Bind<NativeDouble>("callbench.double")) &&
      isolate.RegisterNative(runtime::NativeFunction::Bind<NativeBoolean>("callbench.boolean")) &&
      isolate.RegisterNative(
          runtime::NativeFunction::Bind<NativeStringBorrow>("callbench.string_borrow"))) {
    return {};
  }
  return std::unexpected("Cannot register native benchmark function");
}

void SwitchNativeInstance(benchmark::State& state) {
  runtime::Isolate isolate;
  if (const auto registered = RegisterNativeKernels(isolate); !registered) {
    state.SkipWithError(registered.error());
    return;
  }
  const auto first = runtime::NativeInstance::Instantiate(isolate, *native_call::kImage);
  const auto second = runtime::NativeInstance::Instantiate(isolate, *native_call::kImage);
  if (!first || !second) {
    state.SkipWithError("cannot instantiate native instance scope workload");
    return;
  }
  runtime::NativeExecution execution(**first);
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    const runtime::NativeInstanceScope scope(execution, **second);
    const auto* functions = execution.bound_functions().data;
    benchmark::DoNotOptimize(functions);
  }
  if (&execution.instance() != first->get()) {
    state.SkipWithError("native instance scope did not restore the caller");
  }
}

BENCHMARK(SwitchNativeInstance)->Name("native/instance_scope")->UseRealTime();

template <Workload Case>
void Reloadable(benchmark::State& state, native_call::Case problem) {
  runtime::Isolate registrations;
  if (const auto registered = RegisterNativeKernels(registrations); !registered) {
    state.SkipWithError(registered.error());
    return;
  }
  static JitWorkload workload(std::string(native_call::kSource), NativeCodeTier::Optimized);
  auto setup = LoadJitWorkload(workload, registrations.FreezeBindings());
  if (!setup) {
    state.SkipWithError(setup.error());
    return;
  }
  const auto count = state.range(0);
  const auto expected = Expected<Case>(count, problem.text);
  const auto invoke = [&] { return InvokeJitWorkload(*setup, problem.native); };
  const auto warmup = invoke();
  if (!warmup) {
    state.SkipWithError(std::string(ExecutionStatusName(warmup.error())));
    return;
  }
  if (!IsExpected<Case>(*warmup, expected)) {
    state.SkipWithError("Reloadable native-call warm-up failed");
    return;
  }
  setup->isolate->heap().Collect();
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    auto result = invoke();
    benchmark::DoNotOptimize(result);
    if (!result) {
      state.SkipWithError(std::string(ExecutionStatusName(result.error())));
      return;
    }
    if (!IsExpected<Case>(*result, expected)) {
      state.SkipWithError("Reloadable native-call checksum mismatched");
      return;
    }
  }
  ReportCalls(state, count);
}

template <Workload Case, Execution Mode>
void Script(benchmark::State& state, native_call::Case problem, ScriptPath path) {
  runtime::Isolate isolate;
  if (const auto registered = RegisterNativeKernels(isolate); !registered) {
    state.SkipWithError(registered.error());
    return;
  }
  const auto count = state.range(0);
  std::expected<std::unique_ptr<runtime::NativeInstance>, runtime::NativeInstantiationError>
      created;
  if constexpr (Mode != Execution::Aot) {
    auto compiler = compiler::jit::Compiler::Create();
    if (!compiler) {
      state.SkipWithError(frontend::DiagnosticsText(compiler.error()));
      return;
    }
    compiler::jit::SourceOptions options;
    options.compilation.tier =
        Mode == Execution::JitOptimized ? NativeCodeTier::Optimized : NativeCodeTier::Baseline;
    const auto compiled = compiler::jit::CompileFile(**compiler, native_call::kSource, options);
    if (!compiled.Succeeded()) {
      state.SkipWithError(frontend::DiagnosticsText(compiled.diagnostics));
      return;
    }
    created = runtime::NativeInstance::Instantiate(isolate, compiled.code.image);
  } else {
    created = runtime::NativeInstance::Instantiate(isolate, *native_call::kImage);
  }
  if (!created) {
    state.SkipWithError(created.error().message);
    return;
  }
  const auto& instance = *created;
  const auto entry =
      instance->FindFunction(path == ScriptPath::Native ? problem.native : problem.control);
  if (!entry) {
    state.SkipWithError("Missing native-call benchmark entry");
    return;
  }
  const auto function = *entry;
  const auto expected = Expected<Case>(count, problem.text);
  const auto warmup = runtime::ExecuteNativeFunction(*instance, function);
  if (!warmup.Succeeded() || !IsExpected<Case>(warmup.value, expected)) {
    state.SkipWithError("Native-call warm-up failed or checksum mismatched");
    return;
  }
  auto& heap = isolate.heap();
  heap.FinishCollection();
  heap.Collect();
  const auto baseline_objects = heap.object_count();
  const auto baseline_bytes = heap.allocated_bytes();
  for (auto iteration : state) {
    benchmark::DoNotOptimize(iteration);
    auto result = runtime::ExecuteNativeFunction(*instance, function);
    benchmark::DoNotOptimize(result);
    if (!result.Succeeded() || !IsExpected<Case>(result.value, expected)) {
      state.SkipWithError("Native-call execution failed or checksum mismatched");
      return;
    }
  }
  // 这里只报告堆存量；不能用前后差值冒充累计分配次数或宿主 malloc 次数。
  state.counters["baseline_heap_bytes"] = static_cast<double>(baseline_bytes);
  state.counters["end_heap_bytes"] = static_cast<double>(heap.allocated_bytes());
  state.counters["baseline_heap_objects"] = static_cast<double>(baseline_objects);
  state.counters["end_heap_objects"] = static_cast<double>(heap.object_count());
  ReportCalls(state, count);
}

template <Workload Case, Execution Mode>
void RegisterScript(const native_call::Case& problem, std::string_view backend) {
  const auto prefix = "native/" + std::string(backend);
  const auto suffix = std::string(problem.name);
  const auto count = problem.count;
  benchmark::RegisterBenchmark(prefix + "/" + suffix, Script<Case, Mode>, problem,
                               ScriptPath::Native)
      ->Arg(count)
      ->UseRealTime();
  benchmark::RegisterBenchmark(prefix + "_control/" + suffix, Script<Case, Mode>, problem,
                               ScriptPath::Control)
      ->Arg(count)
      ->UseRealTime();
}

template <Workload Case>
void Register(const native_call::Case& problem) {
  const auto suffix = std::string(problem.name);
  const auto count = problem.count;
  benchmark::RegisterBenchmark("native/cpp/" + suffix, Cpp<Case, CallPath::Direct>, problem)
      ->Arg(count)
      ->UseRealTime();
  benchmark::RegisterBenchmark("native/cpp_indirect/" + suffix, Cpp<Case, CallPath::Indirect>,
                               problem)
      ->Arg(count)
      ->UseRealTime();
  RegisterScript<Case, Execution::JitBaseline>(problem, "baseline");
  RegisterScript<Case, Execution::JitOptimized>(problem, "optimized");
  RegisterScript<Case, Execution::Aot>(problem, "aot");
  benchmark::RegisterBenchmark("interop/forward/reload_optimized/" + suffix, Reloadable<Case>,
                               problem)
      ->Arg(count)
      ->UseRealTime();
}

int RegisterNativeCalls() {
  for (const auto& problem : native_call::kCases) {
    switch (problem.workload) {
      case Workload::Empty:
        Register<Workload::Empty>(problem);
        break;
      case Workload::Integer:
        Register<Workload::Integer>(problem);
        break;
      case Workload::Double:
        Register<Workload::Double>(problem);
        break;
      case Workload::Boolean:
        Register<Workload::Boolean>(problem);
        break;
      case Workload::StringBorrow:
        Register<Workload::StringBorrow>(problem);
        break;
    }
  }
  return 0;
}

[[maybe_unused]] const int kRegistered = RegisterNativeCalls();

}  // namespace
}  // namespace vela::benchmarks
