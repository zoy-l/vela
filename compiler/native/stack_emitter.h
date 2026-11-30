#pragma once

#include <cstdint>
#include <string_view>

#include "compiler/native/native_values.h"

namespace llvm {
class Function;
class Module;
}  // namespace llvm

namespace vela::compiler::native {

enum class NativeStackContext : std::uint8_t { Execution, Host, Callback };

// 调用位置尚未执行函数体；冷桥按原 ABI 转发参数，在新段只执行一次目标入口。
void EmitStackGrowth(llvm::Module& module,
                     llvm::Function& body,
                     Builder& builder,
                     NativeStackContext owner);

// 连同冷桥和新段续延一起复制；跨段后仍进入副本，函数体内的逻辑帧身份保持不变。
llvm::Function* CloneStackEntry(llvm::Function& body, std::string_view suffix);

}  // namespace vela::compiler::native
