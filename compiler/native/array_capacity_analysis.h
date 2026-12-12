#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::native {

struct ReservedArrayCopy final {
  std::size_t backedge = 0;
  ir::RegisterId counter = 0;
  ir::RegisterId bound = 0;
  ir::RegisterId destination = 0;
  ir::RegisterId source = 0;
  std::optional<std::uint32_t> source_global;
  std::uint32_t array_type = ir::kInvalidArrayType;
};

struct IntegerArraySum final {
  std::size_t backedge;
  ir::RegisterId counter;
  ir::RegisterId bound;
  ir::RegisterId array;
  ir::RegisterId accumulator;
  std::uint32_t array_type;
};

// 索引权重为 i + 1。项来自两个整数内联字段之和或缩放后的 double 截断值。
struct WeightedArraySum final {
  std::size_t backedge = 0;
  ir::RegisterId array = 0;
  ir::RegisterId counter = 0;
  ir::RegisterId accumulator = 0;
  std::optional<double> scale;
};

[[nodiscard]] std::vector<WeightedArraySum> FindWeightedArraySums(const ir::Function& function,
                                                                  const ir::Program& program);

// 空局部数组的 reserve 支配计数循环，且每轮至多一次 push、没有别名逃逸。
[[nodiscard]] std::vector<std::uint8_t> FindReservedArrayPushes(
    const ir::Function& function,
    std::span<const ir::RegisterAccess> accesses,
    std::span<const std::uint8_t> initialized_globals = {},
    std::vector<ReservedArrayCopy>* copies = nullptr,
    std::vector<IntegerArraySum>* sums = nullptr);

}  // namespace vela::compiler::native
