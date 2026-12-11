#include "compiler/native/array_capacity_analysis.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "base/builtin.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::native {
namespace {

struct CapacityLoop final {
  std::size_t header;
  std::size_t latch;
  std::size_t step_begin;
  std::size_t preheader_block;
  ir::RegisterId bound;
};

bool HasIntegerSumBody(std::span<const ir::Instruction> code,
                       std::size_t header,
                       std::size_t latch) {
  constexpr std::size_t kSumLoopInstructions = 8;
  if (header >= latch || latch - header != kSumLoopInstructions) {
    return false;
  }
  const auto& read = code[header + 2];
  const auto& add = code[header + 3];
  const auto& update = code[header + 4];
  const auto counter = code[header].lhs;
  const auto accumulator = update.dst;
  return read.opcode == Opcode::GetIndex && read.rhs == counter &&
         read.array_type != ir::kInvalidArrayType && add.opcode == Opcode::AddInt &&
         update.opcode == Opcode::Move && update.lhs == add.dst && accumulator != counter &&
         ((add.lhs == accumulator && add.rhs == read.dst) ||
          (add.rhs == accumulator && add.lhs == read.dst));
}

class CapacityAnalysis final {
 public:
  CapacityAnalysis(const ir::Function& function,
                   std::span<const ir::RegisterAccess> accesses,
                   std::span<const std::uint8_t> initialized_globals)
      : function_(&function),
        graph_(ir::BuildFlowGraph(function)),
        accesses_(accesses),
        initialized_globals_(initialized_globals),
        register_flow_(ir::AnalyzeRegisterFlow(function, accesses_)),
        uses_(ir::FindRegisterUses(function, accesses_)) {}

  [[nodiscard]] std::vector<std::uint8_t> Run(std::vector<ReservedArrayCopy>* copies,
                                              std::vector<IntegerArraySum>* sums) const {
    std::vector<std::uint8_t> result(function_->instructions.size());
    for (std::size_t latch = 1; latch < result.size(); ++latch) {
      const auto loop = MatchLoop(latch);
      if (!loop) {
        continue;
      }
      if (sums != nullptr) {
        if (const auto sum = MatchSum(*loop)) {
          sums->push_back(*sum);
        }
      }
      const auto push = FindPush(*loop);
      if (push && HasReservedCapacity(*loop, *push)) {
        result[*push] = 1;
        if (copies != nullptr) {
          if (const auto copy = MatchCopy(*loop, *push)) {
            copies->push_back(*copy);
          }
        }
      }
    }
    return result;
  }

 private:
  [[nodiscard]] const ir::Instruction* Definition(ir::RegisterId reg) const {
    const auto position = register_flow_.OriginDefinition(reg);
    return position ? &function_->instructions[*position] : nullptr;
  }

  [[nodiscard]] std::optional<CapacityLoop> MatchLoop(std::size_t latch) const {
    const auto& code = function_->instructions;
    const auto& jump = code[latch];
    const auto header = jump.index;
    if (jump.opcode != Opcode::Jump || header == 0 || header + 1 >= latch ||
        code[header].opcode != Opcode::LessInt || code[header + 1].opcode != Opcode::JumpIfFalse ||
        code[header + 1].lhs != code[header].dst || code[header + 1].index <= latch) {
      return std::nullopt;
    }
    const auto counter = code[header].lhs;
    const auto bound_register = code[header].rhs;
    const auto bound = register_flow_.origins[bound_register];
    const auto& definitions = register_flow_.definitions[counter];
    const auto& step = code[latch - 1];
    if (!bound || definitions.count != 2 || !definitions.first || *definitions.first >= header ||
        code[*definitions.first].opcode != Opcode::LoadInt ||
        code[*definitions.first].immediate != 0 || step.opcode != Opcode::Move ||
        step.dst != counter || definitions.last != latch - 1) {
      return std::nullopt;
    }
    const auto& bound_definitions = register_flow_.definitions[*bound];
    const auto increment_register = step.lhs;
    const auto* increment = Definition(increment_register);
    if ((bound_definitions.first && *bound_definitions.first >= header) || increment == nullptr ||
        increment->opcode != Opcode::AddInt || increment->lhs != counter) {
      return std::nullopt;
    }
    const auto* increment_amount = Definition(increment->rhs);
    if (increment_amount == nullptr || increment_amount->opcode != Opcode::LoadInt ||
        increment_amount->immediate != 1) {
      return std::nullopt;
    }
    const auto increment_position = static_cast<std::size_t>(increment - code.data());
    if (increment_position != latch - 2) {
      return std::nullopt;
    }
    const auto increment_amount_position = static_cast<std::size_t>(increment_amount - code.data());
    const auto preheader = ir::FindSingleEntryLoopPreheader(graph_, header, latch);
    if (!preheader || graph_.instruction_blocks[*definitions.first] != *preheader) {
      return std::nullopt;
    }
    return CapacityLoop{
        .header = header,
        .latch = latch,
        .step_begin = std::min(increment_position, increment_amount_position),
        .preheader_block = *preheader,
        .bound = *bound,
    };
  }

