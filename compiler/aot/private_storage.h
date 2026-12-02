#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "base/opcode.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::aot {

// 消费点完成改写后才能删除分配。调用者在同一候选中记录删除与改写，失败时丢弃候选。
template <typename Remove, typename CheckWrite>
bool CheckPrivateStorage(const ir::Function& function,
                         const ir::FunctionFlow& flow,
                         std::size_t definition,
                         std::span<const ir::OriginUse> uses,
                         ir::OriginUse consumer,
                         const Remove& remove,
                         const CheckWrite& check_write) {
  const auto& blocks = flow.graph.instruction_blocks;
  const auto block = blocks[consumer.instruction];
  if (definition >= consumer.instruction || blocks[definition] != block) {
    return false;
  }
  remove(definition);
  return std::ranges::all_of(uses, [&](const auto& use) {
    const auto index = use.instruction;
    if (index == consumer.instruction && use.reg == consumer.reg) {
      return true;
    }
    if (index <= definition || index >= consumer.instruction || blocks[index] != block) {
      return false;
    }
    const auto& instruction = function.instructions[index];
    if (instruction.opcode == Opcode::Move) {
      if (flow.values.OriginDefinition(instruction.dst) != definition) {
        return false;
      }
    } else if (!check_write(instruction, use)) {
      return false;
    }
    remove(index);
    return true;
  });
}

inline std::optional<std::int64_t> PrivateArraySlot(const ir::Function& function,
                                                    const ir::RegisterFlow& flow,
                                                    const ir::Instruction& store,
                                                    ir::RegisterId used) {
  if (store.opcode != Opcode::SetIndex || store.dst != used) {
    return std::nullopt;
  }
  const auto position = flow.OriginDefinition(store.lhs);
  if (!position || function.instructions[*position].opcode != Opcode::LoadInt) {
    return std::nullopt;
  }
  return function.instructions[*position].immediate;
}

}  // namespace vela::compiler::aot
