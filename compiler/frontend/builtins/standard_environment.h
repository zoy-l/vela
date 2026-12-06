#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"

namespace vela::frontend {

inline constexpr std::string_view kStandardSourcePrefix = "builtin:";
inline constexpr std::string_view kErrorSourceName = "builtin:Error";

[[nodiscard]] constexpr bool IsStandardSourcePath(std::string_view path) noexcept {
  return path.starts_with(kStandardSourcePrefix);
}

[[nodiscard]] bool IsStandardName(std::string_view name) noexcept;
[[nodiscard]] std::vector<std::string> CollectStandardNames(std::span<const Token> tokens);
// 声明按源码标识符需要加入；用户模块无需导入，也不能覆盖这些全局名称。
[[nodiscard]] Diagnostics AddStandardEnvironment(Program& program);
[[nodiscard]] bool IsStandardTypeNamespace(const Program& program, const Class& declaration);

}  // namespace vela::frontend
