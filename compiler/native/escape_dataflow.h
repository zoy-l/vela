#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/escape_analysis.h"
namespace vela::compiler::native::internal {
inline constexpr std::size_t kMaximumStateCells = std::size_t{1024} * 1024;
struct Provenance final {
  std::uint64_t objects = 0;
  bool other = true;
  bool initialized = false;
  bool operator==(const Provenance&) const = default;
};
// 只用于分析已证明 objects 含有单个分配标记的位置。
inline std::size_t SingleObjectIndex(const Provenance& value) {
  return static_cast<std::size_t>(std::countr_zero(value.objects));
}
using State = std::vector<Provenance>;
struct BlockState final {
  State values;
  bool reached = false;
};
std::uint64_t MayHeap(const State& state);
std::uint64_t MustHeap(const State& state);
bool IsVirtual(const EscapePlan& plan, std::size_t object);
// roots 与 materialized 必须互斥。跳过已物化的子对象，保留非虚拟分配作为叶节点。
std::uint64_t Reachable(const EscapePlan& plan,
                        const State& state,
                        std::uint64_t roots,
                        std::uint64_t materialized = 0);
std::optional<std::size_t> Object(const Provenance& value);
std::optional<std::size_t> ScalarObject(const EscapePlan& plan, const Provenance& value);
struct VirtualFieldAccess final {
  std::size_t allocation;
  ir::FieldId field;
};
std::vector<std::optional<ir::FieldId>> CaptureFields(const ir::Class& type);
std::optional<VirtualFieldAccess> VirtualField(const EscapePlan& plan,
                                               const ir::Instruction& instruction,
                                               const State& values);
std::optional<bool> TestVirtualType(const ir::Program& program,
                                    const AllocationSite& allocation,
                                    std::uint32_t type_index);
bool NeedsHeap(const EscapePlan& plan,
               const ir::Program& program,
               const ir::Instruction& instruction,
               const State& values);
struct BorrowedObject final {
  BorrowedObject(std::size_t allocation_index,
                 const BorrowedLayout& borrowed_layout,
                 std::optional<std::uint32_t> callback)
      : allocation(allocation_index), layout(&borrowed_layout), update_callback(callback) {}
  std::size_t allocation;
  const BorrowedLayout* layout;
  std::optional<std::uint32_t> update_callback;
};
std::optional<BorrowedObject> BorrowedReceiver(const EscapePlan& plan,
                                               const ir::Program& program,
                                               const ir::Instruction& instruction,
                                               const State& values);
void Transfer(const ir::Instruction& instruction,
              const ir::RegisterAccess& access,
              std::optional<std::size_t> allocation,
              const EscapePlan& plan,
              const ir::Program& program,
              State& values);
std::vector<BlockState> Solve(const ir::Function& function,
                              const ir::Program& program,
                              const ir::FlowGraph& graph,
                              std::span<const ir::RegisterAccess> accesses,
                              std::span<const std::optional<std::size_t>> allocations,
                              const EscapePlan& plan,
                              std::size_t state_size,
                              State entry = {});
void RewriteEscapes(EscapePlan& plan,
                    const ir::Program& program,
                    std::span<const ir::RegisterAccess> accesses,
                    std::span<const std::vector<ir::RegisterId>> live,
                    const ir::FlowGraph& graph,
                    std::span<const BlockState> blocks,
                    std::span<const std::optional<std::size_t>> allocations);
}  // namespace vela::compiler::native::internal
