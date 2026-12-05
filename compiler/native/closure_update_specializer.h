#pragma once

#include <expected>
#include <string>
#include <string_view>

namespace llvm {
class Module;
}

namespace vela::compiler::native {

inline constexpr std::string_view kClosureUpdateTargetMetadata = "vela.update.closure";
inline constexpr std::string_view kBorrowedUpdateTargetMetadata = "vela.update.borrowed";

// 只处理调用图已证明的本地 closure；SDK 包装及其增长路径保留原逻辑帧。
std::expected<void, std::string> SpecializeClosureUpdates(llvm::Module& module);

}  // namespace vela::compiler::native
