#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string_view>

namespace vela::compiler::native {

enum class NativeCompilePhase : std::uint8_t {
  Preparation,
  Generation,
  Optimization,
  Partitioning,
  Partitions,
  Merging,
  Emission,
  Functions,
  Linking,
};

std::string_view NativeCompilePhaseName(NativeCompilePhase phase);

struct NativeCompileProgress final {
  NativeCompilePhase phase = NativeCompilePhase::Preparation;
  std::uint32_t completed = 0;
  std::uint32_t total = 1;
  std::chrono::nanoseconds elapsed{};
};

// 回调可来自编译线程或工作线程，通知始终串行；调用期间禁止重入本次编译。
using NativeCompileProgressCallback = std::function<void(const NativeCompileProgress&)>;

}  // namespace vela::compiler::native
