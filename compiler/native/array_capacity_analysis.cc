#include "compiler/native/array_capacity_analysis.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "base/builtin.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::native {
namespace {

using Kind = frontend::TypeDescriptor::Kind;

class LoopDefinitions final {
 public:
  LoopDefinitions(std::span<const ir::Instruction> code, const ir::RegisterFlow& flow)
      : code_(code), flow_(&flow) {}

  [[nodiscard]] const ir::Instruction* Definition(ir::RegisterId reg) const {
    const auto index = flow_->OriginDefinition(reg);
    return index ? &code_[*index] : nullptr;
  }

  [[nodiscard]] const ir::Instruction* IncrementUnit(const ir::Instruction* instruction,
                                                     ir::RegisterId counter) const {
    if (instruction == nullptr || instruction->opcode != Opcode::AddInt ||
        instruction->lhs != counter) {
      return nullptr;
    }
    const auto* unit = Definition(instruction->rhs);
    return unit != nullptr && unit->opcode == Opcode::LoadInt && unit->immediate == 1 ? unit
                                                                                      : nullptr;
  }

  [[nodiscard]] std::optional<std::size_t> InitialDefinition(const ir::Instruction& update,
                                                             std::size_t header) const {
    const auto& defs = flow_->definitions[update.dst];
    return defs.count == 2 && defs.first && *defs.first < header ? defs.first : std::nullopt;
  }

 private:
  std::span<const ir::Instruction> code_;
  const ir::RegisterFlow* flow_;
};

class WeightedSumAnalysis final {
 public:
  WeightedSumAnalysis(const ir::Function& function, const ir::Program& program)
      : function_(&function),
        program_(&program),
        code_(function.instructions),
        flow_(ir::AnalyzeFunctionFlow(function, program.functions)),
        definitions_(code_, flow_.values),
        live_(ir::AnalyzeBlockLiveness(function, flow_.graph, flow_.accesses)) {}

  [[nodiscard]] std::optional<WeightedArraySum> Match(std::size_t latch) const {
    const auto header = code_[latch].index;
    const auto& graph = flow_.graph;
    const auto condition_block = graph.instruction_blocks[header];
    const auto& body = graph.blocks[graph.instruction_blocks[latch]];
    if (!ir::FindTwoBlockLoopPreheader(code_, graph, latch) || body.begin - header < 3) {
      return std::nullopt;
    }
    const auto& branch = code_[body.begin - 1];
    const auto& test = code_[body.begin - 2];
    const auto counter = test.lhs;
    if (test.opcode != Opcode::LessInt || branch.lhs != test.dst) {
      return std::nullopt;
    }
    const auto* increment = MatchCounterStep(body, counter, code_[latch - 1], header);
    if (increment == nullptr) {
      return std::nullopt;
    }
    const auto* length = definitions_.Definition(test.rhs);
    if (length == nullptr || !ir::IsBuiltinCall(*length, Builtin::ArrayLength) ||
        length < &code_[header] || length >= &test) {
      return std::nullopt;
    }
    const ir::Instruction* read = nullptr;
    const ir::Instruction* update = nullptr;
    const auto& carried = live_[condition_block].live_in;
    for (auto index = header; index < latch - 1; ++index) {
      const auto& instruction = code_[index];
      if (&instruction == &branch) {
        continue;
      }
      if (!IsPlainDefinition(index)) {
        return std::nullopt;
      }
      if (index >= body.begin && update == nullptr && IsIntegerStateMove(instruction, header)) {
        update = &instruction;
        continue;
      }
      // 除计数器和累加器外，跳过的写入不得影响下一轮或出口。
      if (flow_.values.definitions[instruction.dst].count != 1 || carried.Has(instruction.dst)) {
        return std::nullopt;
      }
      if (instruction.opcode == Opcode::GetIndex && read == nullptr && index >= body.begin &&
          instruction.rhs == counter) {
        read = &instruction;
      } else if (&instruction != length && &instruction != &test && !IsTemporary(index, body)) {
        return std::nullopt;
      }
    }
    if (read == nullptr || update == nullptr || !HasSameReceiver(*read, *length, header)) {
      return std::nullopt;
    }
    return MatchExpression(*read, *update, body, *increment);
  }

