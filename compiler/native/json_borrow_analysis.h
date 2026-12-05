#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include "base/builtin.h"
#include "base/opcode.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::native {

enum class JsonParseSelection : std::uint8_t { FirstBorrowable, Unique };

template <JsonParseSelection Selection, typename IsParse>
std::optional<std::size_t> FindBorrowableJsonParse(std::span<const ir::Instruction> code,
                                                   const IsParse& is_parse) {
  const auto has_back_edge = [&](std::size_t index) {
    return std::ranges::any_of(code.subspan(index + 1), [&](const auto& instruction) {
      return ir::IsBackJump(instruction, index);
    });
  };
  std::optional<std::size_t> parse;
  for (std::size_t index = 0; index < code.size(); ++index) {
    if (!is_parse(code[index])) {
      continue;
    }
    // 帧只有一个解析 arena，不能在仍借用旧节点时执行下一次解析。
    if constexpr (Selection == JsonParseSelection::FirstBorrowable) {
      if (!has_back_edge(index)) {
        return index;
      }
    } else {
      if (parse) {
        return std::nullopt;
      }
      parse = index;
    }
  }
  return parse && !has_back_edge(*parse) ? parse : std::nullopt;
}

template <typename FindBorrowed, typename Rewrite>
bool CheckJsonBorrow(const ir::Instruction& instruction,
                     const ir::FunctionFlow& flow,
                     std::size_t index,
                     const FindBorrowed& find_borrowed,
                     const Rewrite& rewrite) {
  using Node = std::invoke_result_t<FindBorrowed, ir::RegisterId>::value_type;
  std::optional<std::pair<ir::RegisterId, Node>> source;
  bool multiple = false;
  ir::ForEachUse(instruction, flow.accesses[index], [&](ir::RegisterId reg) {
    if (const auto node = find_borrowed(reg)) {
      multiple = multiple || source.has_value();
      source.emplace(reg, *node);
    }
  });
  if (multiple) {
    return false;
  }
  if (!source) {
    return true;
  }
  const auto [reg, node] = *source;
  if (instruction.opcode == Opcode::Move) {
    return flow.values.OriginDefinition(instruction.dst) == flow.values.OriginDefinition(reg);
  }
  return rewrite(ir::OriginUse{.instruction = index, .reg = reg}, node);
}

struct JsonComparison final {
  Opcode opcode;
  ir::RegisterId left;
  ir::RegisterId right;
};

inline std::optional<JsonComparison> DecodeJsonComparison(const ir::Function& function,
                                                          const ir::RegisterFlow& flow,
                                                          const ir::Instruction& instruction) {
  if (!ir::IsBuiltinCall(instruction, Builtin::DynamicBinary)) {
    return JsonComparison{
        .opcode = instruction.opcode,
        .left = instruction.lhs,
        .right = instruction.rhs,
    };
  }
  const auto origin = flow.OriginDefinition(instruction.lhs);
  if (!origin || function.instructions[*origin].opcode != Opcode::LoadInt) {
    return std::nullopt;
  }
  return JsonComparison{
      .opcode = static_cast<Opcode>(function.instructions[*origin].immediate),
      .left = instruction.lhs + 1,
      .right = instruction.lhs + 2,
  };
}

}  // namespace vela::compiler::native
