#include "compiler/jit/function_compiler.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/Threading.h>

#include "compiler/native/compile_progress.h"

namespace vela::compiler::jit {

std::expected<std::vector<std::unique_ptr<llvm::MemoryBuffer>>, std::string>
FunctionCompiler::CompileBatch(std::span<const std::size_t> functions,
                               std::uint32_t jobs,
                               const native::NativeCompileProgressCallback& progress) {
  using Clock = std::chrono::steady_clock;
  const auto started = Clock::now();
  const auto count = static_cast<std::uint32_t>(functions.size());
  if (progress) {
    progress({.phase = native::NativeCompilePhase::Functions, .total = count});
  }
  using Object = std::expected<std::unique_ptr<llvm::MemoryBuffer>, std::string>;
  std::vector<Object> compiled(count);
  std::mutex reporting;
  std::uint32_t completed = 0;
  const auto compile = [&](std::size_t index) {
    compiled[index] = Compile(functions[index]);
    if (compiled[index] && progress) {
      const std::scoped_lock lock(reporting);
      progress({
          .phase = native::NativeCompilePhase::Functions,
          .completed = ++completed,
          .total = count,
          .elapsed = Clock::now() - started,
      });
    }
  };
  if (jobs == 0) {
    jobs = llvm::heavyweight_hardware_concurrency().compute_thread_count();
  }
  const auto workers = std::min(jobs, count);
  if (workers > 1) {
    llvm::StdThreadPool pool(llvm::hardware_concurrency(workers));
    for (std::size_t index = 0; index < functions.size(); ++index) {
      pool.async(compile, index);
    }
    pool.wait();
  } else {
    for (std::size_t index = 0; index < functions.size(); ++index) {
      compile(index);
    }
  }
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
  objects.reserve(count);
  for (auto& object : compiled) {
    if (!object) {
      return std::unexpected(std::move(object.error()));
    }
    objects.push_back(std::move(*object));
  }
  return objects;
}

}  // namespace vela::compiler::jit
