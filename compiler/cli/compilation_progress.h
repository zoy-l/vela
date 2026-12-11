#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <mutex>
#include <string_view>
#include <thread>

#include "compiler/frontend/modules/source_progress.h"

namespace vela::tooling {

enum class CompilationKind : std::uint8_t { Aot, Jit };
enum class CompilationProgressOutput : std::uint8_t { Plain, Interactive };
enum class CompilationProgressStatus : std::uint8_t { Succeeded, Failed };

// 只借用错误流；源码逐文件输出，调用者在整体编译结束时显式报告成功或失败。
class CompilationProgressDisplay final {
 public:
  CompilationProgressDisplay(std::ostream& output, CompilationKind kind);
  CompilationProgressDisplay(std::ostream& output,
                             CompilationKind kind,
                             CompilationProgressOutput mode);
  ~CompilationProgressDisplay();
  CompilationProgressDisplay(const CompilationProgressDisplay&) = delete;
  CompilationProgressDisplay& operator=(const CompilationProgressDisplay&) = delete;
  CompilationProgressDisplay(CompilationProgressDisplay&&) = delete;
  CompilationProgressDisplay& operator=(CompilationProgressDisplay&&) = delete;

  void Report(const frontend::SourceProgress& progress);
  void Finish(CompilationProgressStatus status);

 private:
  void Animate();
  void WriteStatus();
  void Clear();

  std::ostream& output_;
  CompilationProgressOutput mode_;
  std::string_view label_;
  std::filesystem::path directory_;
  std::chrono::steady_clock::time_point started_ = std::chrono::steady_clock::now();
  std::mutex mutex_;
  std::condition_variable changed_;
  bool active_ = true;
  std::size_t width_ = 0;
  std::size_t frame_ = 0;
  std::size_t completed_ = 0;
  std::size_t total_ = 1;
  std::jthread animation_;
};

}  // namespace vela::tooling
