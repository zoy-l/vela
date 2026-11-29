#pragma once

#include <cstdint>
#include <optional>

namespace llvm {
class AssumptionCache;
class CondBrInst;
class DominatorTree;
class Loop;
class PHINode;
}

namespace vela::compiler::native {

struct StridedBounds final {
  std::uint64_t stride;
  unsigned ready_edge;
};

// 分析不可变长度或常量约束的单调无符号上界；证明依赖当前控制流和存储契约。
std::optional<StridedBounds> AnalyzeStridedBounds(llvm::CondBrInst& branch,
                                                  llvm::PHINode& index,
                                                  const llvm::Loop& loop,
                                                  llvm::AssumptionCache& assumptions,
                                                  llvm::DominatorTree& dominators);

}  // namespace vela::compiler::native
