#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <string>

#include <llvm/ADT/STLFunctionalExtras.h>

#include "compiler/native/compile_progress.h"

namespace llvm {
class Module;
}  // namespace llvm

namespace vela::compiler::native {

void RemoveDeadGlobals(llvm::Module& module);

// 分区独占 LLVM context；全部成功后按固定顺序合并，恢复原模块的符号可见性。
[[nodiscard]] std::expected<void, std::string> OptimizeModulePartitions(
    std::unique_ptr<llvm::Module>& module,
    std::uint32_t jobs,
    llvm::function_ref<std::expected<void, std::string>(llvm::Module&)> optimize,
    const NativeCompileProgressCallback& progress = {});

}  // namespace vela::compiler::native