 private:
  [[nodiscard]] bool IsPlainDefinition(std::size_t index) const {
    const auto& instruction = code_[index];
    return flow_.accesses[index].defines_value && !instruction.handler &&
           !instruction.construction && !instruction.completes_construction &&
           !instruction.no_normal_return && !instruction.struct_receiver;
  }

  [[nodiscard]] bool IsIntegerStateMove(const ir::Instruction& instruction,
                                        std::size_t header) const {
    const auto& type = function_->value_types[instruction.dst];
    return instruction.opcode == Opcode::Move && type.kind == Kind::Int && !type.nullable &&
           definitions_.InitialDefinition(instruction, header).has_value();
  }

  [[nodiscard]] const ir::Instruction* MatchCounterStep(const ir::BasicBlock& body,
                                                        ir::RegisterId counter,
                                                        const ir::Instruction& step,
                                                        std::size_t header) const {
    if (step.dst != counter || !IsIntegerStateMove(step, header)) {
      return nullptr;
    }
    const auto* increment = definitions_.Definition(step.lhs);
    return definitions_.IncrementUnit(increment, counter) != nullptr &&
                   increment >= &code_[body.begin]
               ? increment
               : nullptr;
  }

  [[nodiscard]] bool HasSameReceiver(const ir::Instruction& read,
                                     const ir::Instruction& length,
                                     std::size_t header) const {
    const auto& type = function_->value_types[read.lhs];
    const auto& values = flow_.values;
    // 必须使用回边活跃的数组寄存器。更早的别名可能已不在 GC 根集合中。
    return read.array_type != ir::kInvalidArrayType && type.kind == Kind::Array && !type.nullable &&
           values.definitions[read.lhs].last < header && values.origins[read.lhs] &&
           values.origins[read.lhs] == values.origins[length.lhs];
  }

  [[nodiscard]] bool IsTemporary(std::size_t index, const ir::BasicBlock& body) const {
    const auto& instruction = code_[index];
    const auto in_body = index >= body.begin;
    switch (instruction.opcode) {
      case Opcode::Move:
        return !ir::AnalyzeEffects(*function_, instruction).MayCollectOnSuccess();
      case Opcode::LoadInt:
      case Opcode::LoadDouble:
        return true;
      case Opcode::GetField:
        return in_body && instruction.inline_value;
      case Opcode::AddInt:
      case Opcode::MulInt:
      case Opcode::MulDouble:
        return in_body;
      default:
        return in_body && ir::IsBuiltinCall(instruction, Builtin::NumericToInt);
    }
  }

  [[nodiscard]] std::optional<WeightedArraySum> MatchExpression(
      const ir::Instruction& read,
      const ir::Instruction& update,
      const ir::BasicBlock& body,
      const ir::Instruction& increment) const {
    const auto first = body.begin;
    const auto latch = body.end - 1;
    const auto* add = definitions_.Definition(update.lhs);
    if (add == nullptr || add->opcode != Opcode::AddInt || add->lhs != update.dst) {
      return std::nullopt;
    }
    const auto* product = definitions_.Definition(add->rhs);
    if (product == nullptr || product->opcode != Opcode::MulInt) {
      return std::nullopt;
    }
    const auto counter = read.rhs;
    const auto* left = definitions_.Definition(product->lhs);
    const auto* right = definitions_.Definition(product->rhs);
    const auto left_weight = definitions_.IncrementUnit(left, counter) != nullptr;
    const auto* weight = left_weight ? left : right;
    const auto* term = left_weight ? right : left;
    const auto* begin = &code_[first];
    if (term == nullptr ||
        (!left_weight && definitions_.IncrementUnit(right, counter) == nullptr) || weight < begin ||
        term < begin || product < begin || add < begin) {
      return std::nullopt;
    }
    const auto& layouts = program_->layouts;
    const auto& storage = layouts.arrays[layouts.array_types[read.array_type]];
    if (storage.record_fields != 0 || storage.element.nullable ||
        function_->value_types[read.dst].nullable) {
      return std::nullopt;
    }
    const auto* projection = MatchProjection(read, *term, storage.element);
    if (projection == nullptr) {
      return std::nullopt;
    }
    // 未使用的受查算术仍可能抛错，必须全部属于已证明的表达式。
    for (auto index = first; index < latch - 1; ++index) {
      const auto* instruction = &code_[index];
      if (instruction != weight && instruction != &increment && instruction != product &&
          instruction != add && instruction != term && instruction != projection &&
          (instruction->opcode == Opcode::AddInt || instruction->opcode == Opcode::MulInt ||
           instruction->opcode == Opcode::MulDouble ||
           ir::IsBuiltinCall(*instruction, Builtin::NumericToInt))) {
        return std::nullopt;
      }
    }
    WeightedArraySum sum{
        .backedge = latch,
        .array = read.lhs,
        .counter = counter,
        .accumulator = update.dst,
        .scale = std::nullopt,
    };
    if (projection->opcode == Opcode::MulDouble) {
      sum.scale = function_->doubles[definitions_.Definition(projection->rhs)->index];
    }
    return sum;
  }

