#pragma once

#include <expected>
#include <string>

namespace llvm {
class Module;
}

namespace vela::compiler::native {

// 借用同一构建的运行时实现；只在发布 AOT 模块中导入并内联，保留原有副作用和边界。
[[nodiscard]] std::expected<void, std::string> ImportRuntimeHelpers(llvm::Module& module);
void BoundRuntimeHelperInlining(llvm::Module& module);

}  // namespace vela::compiler::native
