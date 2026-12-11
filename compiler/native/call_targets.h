#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <tuple>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include <llvm/ADT/STLFunctionalExtras.h>

#include "base/callable.h"
#include "base/native_program_mode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/ir.h"
#include "compiler/native/native_roots.h"

namespace vela::ir {
struct RegisterFlow;
}

namespace vela::compiler::native {

struct CallEdge final {
  std::size_t caller = 0;
  std::size_t callee = 0;
};

// 同一调用图同时决定机器调用边界和代码复用依赖，避免失效规划与 lowering 分歧。
struct NativeCallPlan final {
  std::vector<std::vector<std::size_t>> slot_calls;
  std::vector<std::vector<std::size_t>> dependencies;
  std::vector<std::vector<std::optional<CallableTarget>>> direct_calls;
  using ScalarResult = std::tuple<frontend::TypeDescriptor::Kind, std::string_view, bool>;
  absl::flat_hash_map<ScalarResult, std::vector<CallableTarget>> nullary_targets;
  [[nodiscard]] std::span<const CallableTarget> NullaryTargets(
      const frontend::TypeDescriptor& type) const;
  [[nodiscard]] bool IsEntrySlotRequired(CallEdge edge) const;
};

void ForEachDirectCallee(const ir::Function& function,
                         std::span<const std::optional<CallableTarget>> direct,
                         llvm::function_ref<void(std::size_t)> visit);

NativeCallPlan PlanNativeCalls(const ir::Program& program,
                               NativeCodeTier tier,
                               NativeDebugging debugging = NativeDebugging::Safepoints);

[[nodiscard]] std::vector<std::optional<std::uint32_t>> FindUniqueVirtualTargets(
    const ir::Program& program);

inline constexpr std::size_t kMaximumInlineInstructions = 64;

enum class LeafKind : std::uint8_t { None, Bounded, Guarded, Recursive };

[[nodiscard]] bool CanInlineSmallFunction(const ir::Function& function);
[[nodiscard]] bool CanUseStructLeaf(const ir::Function& function, NativeDebugging debugging);
[[nodiscard]] bool CanInlineBaselineCall(const ir::Function& function,
                                         NativeProgramMode mode,
                                         NativeDebugging debugging);
[[nodiscard]] bool CanUseScalarFieldBody(const ir::Function& function,
                                         NativeProgramMode mode,
                                         NativeDebugging debugging);
[[nodiscard]] bool IsNamedBaselineCall(const ir::Function& callee, NativeProgramMode mode);
[[nodiscard]] bool IsReactiveUpdateWrapper(const ir::Function& function);
[[nodiscard]] LeafKind PlanNonrecursiveLeaf(const ir::Function& function,
                                            NativeDebugging debugging);

using ResolveCallableOrigin =
    llvm::function_ref<std::optional<CallableTarget>(const ir::Instruction&,
                                                     const ir::RegisterFlow&)>;

// 使用单定义来源；封闭 AOT 可供给跨函数的 callable 来源证明。
std::vector<std::optional<CallableTarget>> FindDirectCalls(const ir::Function& function,
                                                           const ir::Program& program,
                                                           ResolveCallableOrigin resolve = {});

}  // namespace vela::compiler::native
