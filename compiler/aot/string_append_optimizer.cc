#include "compiler/aot/string_append_optimizer.h"

#include <cstddef>
#include <span>
#include <string>
#include <vector>

#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/register_set.h"

namespace vela::compiler::aot {
namespace {

bool HasEmptyInitializer(std::span<const ir::Instruction> code,
                         std::span<const std::string> strings,
                         const ir::RegisterFlow& flow,
                         const ir::BasicBlock& preheader,
                         std::size_t initial) {
  if (initial < preheader.begin || initial >= preheader.end) {
    return false;
  }
  const auto& move = code[initial];
  if (move.opcode != Opcode::Move) {
    return false;
  }
  const auto literal = flow.OriginDefinition(move.lhs);
  if (!literal || *literal < preheader.begin) {
    return false;
  }
  const auto& origin = code[*literal];
  return origin.opcode == Opcode::LoadString && strings[origin.index].empty();
}

bool IsAppendCandidate(const ir::Function& function,
                       std::span<const std::string> strings,
                       const ir::RegisterFlow& flow,
                       const ir::BasicBlock& preheader,
                       std::span<const ir::RegisterUse> uses,
                       std::size_t index) {
  const auto code = std::span(function.instructions);
  const auto& concat = code[index];
  const auto& writeback = code[index + 1];
  if (writeback.opcode != Opcode::Move || writeback.dst != concat.lhs ||
      writeback.lhs != concat.dst || uses[concat.dst].count != 1) {
    return false;
  }
  const auto& suffix = function.value_types[concat.rhs];
  const auto& prefix = flow.definitions[concat.lhs];
  const auto initial = prefix.first;
  // 两个定义之一是同一块内紧随拼接的回写，另一个必须来自前置块。
  return suffix.kind == frontend::TypeDescriptor::Kind::String && !suffix.nullable &&
         prefix.count == 2 && initial &&
         HasEmptyInitializer(code, strings, flow, preheader, *initial);
}

std::vector<std::size_t> FindLoopConcatSites(std::span<const ir::Instruction> code) {
  bool has_backedge = false;
  std::vector<std::size_t> concat_sites;
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (instruction.opcode == Opcode::StringConcat) {
      concat_sites.push_back(index);
    } else if (instruction.opcode == Opcode::Jump && ir::IsBackJump(instruction, index)) {
      has_backedge = true;
    }
  }
  if (!has_backedge) {
    concat_sites.clear();
  }
  return concat_sites;
}

struct LoopAppendUses final {
  explicit LoopAppendUses(std::size_t registers) : accumulators(registers), counts(registers) {}

  std::vector<std::size_t> sites;
  ir::RegisterSet accumulators;
  std::vector<std::size_t> counts;
};

void ReuseLoopStringStorage(ir::Function& function,
                            const ir::FunctionFlow& flow,
                            const ir::BasicBlock& preheader,
                            std::span<const ir::RegisterUse> uses,
                            std::span<const std::string> strings,
                            std::span<const std::size_t> concat_sites,
                            std::size_t begin,
                            std::size_t end,
                            LoopAppendUses& candidates) {
  auto& code = function.instructions;
  for (const auto position : concat_sites) {
    if (IsAppendCandidate(function, strings, flow.values, preheader, uses, position)) {
      candidates.sites.push_back(position);
      candidates.accumulators.Insert(code[position].lhs);
    }
  }
  if (candidates.sites.empty()) {
    return;
  }
  // 只有拼接本身读取累加器时，回边可以复用存储。
  for (auto position = begin; position < end; ++position) {
    ir::ForEachUse(code[position], flow.accesses[position], [&](ir::RegisterId reg) {
      if (candidates.accumulators.Has(reg)) {
        ++candidates.counts[reg];
      }
    });
  }
  for (const auto position : candidates.sites) {
    auto& instruction = code[position];
    const auto reg = instruction.lhs;
    auto& count = candidates.counts[reg];
    if (count == 1) {
      instruction.opcode = Opcode::AppendPrivateString;
    }
    candidates.accumulators.Erase(reg);
    count = 0;
  }
  candidates.sites.clear();
}

void ReuseFunctionStringStorage(ir::Function& function,
                                std::span<const ir::Function> functions,
                                std::span<const std::string> strings) {
  if (!ir::CanAnalyzeSynchronousFunction(function)) {
    return;
  }
  const auto& code = function.instructions;
  const auto concat_sites = FindLoopConcatSites(code);
  if (concat_sites.empty()) {
    return;
  }
  const auto flow = ir::AnalyzeFunctionFlow(function, functions);
  const auto uses = ir::FindRegisterUses(function, flow.accesses);
  const auto& blocks = flow.graph.blocks;
  LoopAppendUses candidates(function.register_count);
  auto next_concat = concat_sites.begin();
  for (std::size_t index = 1; index < blocks.size() && next_concat != concat_sites.end(); ++index) {
    const auto& header = blocks[index - 1];
    const auto& latch = blocks[index];
    const auto backedge = latch.end - 1;
    while (next_concat != concat_sites.end() && *next_concat < latch.begin) {
      ++next_concat;
    }
    const auto first_concat = next_concat;
    while (next_concat != concat_sites.end() && *next_concat < backedge) {
      ++next_concat;
    }
    const auto& jump = code[backedge];
    if (first_concat == next_concat || jump.opcode != Opcode::Jump || jump.index != header.begin ||
        code[header.end - 1].opcode != Opcode::JumpIfFalse) {
      continue;
    }
    const auto preheader_index =
        ir::FindSingleEntryLoopPreheader(flow.graph, header.begin, backedge);
    if (!preheader_index) {
      continue;
    }
    ReuseLoopStringStorage(function, flow, blocks[*preheader_index], uses, strings,
                           std::span(first_concat, next_concat), header.begin, latch.end,
                           candidates);
  }
}

}  // namespace

void ReusePrivateStringStorage(ir::Program& program) {
  for (auto& function : program.functions) {
    ReuseFunctionStringStorage(function, program.functions, program.strings);
  }
}

}  // namespace vela::compiler::aot
