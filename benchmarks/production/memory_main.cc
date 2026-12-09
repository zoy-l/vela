#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

#include <yyjson.h>

#include "base/json.h"
#include "benchmarks/production/aot_workload.h"
#include "benchmarks/production/contract.h"
#include "entries.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_instance.h"

namespace vela::benchmarks::production {
namespace {

struct MemoryResult final {
  std::size_t baseline = 0;
  std::size_t steady = 0;
  std::size_t retained = 0;
  std::size_t expected_retained = 0;
  std::size_t peak_live = 0;
  std::size_t committed = 0;
  std::uint64_t allocation_bytes = 0;
  std::uint64_t allocation_count = 0;
};

std::expected<void, std::string> RunCalls(runtime::NativeExecution& execution,
                                          const Case& problem,
                                          std::uint64_t count) {
  for (std::uint64_t index = 0; index < count; ++index) {
    const auto value = InvokeCheckedAotWorkload(execution, problem);
    if (!value) {
      return std::unexpected(value.error());
    }
  }
  return {};
}

std::expected<MemoryResult, std::string> Measure(std::uint64_t count,
                                                 runtime::GcStrategy strategy) {
  static_assert(kCases.size() == 1);
  const auto& problem = kCases.front();
  runtime::Isolate isolate(runtime::kDefaultGcThreshold, runtime::GcScheduling::kAutomatic,
                           strategy);
  const auto instance = runtime::NativeInstance::Instantiate(isolate, *kImage);
  if (!instance) {
    return std::unexpected(instance.error().message);
  }
  runtime::NativeExecution execution(**instance);
  const auto baselines = PrepareAotWorkload(execution, problem);
  if (!baselines) {
    return std::unexpected(baselines.error());
  }
  auto& heap = isolate.heap();
  MemoryResult result;
  result.baseline = baselines->steady;
  // RSS 由进程生命周期高水位覆盖；本循环不缓存调用耗时或分配额外采样数组。
  if (const auto measured = RunCalls(execution, problem, count); !measured) {
    return std::unexpected(measured.error());
  }
  const auto allocated = heap.allocation_statistics();
  result.peak_live = allocated.peak_live_bytes;
  result.allocation_bytes = allocated.bytes;
  result.allocation_count = allocated.count;
  result.committed = heap.committed_bytes();
  const auto retention = FinishAotWorkload(execution, problem, *baselines);
  if (!retention) {
    return std::unexpected(retention.error());
  }
  result.steady = retention->steady;
  result.retained = retention->retained;
  result.expected_retained = retention->expected;
  return result;
}

std::expected<void, std::string> Report(const MemoryResult& result, std::uint64_t calls) {
  JsonOutput json;
  auto* document = json.document();
  auto* root = json.root();
  const auto add = [&](std::string_view name, std::uint64_t value) {
    AddJsonField(document, root, name, yyjson_mut_uint(document, value));
  };
  add("calls", calls);
  add("baseline_bytes", result.baseline);
  add("steady_live_bytes", result.steady);
  add("retained_bytes", result.retained);
  add("expected_retained_bytes", result.expected_retained);
  add("peak_live_bytes", result.peak_live);
  add("committed_bytes", result.committed);
  add("allocation_bytes", result.allocation_bytes);
  add("allocation_count", result.allocation_count);
  const auto text = json.Serialize();
  if (!text) {
    return std::unexpected(text.error().message);
  }
  if (std::fwrite(text->data(), 1, text->size(), stdout) != text->size() ||
      std::fputc('\n', stdout) == EOF) {
    return std::unexpected("cannot write memory report");
  }
  return {};
}

void PrintError(std::string_view message) {
  static_cast<void>(std::fwrite(message.data(), 1, message.size(), stderr));
  static_cast<void>(std::fputc('\n', stderr));
}

}  // namespace
}  // namespace vela::benchmarks::production

int main(int argc, char** argv) {
  if (argc != 2 && argc != 3) {
    vela::benchmarks::production::PrintError(
        "usage: memory_workload CALLS [incremental|generational]");
    return 2;
  }
  const std::span arguments(argv, static_cast<std::size_t>(argc));
  const std::string_view argument(arguments[1]);
  const auto* end = std::to_address(argument.end());
  std::uint64_t count = 0;
  const auto parsed = std::from_chars(std::to_address(argument.begin()), end, count);
  if (parsed.ec != std::errc{} || parsed.ptr != end || count == 0) {
    vela::benchmarks::production::PrintError("CALLS must be a positive integer");
    return 2;
  }
  auto strategy = vela::runtime::GcStrategy::kIncremental;
  if (argc == 3) {
    const std::string_view selected(arguments[2]);
    if (selected == "generational") {
      strategy = vela::runtime::GcStrategy::kGenerational;
    } else if (selected != "incremental") {
      vela::benchmarks::production::PrintError("unknown collector");
      return 2;
    }
  }
  const auto result = vela::benchmarks::production::Measure(count, strategy);
  if (!result) {
    vela::benchmarks::production::PrintError(result.error());
    return 1;
  }
  const auto reported = vela::benchmarks::production::Report(*result, count);
  if (!reported) {
    vela::benchmarks::production::PrintError(reported.error());
    return 1;
  }
  return 0;
}