  [[nodiscard]] const ir::Instruction* MatchProjection(const ir::Instruction& read,
                                                       const ir::Instruction& term,
                                                       const layout::Type& storage) const {
    const auto& element = function_->value_types[read.dst];
    if (storage.kind == layout::Type::Kind::Double && element.kind == Kind::Double &&
        ir::IsBuiltinCall(term, Builtin::NumericToInt)) {
      const auto* multiply = definitions_.Definition(term.lhs);
      if (multiply == nullptr || multiply->opcode != Opcode::MulDouble ||
          definitions_.Definition(multiply->lhs) != &read) {
        return nullptr;
      }
      const auto* scale = definitions_.Definition(multiply->rhs);
      return scale != nullptr && scale->opcode == Opcode::LoadDouble ? multiply : nullptr;
    }
    const auto& layout = element.value_layout;
    if (storage.kind != layout::Type::Kind::Class || !layout || layout->fields.size() != 2 ||
        layout != program_->classes[storage.index].value_layout || term.opcode != Opcode::AddInt ||
        !std::ranges::all_of(layout->fields, [](const auto& type) {
          return type.kind == Kind::Int && !type.nullable;
        })) {
      return nullptr;
    }
    const auto* left = definitions_.Definition(term.lhs);
    const auto* right = definitions_.Definition(term.rhs);
    return left != nullptr && right != nullptr && left->opcode == Opcode::GetField &&
                   right->opcode == Opcode::GetField && left->index != right->index &&
                   definitions_.Definition(left->lhs) == &read &&
                   definitions_.Definition(right->lhs) == &read
               ? &term
               : nullptr;
  }

