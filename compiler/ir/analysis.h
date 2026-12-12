#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/member.h"
#include "base/opcode.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/register_set.h"

namespace vela::ir {

enum class Operand : std::uint8_t { Destination, Left, Right };

struct RegisterAccess final {
  bool defines_value = false;
  std::array<Operand, 3> uses = {};
  std::uint8_t use_count = 0;
  std::uint32_t argument_count = 0;
};

struct InstructionEffects final {
  bool may_fail = false;
  // 成功路径上的托管分配；失败封套的分配由 may_fail 单独覆盖。
  bool may_allocate = false;
  // 挂起当前激活帧；创建 Future 或注册回调本身不挂起调用者。
  bool may_suspend = false;
  bool reads_state = false;
  bool writes_state = false;
  bool changes_control = false;

  [[nodiscard]] bool MayCollectOnSuccess() const noexcept { return may_allocate; }
  [[nodiscard]] bool MayCollect() const noexcept { return may_fail || MayCollectOnSuccess(); }
  [[nodiscard]] bool IsRemovable() const noexcept {
    return !MayCollect() && !writes_state && !changes_control;
  }
};

// 普通控制流分析不跨宿主实现、异步挂起或异常处理边。
[[nodiscard]] bool CanAnalyzeSynchronousFunction(const Function& function);
[[nodiscard]] bool IsBuiltinForwardingWrapper(const Function& function, Builtin builtin);
[[nodiscard]] bool IsTrivialConstructor(const Function& function);
[[nodiscard]] bool IsNullaryFunctionCall(const Function& function, const Instruction& instruction);

[[nodiscard]] inline bool IsBackJump(const Instruction& instruction, std::size_t index) {
  return IsJumpOpcode(instruction.opcode) && instruction.index <= index;
}

[[nodiscard]] inline bool IsBuiltinCall(const Instruction& instruction, Builtin builtin) {
  return instruction.opcode == Opcode::BuiltinCall &&
         instruction.index == static_cast<std::uint32_t>(builtin);
}

// 只读集合查询同步借用结构体字段，不经过擦除值的装箱边界。
[[nodiscard]] bool HasBorrowedCollectionKey(const Function& function,
                                            const Instruction& instruction);
[[nodiscard]] bool HasInlineArraySearchKey(const Function& function,
                                           const Instruction& instruction);

enum class ClassFunctionKind : std::uint8_t { Constructor, Entry, VirtualEntry, FieldInitializer };

// 只枚举实际函数编号；虚方法 callable 的 function 字段是 selector，不是函数目标。
template <typename Visitor>
void ForEachClassFunction(const Class& type, const Visitor& visitor) {
  const auto visit = [&](std::uint32_t target, ClassFunctionKind kind) {
    if (target != kInvalidFunctionTarget) {
      visitor(target, kind);
    }
  };
  visit(type.constructor, ClassFunctionKind::Constructor);
  if (type.callable && type.callable->mode != CallableMode::VirtualMethod) {
    visit(type.callable->function, ClassFunctionKind::Entry);
  }
  for (const auto target : type.dispatch_targets) {
    visit(target, ClassFunctionKind::VirtualEntry);
  }
  for (const auto& field : type.fields) {
    visit(field.initializer, ClassFunctionKind::FieldInitializer);
  }
}

template <typename Visitor>
void ForEachPropertyFunction(const MemberDefinition& member, const Visitor& visitor) {
  if (member.kind != MemberKind::Property) {
    return;
  }
  if (member.target != kInvalidFunctionTarget) {
    visitor(member.target);
  }
  if (member.setter) {
    visitor(*member.setter);
  }
}

[[nodiscard]] InstructionEffects AnalyzeEffects(const Function& function,
                                                const Instruction& instruction);
[[nodiscard]] InstructionEffects AnalyzeEffects(const Function& function,
                                                const Instruction& instruction,
                                                const RegisterAccess& access);
void RemapJumpTargets(Function& function, std::span<const std::uint32_t> targets);

// rewrite 按旧指令位置追加输出，跳转和 handler 的目标仍使用旧编号。
template <class Rewrite>
void RewriteInstructions(Function& function, const Rewrite& rewrite) {
  auto original = std::exchange(function.instructions, {});
  auto& code = function.instructions;
  code.reserve(original.size());
  std::vector<std::uint32_t> targets(original.size() + 1);
  for (std::size_t index = 0; index < original.size(); ++index) {
    targets[index] = static_cast<std::uint32_t>(code.size());
    rewrite(index, original[index], code);
  }
  targets.back() = static_cast<std::uint32_t>(code.size());
  RemapJumpTargets(function, targets);
}

[[nodiscard]] RegisterAccess AnalyzeRegisters(const Instruction& instruction,
                                              std::span<const Function> functions);
// 非零 immediate 是展开后的整数批次窗口宽度，含接收者和 splice 边界。
[[nodiscard]] bool IsIntegerArrayBatch(const Instruction& instruction);
// 直接 Call 的实参数量属于目标函数；这里只读取指令中编码的调用窗口。
[[nodiscard]] std::uint32_t CallArgumentCount(const Instruction& instruction);
[[nodiscard]] std::vector<RegisterAccess> AnalyzeRegisterAccesses(
    const Function& function,
    std::span<const Function> functions);

struct RegisterDefinition final {
  std::size_t count = 0;
  std::optional<std::size_t> first;
  std::optional<std::size_t> last;
};

// 参数自带一个入口定义；first/last 只记录指令定义，避免把覆写参数误作单定义值。
[[nodiscard]] std::vector<RegisterDefinition> FindRegisterDefinitions(
    const Function& function,
    std::span<const RegisterAccess> accesses);

struct RegisterUse final {
  std::size_t count = 0;
  std::size_t last_instruction = 0;
};

[[nodiscard]] std::vector<RegisterUse> FindRegisterUses(const Function& function,
                                                        std::span<const RegisterAccess> accesses);

struct RegisterFlow final {
  std::vector<RegisterDefinition> definitions;
  // 单定义 Move 链归并到同一来源；覆写和无入口来源的环不产生 origin。
  std::vector<std::optional<RegisterId>> origins;

