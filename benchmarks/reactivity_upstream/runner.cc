#include <array>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/context.h"

using vela::ExecutionStatus;
using namespace vela::runtime;
using Clock = std::chrono::steady_clock;
struct Case {
  const char* name;
  const char* mode;
  const NativeImage* (*image)() noexcept;
  double expected;
  std::optional<double> expected_count;
};

#include "registry.inc"

vela::Result<std::int64_t> BenchmarkCheckpoint(NativeContext& context) noexcept {
  auto* isolate = &context.isolate();
  // 宿主回调返回后才交付，保留只读阶段、根和代码发布边界。脚本使用返回的
  // 一次有界回边观察该安全点；不能在宿主回调里清除 host_execution 绕过契约。
  const auto scheduled = isolate->native_control().ScheduleSafepoint(
      [isolate] { (void)isolate->scheduler().PumpOne(FuturePumpMode::ReadyWork); });
  if (!scheduled) {
    return std::unexpected(vela::Error::FromStatus(ExecutionStatus::NativeFailure));
  }
  return 1;
}

enum class Invocation : std::uint8_t { Warmup, Measurement };

class Workload {
 public:
  explicit Workload(const Case& definition) : definition_(definition) {
    if (!isolate_.RegisterNative(
            NativeFunction::Bind<BenchmarkCheckpoint>("benchmarkCheckpoint"))) {
      valid_ = false;
      message_ = "checkpoint import registration failed";
      return;
    }
    isolate_.scheduler().SetUnhandledErrorHandler([&](const Future& future, Value) {
      valid_ = false;
      const auto error = future.error_diagnostic();
      message_ = error ? error->message : "effect failed";
    });
    auto created = NativeInstance::Instantiate(isolate_, *definition.image());
    if (!created) {
      valid_ = false;
      message_ = created.error().message;
      return;
    }
    instance_ = std::move(*created);
    for (const auto* name : {"setup", "cleanup", "verify", "count", "run"}) {
      const auto function = instance_->FindFunction(name);
      if (!function) {
        valid_ = false;
        message_ = "missing export " + std::string(name);
        return;
      }
      functions_.push_back(*function);
    }
  }
  double Call(int function, std::optional<Value> input = {}) {
    if (!valid_)
      return 0;
    std::array<Value, 1> arguments{input.value_or(Value::Null())};
    const auto result =
        ExecuteNativeFunction(*instance_, functions_[function],
                              input ? std::span<const Value>(arguments) : std::span<const Value>{});
    if (!result.Succeeded()) {
      valid_ = false;
      message_ = result.message;
      if (!result.stack_trace.empty()) {
        std::cerr << "failure frames: " << result.stack_trace.size() << '\n';
      }
      return 0;
    }
    if (!result.value.IsDouble()) {
      valid_ = false;
      message_ = "expected double return";
      return 0;
    }
    return result.value.AsDouble();
  }
  void Collect() { isolate_.heap().Collect(); }
  void Check(double actual, double expected) {
    if (!valid_)
      return;
    if (actual != expected) {
      valid_ = false;
      message_ = "wrong value " + std::to_string(actual) + " expected " + std::to_string(expected);
    }
  }
  void Verify() { Check(Call(2), 1.0); }
  void Run(Invocation invocation) {
    last_ = Call(4, Value::Boolean(invocation == Invocation::Warmup));
  }
  void Validate() {
    const std::string_view mode = definition_.mode;
    if (mode == "create" || mode == "update" || mode == "dynamic")
      Check(last_, definition_.expected);
    node_count_ = Call(3);
    if (definition_.expected_count)
      Check(node_count_, *definition_.expected_count);
    Verify();
  }
  bool IsValid() const { return valid_; }
  const std::string& message() const { return message_; }
  double last() const { return last_; }
  double count() const { return node_count_; }

 private:
  const Case& definition_;
  Isolate isolate_;
  std::unique_ptr<NativeInstance> instance_;
  std::vector<std::uint32_t> functions_;
  bool valid_ = true;
  std::string message_;
  double last_ = 0;
  double node_count_ = 0;
};

int main(int argc, char** argv) {
  if (argc != 2)
    return 64;
  const std::string_view argument(argv[1]);
  std::size_t index = 0;
  const auto parsed = std::from_chars(argument.data(), argument.data() + argument.size(), index);
  if (parsed.ec != std::errc{} || parsed.ptr != argument.data() + argument.size() ||
      index >= cases.size())
    return 64;
  const auto& definition = cases[index];
  Workload workload(definition);
  const std::string_view mode = definition.mode;
  const bool setup_each = mode == "create" || mode == "update" || mode == "cellx";
  if (mode != "dynamic")
    workload.Call(0);
  workload.Run(Invocation::Warmup);
  workload.Validate();
  if (setup_each || mode == "dynamic")
    workload.Call(1);
  if (!workload.IsValid()) {
    std::cerr << "warmup: " << workload.message() << '\n';
    return 1;
  }
  for (int sample = 0; sample < 3; ++sample) {
    if (mode == "cellx")
      workload.Collect();
    if (setup_each)
      workload.Call(0);
    if (mode != "cellx")
      workload.Collect();
    const auto start = Clock::now();
    workload.Run(Invocation::Measurement);
    const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
    workload.Validate();
    if (!workload.IsValid()) {
      std::cerr << "sample " << sample << ": " << workload.message() << '\n';
      return 1;
    }
    std::cout << std::setprecision(17) << sample << '\t' << elapsed << '\t' << workload.last()
              << '\t' << workload.count() << '\n';
    if (setup_each || mode == "dynamic")
      workload.Call(1);
    workload.Collect();
  }
  if (!setup_each && mode != "dynamic")
    workload.Call(1);
  return workload.IsValid() ? 0 : 1;
}
