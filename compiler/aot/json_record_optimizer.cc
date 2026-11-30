#include "compiler/aot/json_record_optimizer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include "base/builtin.h"
#include "base/json.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "runtime/value/value.h"
#include "runtime/value/value_io.h"

namespace vela::compiler::aot {

bool IsJsonWrapperCall(const ir::Program& program,
                       const ir::Instruction& instruction,
                       Builtin builtin) {
  if (instruction.opcode != Opcode::Call) {
    return false;
  }
  const auto& target = program.functions[instruction.index];
  const auto& code = target.instructions;
  return target.parameter_count == 1 && code.size() == 2 &&
         ir::IsBuiltinCall(code.front(), builtin) && code.front().lhs == 0 &&
         code.back().opcode == Opcode::Return && code.back().dst == code.front().dst;
}

namespace {

using Kind = frontend::TypeDescriptor::Kind;

void AppendQuoted(std::string& output, std::string_view text) {
  WriteQuotedJSON(text, [&output](std::string_view part) { output += part; });
}

struct RecordTemplate final {
  std::array<std::string, 2> fragments;
  std::optional<ir::RegisterId> integer;
  std::vector<std::uint8_t> removed;

  std::string& output() { return fragments[static_cast<std::size_t>(integer.has_value())]; }
};

class RecordAnalysis final {
 public:
  RecordAnalysis(const ir::Program& program, const ir::Function& function)
      : program_(&program),
        function_(&function),
        flow_(ir::AnalyzeFunctionFlow(function, program.functions)),
        uses_(ir::FindOriginUses(function, flow_)) {}

  [[nodiscard]] std::optional<std::size_t> Origin(ir::RegisterId reg) const {
    return flow_.values.OriginDefinition(reg);
  }

  [[nodiscard]] std::optional<std::size_t> FindAppend(std::size_t array,
                                                      std::size_t stringify) const {
    std::optional<std::size_t> append;
    for (const auto use : uses_[array]) {
      const auto& instruction = function_->instructions[use.instruction];
      if ((instruction.opcode == Opcode::Move && Origin(instruction.dst) == array) ||
          (use.instruction == stringify && use.reg == instruction.lhs)) {
        continue;
      }
      if (append || use.reg != instruction.lhs ||
          !ir::IsBuiltinCall(instruction, Builtin::ArrayPush)) {
        return std::nullopt;
      }
      append = use.instruction;
    }
    return append;
  }

  bool DescribeValue(RecordTemplate& record, ir::OriginUse consumer) const {
    const auto origin = Origin(consumer.reg);
    if (!origin || *origin >= consumer.instruction) {
      return false;
    }
    const auto& instruction = function_->instructions[*origin];
    switch (instruction.opcode) {
      case Opcode::LoadString:
        AppendQuoted(record.output(), program_->strings[instruction.index]);
        return true;
      case Opcode::LoadNull:
        record.output() += "null";
        return true;
      case Opcode::LoadBool:
        record.output() += instruction.immediate != 0 ? "true" : "false";
        return true;
      case Opcode::LoadInt:
        record.output() += std::to_string(instruction.immediate);
        return true;
      case Opcode::LoadDouble:
        return AppendDouble(record, function_->doubles[instruction.index]);
      case Opcode::NewArray:
      case Opcode::NewCollection:
        return DescribeContainer(record, *origin, consumer);
      default:
        break;
    }
    const auto& type = function_->value_types[consumer.reg];
    if (record.integer || type.kind != Kind::Int || type.nullable) {
      return false;
    }
    record.integer = consumer.reg;
    return true;
  }

 private:
  static bool AppendDouble(RecordTemplate& record, double value) {
    if (!std::isfinite(value)) {
      return false;
    }
    std::array<char, runtime::kScalarTextCapacity> text{};
    record.output() += runtime::FormatJsonScalar(runtime::Value::Double(value), text);
    return true;
  }