  [[nodiscard]] std::optional<std::size_t> FindPush(const CapacityLoop& loop) const {
    const auto& code = function_->instructions;
    std::optional<std::size_t> push;
    for (auto index = loop.header + 2; index < loop.latch; ++index) {
      const auto& instruction = code[index];
      if (ir::IsBuiltinCall(instruction, Builtin::ArrayPush)) {
        if (push) {
          return std::nullopt;
        }
        push = index;
        continue;
      }
      if (instruction.opcode == Opcode::GetGlobal && !initialized_globals_.empty() &&
          initialized_globals_[index] != 0) {
        continue;
      }
      const auto effects = ir::AnalyzeEffects(*function_, instruction);
      if (effects.MayCollectOnSuccess() || effects.writes_state ||
          (effects.changes_control &&
           (!IsJumpOpcode(instruction.opcode) || ir::IsBackJump(instruction, index) ||
            (instruction.index > loop.step_begin && instruction.index <= loop.latch)))) {
        return std::nullopt;
      }
    }
    return push;
  }

  [[nodiscard]] bool HasReservedCapacity(const CapacityLoop& loop, std::size_t push) const {
    const auto& code = function_->instructions;
    const auto reg = code[push].lhs;
    const auto array = register_flow_.origins[reg];
    const auto* allocation = Definition(reg);
    if (!array || allocation == nullptr) {
      return false;
    }
    const auto reserved_allocation = allocation->opcode == Opcode::NewReservedArray;
    if (!reserved_allocation &&
        (allocation->opcode != Opcode::NewArray || allocation->immediate != 0)) {
      return false;
    }
    const auto allocation_position = static_cast<std::size_t>(allocation - code.data());
    if (graph_.instruction_blocks[allocation_position] != loop.preheader_block) {
      return false;
    }
    bool reserved = reserved_allocation && register_flow_.origins[allocation->lhs] == loop.bound;
    for (auto index = allocation_position + 1; index < loop.header; ++index) {
      const auto& instruction = code[index];
      const auto reserve = ir::IsBuiltinCall(instruction, Builtin::ArrayReserve) &&
                           register_flow_.origins[instruction.lhs] == array;
      reserved = reserved || (reserve && register_flow_.origins[instruction.lhs + 1] == loop.bound);
      const auto effects = ir::AnalyzeEffects(*function_, instruction);
      // 全局初始化器没有接收这个新数组。只要局部别名尚未发布，它不能改变数组长度。
      if (!reserve && instruction.opcode != Opcode::GetGlobal &&
          (effects.MayCollectOnSuccess() || effects.writes_state)) {
        return false;
      }
      bool escaped = false;
      const auto local_alias = instruction.opcode == Opcode::Move &&
                               register_flow_.definitions[instruction.dst].count == 1;
      ir::ForEachUse(instruction, accesses_[index], [&](ir::RegisterId used) {
        escaped = escaped || (register_flow_.origins[used] == array && !local_alias && !reserve);
      });
      if (escaped) {
        return false;
      }
    }
    return reserved;
  }

