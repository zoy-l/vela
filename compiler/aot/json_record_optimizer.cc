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
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "runtime/value/value.h"
#include "runtime/value/value_io.h"

namespace vela::compiler::aot {

bool IsJsonBuiltinCall(const ir::Program& program,
                       const ir::Instruction& instruction,
                       Builtin builtin) {
  if (ir::IsBuiltinCall(instruction, builtin)) {
    return true;
  }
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
  output += '"';
  for (const auto character : text) {
    const auto byte = static_cast<unsigned char>(character);
    if (byte < ' ') {
      const auto escape = JSONByteEscape(byte);
      output.append(escape.data(), escape.size());
    } else {
      if (character == '"' || character == '\\') {
        output += '\\';
      }
      output += character;
    }
  }
  output += '"';
}

struct RecordTemplate final {
  std::array<std::string, 2> fragments;
  std::optional<ir::RegisterId> integer;
  std::vector<std::uint8_t> removed;

  std::string& output() { return fragments[static_cast<std::size_t>(integer.has_value())]; }
};

struct Use final {
  std::size_t position;
  ir::RegisterId reg;
};

class RecordAnalysis final {
 public:
  RecordAnalysis(const ir::Program& program, const ir::Function& function)
      : program_(program),
        function_(function),
        flow_(ir::AnalyzeFunctionFlow(function, program.functions)),
        uses_(function.instructions.size()) {
    for (std::size_t index = 0; index < function.instructions.size(); ++index) {
      const auto& instruction = function.instructions[index];
      ir::ForEachUse(instruction, flow_.accesses[index], [&](auto reg) {
        if (const auto origin = flow_.values.OriginDefinition(reg)) {
          uses_[*origin].push_back({.position = index, .reg = reg});
        }
      });
    }
  }

  std::optional<std::size_t> Origin(ir::RegisterId reg) const {
    return flow_.values.OriginDefinition(reg);
  }

  std::optional<std::size_t> FindAppend(std::size_t array, std::size_t stringify) const {
    std::optional<std::size_t> append;
    for (const auto use : uses_[array]) {
      const auto& instruction = function_.instructions[use.position];
      if ((instruction.opcode == Opcode::Move && Origin(instruction.dst) == array) ||
          (use.position == stringify && use.reg == instruction.lhs)) {
        continue;
      }
      if (append || use.reg != instruction.lhs ||
          !ir::IsBuiltinCall(instruction, Builtin::ArrayPush)) {
        return std::nullopt;
      }
      append = use.position;
    }
    return append;
  }