  bool DescribeContainer(RecordTemplate& record, std::size_t origin, ir::OriginUse consumer) const {
    const auto& allocation = function_->instructions[origin];
    const auto& layouts = program_->layouts;
    const auto kind = function_->value_types[allocation.dst].kind;
    if (allocation.opcode == Opcode::NewArray) {
      const auto& element = layouts.arrays[layouts.array_types[allocation.index]].element;
      if (element.kind != Kind::Dynamic) {
        return false;
      }
    } else {
      const auto& layout = layouts.collections[layouts.collection_types[allocation.index]];
      if (layout.key.kind != Kind::String || !layout.value || layout.value->kind != Kind::Dynamic) {
        return false;
      }
    }
    if (kind != Kind::Map && kind != Kind::Array) {
      return false;
    }
    const auto& blocks = flow_.graph.instruction_blocks;
    const auto block = blocks[consumer.instruction];
    if (blocks[origin] != block) {
      return false;
    }
    record.removed[origin] = 1;
    record.output() += kind == Kind::Map ? '{' : '[';
    absl::flat_hash_set<std::string_view> keys;
    std::int64_t count = 0;
    for (const auto use : uses_[origin]) {
      const auto& instruction = function_->instructions[use.instruction];
      if (use.instruction == consumer.instruction && use.reg == consumer.reg) {
        continue;
      }
      if (use.instruction <= origin || use.instruction >= consumer.instruction ||
          blocks[use.instruction] != block ||
          (instruction.opcode == Opcode::Move && Origin(instruction.dst) != origin)) {
        return false;
      }
      record.removed[use.instruction] = 1;
      if (instruction.opcode == Opcode::Move) {
        continue;
      }
      if (!DescribeWrite(record, kind, instruction, use, keys, count++)) {
        return false;
      }
    }
    record.output() += kind == Kind::Map ? '}' : ']';
    return kind != Kind::Array || count == allocation.immediate;
  }

  bool DescribeWrite(RecordTemplate& record,
                     Kind kind,
                     const ir::Instruction& instruction,
                     ir::OriginUse use,
                     absl::flat_hash_set<std::string_view>& keys,
                     std::int64_t ordinal) const {
    if (ordinal != 0) {
      record.output() += ',';
    }
    if (kind == Kind::Map) {
      if (!ir::IsBuiltinCall(instruction, Builtin::MapSet) || use.reg != instruction.lhs) {
        return false;
      }
      const auto key = Origin(instruction.lhs + 1);
      if (!key) {
        return false;
      }
      const auto& key_load = function_->instructions[*key];
      if (key_load.opcode != Opcode::LoadString) {
        return false;
      }
      const auto& text = program_->strings[key_load.index];
      if (!keys.insert(text).second) {
        return false;
      }
      AppendQuoted(record.output(), text);
      record.output() += ':';
      return DescribeValue(record, {.instruction = use.instruction, .reg = instruction.lhs + 2});
    }
    if (instruction.opcode != Opcode::SetIndex || use.reg != instruction.dst) {
      return false;
    }
    const auto index = Origin(instruction.lhs);
    if (!index) {
      return false;
    }
    const auto& index_load = function_->instructions[*index];
    return index_load.opcode == Opcode::LoadInt && index_load.immediate == ordinal &&
           DescribeValue(record, {.instruction = use.instruction, .reg = instruction.rhs});
  }