  [[nodiscard]] std::optional<ReservedArrayCopy> MatchCopy(const CapacityLoop& loop,
                                                           std::size_t push) const {
    const auto& code = function_->instructions;
    const auto& append = code[push];
    const auto& input_type = function_->value_types[append.lhs + 1];
    const auto element = register_flow_.OriginDefinition(append.lhs + 1);
    const auto counter = code[loop.header].lhs;
    using Kind = frontend::TypeDescriptor::Kind;
    if (loop.step_begin + 3 != loop.latch || append.array_type == ir::kInvalidArrayType ||
        input_type.kind != Kind::Int || input_type.nullable || !element ||
        *element < loop.header + 2 || *element >= push) {
      return std::nullopt;
    }
    const auto& load = code[*element];
    const auto source = register_flow_.origins[load.lhs];
    const auto destination = register_flow_.origins[append.lhs];
    if (load.opcode != Opcode::GetIndex || load.rhs != counter ||
        load.array_type != append.array_type || !source || !destination || source == destination) {
      return std::nullopt;
    }
    const auto& source_type = function_->value_types[*source];
    if (source_type.kind != Kind::Array || source_type.nullable) {
      return std::nullopt;
    }
    const auto source_definition = register_flow_.OriginDefinition(*source);
    std::optional<std::uint32_t> source_global;
    if (source_definition && *source_definition >= loop.header) {
      const auto& global = code[*source_definition];
      if (global.opcode != Opcode::GetGlobal || *source_definition >= *element ||
          initialized_globals_.empty() || initialized_globals_[*source_definition] == 0) {
        return std::nullopt;
      }
      source_global = global.index;
    }
    for (auto position = loop.header + 2; position < loop.step_begin; ++position) {
      if (position != *element && position != push && position != source_definition &&
          code[position].opcode != Opcode::Move) {
        return std::nullopt;
      }
    }
    if (!HasOnlyLoopLocalWrites(loop, counter)) {
      return std::nullopt;
    }
    return ReservedArrayCopy{
        .backedge = loop.latch,
        .counter = counter,
        .bound = loop.bound,
        .destination = *destination,
        .source = *source,
        .source_global = source_global,
        .array_type = append.array_type,
    };
  }

  [[nodiscard]] std::optional<IntegerArraySum> MatchSum(const CapacityLoop& loop) const {
    // 规范 IR 中只接受一次数组读取、一次受查加法和一次累加器写入。
    const auto& code = function_->instructions;
    constexpr std::size_t kUnitStepInstructions = 3;
    if (!HasIntegerSumBody(code, loop.header, loop.latch) ||
        loop.step_begin + kUnitStepInstructions != loop.latch) {
      return std::nullopt;
    }
    const auto counter = code[loop.header].lhs;
    const auto& read = code[loop.header + 2];
    const auto& update = code[loop.header + 4];
    const auto accumulator = update.dst;
    using Kind = frontend::TypeDescriptor::Kind;
    const auto& array_type = function_->value_types[read.lhs];
    const auto& element_type = function_->value_types[read.dst];
    if (array_type.kind != Kind::Array || array_type.nullable || element_type.kind != Kind::Int ||
        element_type.nullable || !HasOnlyLoopLocalWrites(loop, counter, accumulator)) {
      return std::nullopt;
    }
    return IntegerArraySum{
        .backedge = loop.latch,
        .counter = counter,
        .bound = loop.bound,
        .array = read.lhs,
        .accumulator = accumulator,
        .array_type = read.array_type,
    };
  }

  [[nodiscard]] bool HasOnlyLoopLocalWrites(
      const CapacityLoop& loop,
      ir::RegisterId counter,
      std::optional<ir::RegisterId> accumulator = std::nullopt) const {
    const auto& code = function_->instructions;
    for (auto position = loop.header; position < loop.latch; ++position) {
      const auto reg = code[position].dst;
      if (!accesses_[position].defines_value || reg == counter ||
          (reg == accumulator && position == loop.header + 4)) {
        continue;
      }
      if (reg == accumulator || register_flow_.definitions[reg].count != 1 ||
          uses_[reg].last_instruction >= loop.latch) {
        return false;
      }
    }
    return true;
  }

  const ir::Function* function_;
  ir::FlowGraph graph_;
  std::span<const ir::RegisterAccess> accesses_;
  std::span<const std::uint8_t> initialized_globals_;
  ir::RegisterFlow register_flow_;
  std::vector<ir::RegisterUse> uses_;
};

}  // namespace

std::vector<std::uint8_t> FindReservedArrayPushes(const ir::Function& function,
                                                  std::span<const ir::RegisterAccess> accesses,
                                                  std::span<const std::uint8_t> initialized_globals,
                                                  std::vector<ReservedArrayCopy>* copies,
                                                  std::vector<IntegerArraySum>* sums) {
  const auto& code = function.instructions;
  const auto has_candidate = [&] {
    for (std::size_t index = 0; index < code.size(); ++index) {
      const auto& instruction = code[index];
      if (ir::IsBuiltinCall(instruction, Builtin::ArrayPush) ||
          (sums != nullptr && instruction.opcode == Opcode::Jump &&
           HasIntegerSumBody(code, instruction.index, index))) {
        return true;
      }
    }
    return false;
  };
  if (!ir::CanAnalyzeSynchronousFunction(function) || !has_candidate()) {
    return std::vector<std::uint8_t>(function.instructions.size());
  }
  return CapacityAnalysis(function, accesses, initialized_globals).Run(copies, sums);
}

}  // namespace vela::compiler::native