  const ir::Function* function_;
  const ir::Program* program_;
  std::span<const ir::Instruction> code_;
  ir::FunctionFlow flow_;
  LoopDefinitions definitions_;
  std::vector<ir::BlockLiveness> live_;
};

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
        definitions_(function.instructions, register_flow_),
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
    const auto step_position = latch - 1;
    const auto& step = code[step_position];
    if (!bound || step.dst != counter ||
        register_flow_.definitions[counter].last != step_position) {
      return std::nullopt;
    }
    const auto initial_position = definitions_.InitialDefinition(step, header);
    if (!initial_position) {
      return std::nullopt;
    }
    const auto& initial = code[*initial_position];
    const auto* zero =
        initial.opcode == Opcode::Move ? definitions_.Definition(initial.lhs) : &initial;
    if (zero == nullptr || zero->opcode != Opcode::LoadInt || zero->immediate != 0) {
      return std::nullopt;
    }
    const auto& bound_definitions = register_flow_.definitions[*bound];
    const auto* increment = step.opcode == Opcode::Move ? definitions_.Definition(step.lhs) : &step;
    const auto increment_position = step.opcode == Opcode::Move ? step_position - 1 : step_position;
    if ((bound_definitions.first && *bound_definitions.first >= header) ||
        increment != &code[increment_position]) {
      return std::nullopt;
    }
    const auto* increment_amount = definitions_.IncrementUnit(increment, counter);
    if (increment_amount == nullptr) {
      return std::nullopt;
    }
    const auto preheader = ir::FindSingleEntryLoopPreheader(graph_, header, latch);
    if (!preheader || graph_.instruction_blocks[*initial_position] != *preheader) {
      return std::nullopt;
    }
    return CapacityLoop{
        .header = header,
        .latch = latch,
        .step_begin = increment_amount == &code[increment_position - 1] ? increment_position - 1
                                                                        : increment_position,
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
      if (ir::AnalyzeEffects(*function_, instruction).changes_control &&
          (!IsJumpOpcode(instruction.opcode) || ir::IsBackJump(instruction, index) ||
           (instruction.index > loop.step_begin && instruction.index <= loop.latch))) {
        return std::nullopt;
      }
    }
    return push;
  }

  [[nodiscard]] bool EscapesAt(std::size_t index,
                               std::optional<ir::RegisterId> receiver,
                               ir::RegisterId array) const {
    const auto& instruction = function_->instructions[index];
    if (instruction.opcode == Opcode::Move &&
        register_flow_.definitions[instruction.dst].count == 1) {
      return false;
    }
    bool escaped = false;
    ir::ForEachUse(instruction, accesses_[index], [&](ir::RegisterId used) {
      escaped = escaped || (used != receiver && register_flow_.origins[used] == array);
    });
    return escaped;
  }

  [[nodiscard]] bool HasReservedCapacity(const CapacityLoop& loop, std::size_t push) const {
    const auto& code = function_->instructions;
    const auto reg = code[push].lhs;
    const auto array = register_flow_.origins[reg];
    const auto* allocation = definitions_.Definition(reg);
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
      if (EscapesAt(index, reserve ? std::optional(instruction.lhs) : std::nullopt, *array)) {
        return false;
      }
    }
    if (!reserved) {
      return false;
    }
    // 回调和轮询可以执行任意代码。结果只保存在本地别名中时，它们无法改变其容量或长度。
    for (auto index = loop.header; index < loop.latch; ++index) {
      if (EscapesAt(index, index == push ? std::optional(reg) : std::nullopt, *array)) {
        return false;
      }
    }
    return true;
  }

  [[nodiscard]] std::optional<ReservedArrayCopy> MatchCopy(const CapacityLoop& loop,
                                                           std::size_t push) const {
    const auto& code = function_->instructions;
    const auto& append = code[push];
    const auto& input_type = function_->value_types[append.lhs + 1];
    const auto element = register_flow_.OriginDefinition(append.lhs + 1);
    const auto counter = code[loop.header].lhs;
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
      if (position == *element || position == push || position == source_definition) {
        continue;
      }
      // 结构体转为 dynamic 的 Move 需要装箱，批量复制不能跳过它的分配和失败。
      const auto& instruction = code[position];
      if (instruction.opcode != Opcode::Move ||
          !ir::AnalyzeEffects(*function_, instruction).IsRemovable()) {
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
  LoopDefinitions definitions_;
  std::vector<ir::RegisterUse> uses_;
};

}  // namespace

std::vector<WeightedArraySum> FindWeightedArraySums(const ir::Function& function,
                                                    const ir::Program& program) {
  std::vector<WeightedArraySum> result;
  if (!ir::CanAnalyzeSynchronousFunction(function) || function.struct_receiver) {
    return result;
  }
  const auto& code = function.instructions;
  std::optional<WeightedSumAnalysis> analysis;
  std::size_t last_read = 0;
  std::size_t last_product = 0;
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (instruction.opcode == Opcode::GetIndex) {
      last_read = index;
    } else if (instruction.opcode == Opcode::MulInt) {
      last_product = index;
    }
    // 只为循环体内同时有数组读取和整数乘法的函数构造控制流与活跃性分析。
    if (instruction.opcode != Opcode::Jump ||
        instruction.index >= std::min(last_read, last_product)) {
      continue;
    }
    if (!analysis) {
      analysis.emplace(function, program);
    }
    if (const auto sum = analysis->Match(index)) {
      result.push_back(*sum);
    }
  }
  return result;
}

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