  [[nodiscard]] std::optional<std::size_t> OriginDefinition(RegisterId reg) const;
};
[[nodiscard]] RegisterFlow AnalyzeRegisterFlow(const Function& function,
                                               std::span<const RegisterAccess> accesses);
[[nodiscard]] bool IsNullaryDoubleParameterForwarder(const Function& function);
[[nodiscard]] RegisterId ReadOperand(const Instruction& instruction, Operand operand);
void WriteOperand(Instruction& instruction, Operand operand, RegisterId value);

template <typename Visitor>
void ForEachDefinition(const Instruction& instruction,
                       const RegisterAccess& access,
                       const Visitor& visitor) {
  if (access.defines_value) {
    visitor(instruction.dst);
  }
  if (instruction.struct_receiver &&
      instruction.struct_receiver->kind == StructReceiver::Kind::Local) {
    visitor(instruction.struct_receiver->receiver);
  }
}

template <typename Visitor>
void ForEachUse(const Instruction& instruction,
                const RegisterAccess& access,
                const Visitor& visitor) {
  for (const auto operand : std::span(access.uses).first(access.use_count)) {
    visitor(ReadOperand(instruction, operand));
  }
  for (std::uint32_t index = 0; index < access.argument_count; ++index) {
    visitor(instruction.lhs + index);
  }
  if (instruction.struct_receiver) {
    const auto& place = *instruction.struct_receiver;
    if (place.kind != StructReceiver::Kind::Global) {
      visitor(place.receiver);
    }
    if (place.kind == StructReceiver::Kind::Index) {
      visitor(place.index);
    }
  }
}

struct BasicBlock final {
  std::size_t begin = 0;
  std::size_t end = 0;
  std::vector<std::size_t> successors;
  std::size_t normal_successor_count = 0;
  std::vector<std::size_t> predecessors;

  [[nodiscard]] std::span<const std::size_t> NormalSuccessors() const {
    return std::span(successors).first(normal_successor_count);
  }
};

struct FlowGraph final {
  std::vector<BasicBlock> blocks;
  std::vector<std::size_t> instruction_blocks;
};

struct FunctionFlow final {
  std::vector<RegisterAccess> accesses;
  RegisterFlow values;
  FlowGraph graph;
};

struct OriginUse final {
  std::size_t instruction;
  RegisterId reg;
};

[[nodiscard]] std::vector<std::vector<OriginUse>> FindOriginUses(const Function& function,
                                                                 const FunctionFlow& flow);

struct BlockLiveness final {
  RegisterSet live_in;
  RegisterSet live_out;
};

[[nodiscard]] FlowGraph BuildFlowGraph(const Function& function);
[[nodiscard]] FunctionFlow AnalyzeFunctionFlow(const Function& function,
                                               std::span<const Function> functions);
// 区间内只有一个从紧邻前置块进入的入口，且回边回到首个基本块。
[[nodiscard]] std::optional<std::size_t> FindSingleEntryLoopPreheader(const FlowGraph& graph,
                                                                      std::size_t header,
                                                                      std::size_t backedge);
// 条件块紧邻唯一的循环体块，JumpIfFalse 正好跳过回边。
[[nodiscard]] std::optional<std::size_t> FindTwoBlockLoopPreheader(
    std::span<const Instruction> code,
    const FlowGraph& graph,
    std::size_t latch);
[[nodiscard]] std::vector<std::uint8_t> FindReachableBlocks(const FlowGraph& graph);
[[nodiscard]] std::vector<BlockLiveness> AnalyzeLiveness(
    const Function& function,
    const FlowGraph& graph,
    std::span<const Function> functions,
    std::span<const std::vector<RegisterId>> required = {},
    std::span<const RegisterId> uniform_required = {});
[[nodiscard]] std::vector<BlockLiveness> AnalyzeBlockLiveness(
    const Function& function,
    const FlowGraph& graph,
    std::span<const RegisterAccess> accesses,
    std::span<const InstructionEffects> effects = {},
    std::span<const std::vector<RegisterId>> required = {},
    std::span<const RegisterId> uniform_required = {});
[[nodiscard]] std::vector<std::uint8_t> AnalyzeNecessaryLiveness(
    const Function& function,
    const FlowGraph& graph,
    std::span<const Function> functions);
struct LivenessRequirements final {
  std::span<const RegisterId> at_instruction;
  std::span<const RegisterId> uniform;
};

// 成功边上的定义覆盖旧值，异常边上的定义不生效；两个后端共用此传递规则。
void TransferLiveness(const Function& function,
                      const FlowGraph& graph,
                      std::span<const BlockLiveness> blocks,
                      const Instruction& instruction,
                      const RegisterAccess& access,
                      RegisterSet& live,
                      LivenessRequirements requirements = {},
                      const InstructionEffects* effects = nullptr);
void CompactInstructions(Function& function,
                         std::span<const std::uint8_t> keep,
                         std::vector<std::size_t>* origins = nullptr);

}  // namespace vela::ir