  const ir::Program* program_;
  const ir::Function* function_;
  ir::FunctionFlow flow_;
  std::vector<std::vector<ir::OriginUse>> uses_;
};

std::uint32_t GetIntegerArray(ir::Program& program) {
  auto& layouts = program.layouts;
  for (std::uint32_t index = 0; index < layouts.array_types.size(); ++index) {
    const auto& element = layouts.arrays[layouts.array_types[index]].element;
    if (element.kind == Kind::Int && !element.nullable) {
      return index;
    }
  }
  const auto index = static_cast<std::uint32_t>(layouts.array_types.size());
  const auto canonical =
      std::ranges::find(layouts.arrays, frontend::kIntArrayTypeName, &layout::Array::name);
  layouts.array_types.push_back(static_cast<std::uint32_t>(canonical - layouts.arrays.begin()));
  if (canonical == layouts.arrays.end()) {
    layouts.arrays.push_back(
        {.name = std::string(frontend::kIntArrayTypeName), .element = {.kind = Kind::Int}});
  }
  program.array_types.push_back(
      frontend::MakeArrayType({.kind = Kind::Int, .name = frontend::kIntTypeName}));
  return index;
}

struct RecordRewrite final {
  std::size_t allocation;
  std::size_t append;
  std::size_t stringify;
  ir::RegisterId integer;
  std::uint32_t integer_array;
};

void Rewrite(ir::Program& program,
             ir::Function& function,
             const RecordAnalysis& analysis,
             RecordTemplate record,
             const RecordRewrite& plan) {
  const auto [allocation, append, stringify, integer, integer_array] = plan;
  const auto int_type = function.value_types[integer];
  const auto array_type = program.array_types[integer_array];
  const auto string_type = function.value_types[function.instructions[stringify].dst];
  for (ir::RegisterId reg = 0; reg < function.register_count; ++reg) {
    if (analysis.Origin(reg) == allocation) {
      function.value_types[reg] = array_type;
    }
  }
  function.instructions[allocation].index = integer_array;
  auto& push = function.instructions[append];
  const auto operand = push.lhs + 1;
  function.value_types[operand] = int_type;
  push.array_type = integer_array;
  const auto arguments = function.register_count;
  function.value_types.insert(function.value_types.end(), {array_type, string_type, string_type});
  function.register_count += 3;

  ir::RewriteInstructions(function, [&](std::size_t index, ir::Instruction& instruction,
                                        std::vector<ir::Instruction>& code) {
    const auto location = instruction.location;
    if (index == append) {
      code.push_back(
          {.opcode = Opcode::Move, .dst = operand, .lhs = integer, .location = location});
    }
    if (index == stringify) {
      code.push_back(
          {.opcode = Opcode::Move, .dst = arguments, .lhs = instruction.lhs, .location = location});
      auto parameter = arguments + 1;
      for (auto& fragment : record.fragments) {
        const auto constant = static_cast<std::uint32_t>(program.strings.size());
        program.strings.push_back(std::move(fragment));
        code.push_back({
            .opcode = Opcode::LoadString,
            .dst = parameter++,
            .index = constant,
            .location = location,
        });
      }
      instruction.immediate = 0;
      instruction.opcode = Opcode::BuiltinCall;
      instruction.lhs = arguments;
      instruction.index = static_cast<std::uint32_t>(Builtin::JsonStringifyIntegerRecords);
    }
    if (record.removed[index] == 0) {
      code.push_back(std::move(instruction));
    }
  });
}

void PackFunction(ir::Program& program,
                  ir::Function& function,
                  std::optional<std::uint32_t>& integer_array) {
  if (!ir::CanAnalyzeSynchronousFunction(function)) {
    return;
  }
  const auto& code = function.instructions;
  std::optional<RecordAnalysis> analysis;
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (!IsJsonWrapperCall(program, instruction, Builtin::JsonStringify)) {
      continue;
    }
    if (!analysis) {
      analysis.emplace(program, function);
    }
    const auto allocation = analysis->Origin(instruction.lhs);
    if (!allocation) {
      continue;
    }
    const auto& allocation_instruction = code[*allocation];
    if (allocation_instruction.opcode != Opcode::NewArray ||
        allocation_instruction.immediate != 0) {
      continue;
    }
    const auto append = analysis->FindAppend(*allocation, index);
    if (!append) {
      continue;
    }
    const auto value = code[*append].lhs + 1;
    RecordTemplate record{
        .fragments = {},
        .integer = std::nullopt,
        .removed = std::vector<std::uint8_t>(code.size()),
    };
    if (analysis->DescribeValue(record, {.instruction = *append, .reg = value}) && record.integer) {
      if (!integer_array) {
        integer_array = GetIntegerArray(program);
      }
      const auto integer = *record.integer;
      Rewrite(program, function, *analysis, std::move(record),
              {
                  .allocation = *allocation,
                  .append = *append,
                  .stringify = index,
                  .integer = integer,
                  .integer_array = *integer_array,
              });
      return;
    }
  }
}

}  // namespace

void PackPrivateJsonRecords(ir::Program& program) {
  std::optional<std::uint32_t> integer_array;
  for (auto& function : program.functions) {
    PackFunction(program, function, integer_array);
  }
}

}  // namespace vela::compiler::aot
