#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "compiler/frontend/diagnostic.h"
#include "compiler/ir/ir.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/compile_progress.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/native_roots.h"

namespace vela::compiler::aot {

enum class NativeEntryMode : std::uint8_t { Library, Executable };

struct NativeOptions final {
  std::string module_name = "vela_aot";
  // None 保留生成阶段的 LLVM IR，供布局和失败边检查；发布命令固定使用 Release。
  NativeOptimization optimization = NativeOptimization::Release;
  std::vector<std::string> exports;
  NativeEntryMode entry_mode = NativeEntryMode::Library;
  bool preserve_ir = false;
  native::EscapeOptimization escape = native::EscapeOptimization::Enabled;
  NativeCodePlacement placement = NativeCodePlacement::Linked;
  // 0 按 IR 工作量和物理核心数选择并行度，1 显式选择单任务。
  std::uint32_t jobs = 0;
  native::NativeCompileProgressCallback progress = nullptr;
};

struct NativeExport final {
  std::string name;
  std::string symbol;
  std::uint32_t function = 0;
};

struct NativeCompileTimings final {
  std::chrono::nanoseconds preparation{};
  std::chrono::nanoseconds generation{};
  std::chrono::nanoseconds optimization{};
  std::chrono::nanoseconds emission{};
};

struct NativeArtifact final {
  std::vector<std::byte> object;
  std::string llvm_ir;
  std::string target;
  std::vector<NativeExport> exports;
  std::string image_symbol;
  std::string header;
  std::string instantiate_symbol;
  NativeOptimization optimization = NativeOptimization::Release;
  ir::Program program;
  std::vector<native::NativeFunctionMetrics> function_metrics;
  NativeCompileTimings timings;
};

[[nodiscard]] std::string NativeToolchainBuildIdentity(NativeOptimization optimization);

[[nodiscard]] std::expected<NativeArtifact, frontend::Diagnostics> Compile(
    ir::Program program,
    const NativeOptions& options = {});

}  // namespace vela::compiler::aot
