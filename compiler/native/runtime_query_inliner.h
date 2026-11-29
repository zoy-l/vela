#pragma once

#include <expected>
#include <string>

namespace llvm {
class Module;
}

namespace vela::compiler::native {

// 借用同一构建的运行时查询实现；只在发布 AOT 模块中导入并内联。
[[nodiscard]] std::expected<void, std::string> ImportRuntimeQueries(llvm::Module& module);

}  // namespace vela::compiler::native
