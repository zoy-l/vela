#pragma once

#include <expected>
#include <string>

namespace llvm {
class Module;
}

namespace vela::compiler::native {

inline constexpr char kClosureUpdateTargetMetadata[] = "vela.update.closure";

// 只处理调用图已证明的本地 closure；SDK 包装及其增长路径保留原逻辑帧。
std::expected<void, std::string> SpecializeClosureUpdates(llvm::Module& module);

}  // namespace vela::compiler::native