  bool DescribeValue(RecordTemplate& record, ir::RegisterId reg, Use consumer) const {
    const auto origin = Origin(reg);
    if (!origin || *origin >= consumer.position) {
      return false;
    }
    const auto& instruction = function_.instructions[*origin];
    switch (instruction.opcode) {
      case Opcode::LoadString:
        AppendQuoted(record.output(), program_.strings[instruction.index]);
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
        return AppendDouble(record, function_.doubles[instruction.index]);
      case Opcode::NewArray:
      case Opcode::NewCollection:
        return DescribeContainer(record, *origin, consumer);
      default:
        break;
    }
    const auto& type = function_.value_types[reg];
    if (record.integer || type.kind != Kind::Int || type.nullable) {
      return false;
    }
    record.integer = reg;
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

  bool DescribeContainer(RecordTemplate& record, std::size_t origin, Use consumer) const {
    const auto& allocation = function_.instructions[origin];
    const auto& layouts = program_.layouts;
    const auto kind = function_.value_types[allocation.dst].kind;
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
    const auto block = blocks[consumer.position];
    if (blocks[origin] != block) {
      return false;
    }
    record.removed[origin] = 1;
    record.output() += kind == Kind::Map ? '{' : '[';
    absl::flat_hash_set<std::string_view> keys;
    std::int64_t count = 0;
    for (const auto use : uses_[origin]) {
      const auto& instruction = function_.instructions[use.position];
      if (use.position == consumer.position && use.reg == consumer.reg) {
        continue;
      }
      if (use.position <= origin || use.position >= consumer.position ||
          blocks[use.position] != block ||
          (instruction.opcode == Opcode::Move && Origin(instruction.dst) != origin)) {
        return false;
      }
      record.removed[use.position] = 1;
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
                     Use use,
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
      if (!key || function_.instructions[*key].opcode != Opcode::LoadString) {
        return false;
      }
      const auto& text = program_.strings[function_.instructions[*key].index];
      if (!keys.insert(text).second) {
        return false;
      }
      AppendQuoted(record.output(), text);
      record.output() += ':';
      return DescribeValue(record, instruction.lhs + 2,
                           {.position = use.position, .reg = instruction.lhs + 2});
    }
    if (instruction.opcode != Opcode::SetIndex || use.reg != instruction.dst) {
      return false;
    }
    const auto index = Origin(instruction.lhs);
    return index && function_.instructions[*index].opcode == Opcode::LoadInt &&
           function_.instructions[*index].immediate == ordinal &&
           DescribeValue(record, instruction.rhs,
                         {.position = use.position, .reg = instruction.rhs});
  }

  const ir::Program& program_;
  const ir::Function& function_;
  ir::FunctionFlow flow_;
  std::vector<std::vector<Use>> uses_;
};

std::optional<std::uint32_t> FindIntegerArray(const layout::Program& program) {
  for (std::uint32_t index = 0; index < program.array_types.size(); ++index) {
    const auto& array = program.arrays[program.array_types[index]];
    if (array.element.kind == Kind::Int && !array.element.nullable && array.record_fields == 0) {
      return index;
    }
  }
  return std::nullopt;
}

void Rewrite(ir::Program& program,
             ir::Function& function,
             const RecordAnalysis& analysis,
             RecordTemplate record,
             std::size_t allocation,
             std::size_t append,
             std::size_t stringify,
             std::uint32_t integer_array) {
  const auto int_type = function.value_types[*record.integer];
  const auto array_type = program.array_types[integer_array];
  const auto string_type = function.value_types[function.instructions[stringify].dst];
  for (ir::RegisterId reg = 0; reg < function.register_count; ++reg) {
    if (analysis.Origin(reg) == allocation) {
      function.value_types[reg] = array_type;
    }
  }
  function.instructions[allocation].index = integer_array;
  const auto operand = function.instructions[append].lhs + 1;
  function.value_types[operand] = int_type;
  function.instructions[append].array_type = integer_array;
  const auto arguments = function.register_count;
  function.value_types.insert(function.value_types.end(), {array_type, string_type, string_type});
  function.register_count += 3;

  auto original = std::move(function.instructions);
  std::vector<std::uint32_t> targets(original.size() + 1);
  auto& code = function.instructions;
  for (std::size_t index = 0; index < original.size(); ++index) {
    targets[index] = static_cast<std::uint32_t>(code.size());
    auto& instruction = original[index];
    const auto location = instruction.location;
    if (index == append) {
      code.push_back(
          {.opcode = Opcode::Move, .dst = operand, .lhs = *record.integer, .location = location});
    }
    if (index == stringify) {
      code.push_back(
          {.opcode = Opcode::Move, .dst = arguments, .lhs = instruction.lhs, .location = location});
      auto parameter = arguments + 1;
      for (auto& fragment : record.fragments) {
        const auto constant = static_cast<std::uint32_t>(program.strings.size());
        program.strings.push_back(std::move(fragment));
        code.push_back({.opcode = Opcode::LoadString,
                        .dst = parameter++,
                        .index = constant,
                        .location = location});
      }
      instruction.immediate = static_cast<std::int64_t>(instruction.opcode == Opcode::Call);
      instruction.opcode = Opcode::BuiltinCall;
      instruction.lhs = arguments;
      instruction.index = static_cast<std::uint32_t>(Builtin::JsonStringifyIntegerRecords);
    }
    if (record.removed[index] == 0) {
      code.push_back(std::move(instruction));
    }
  }
  targets.back() = static_cast<std::uint32_t>(code.size());
  ir::RemapJumpTargets(function, targets);
}

void PackFunction(ir::Program& program, ir::Function& function, std::uint32_t integer_array) {
  if (!ir::CanAnalyzeSynchronousFunction(function)) {
    return;
  }
  const auto& code = function.instructions;
  std::optional<RecordAnalysis> analysis;
  for (std::size_t index = 0; index < code.size(); ++index) {
    const auto& instruction = code[index];
    if (!IsJsonBuiltinCall(program, instruction, Builtin::JsonStringify)) {
      continue;
    }
    if (!analysis) {
      analysis.emplace(program, function);
    }
    const auto allocation = analysis->Origin(instruction.lhs);
    if (!allocation || code[*allocation].opcode != Opcode::NewArray ||
        code[*allocation].immediate != 0) {
      continue;
    }
    const auto append = analysis->FindAppend(*allocation, index);
    if (!append) {
      continue;
    }
    const auto value = code[*append].lhs + 1;
    RecordTemplate record{.fragments = {},
                          .integer = std::nullopt,
                          .removed = std::vector<std::uint8_t>(code.size())};
    if (analysis->DescribeValue(record, value, {.position = *append, .reg = value}) &&
        record.integer) {
      Rewrite(program, function, *analysis, std::move(record), *allocation, *append, index,
              integer_array);
      return;
    }
  }
}

}  // namespace

void PackPrivateJsonRecords(ir::Program& program) {
  if (const auto integer_array = FindIntegerArray(program.layouts)) {
    for (auto& function : program.functions) {
      PackFunction(program, function, *integer_array);
    }
  }
}

}  // namespace vela::compiler::aot
