#include "compiler/aot/json_record_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "base/json_decode.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::aot {
namespace {

using Kind = frontend::TypeDescriptor::Kind;
using Read = JsonReadOperation;
using Reg = ir::RegisterId;

enum class Node : std::uint8_t { None, Root, RootArray, Array, Value, String, Method };

struct Use final {
  std::size_t position;
  Reg reg;
};

struct Projection final {
  Read read;
  Reg receiver;
  Reg argument;
};

class JsonReads final {
 public:
  JsonReads(const ir::Program& program, ir::Function& function)
      : program_(program),
        function_(function),
        flow_(ir::AnalyzeFunctionFlow(function, program.functions)),
        uses_(function.instructions.size()) {
    for (std::size_t index = 0; index < function_.instructions.size(); ++index) {
      ir::ForEachUse(Code(index), flow_.accesses[index], [&](Reg reg) {
        if (const auto source = Origin(reg)) {
          uses_[*source].push_back({.position = index, .reg = reg});
        }
      });
    }
  }

  void Rewrite() {
    const auto parse = FindParse();
    if (!parse) {
      return;
    }
    const auto count = function_.instructions.size();
    nodes_.resize(count);
    projections_.resize(count);
    removed_.resize(count);
    nodes_[*parse] = Node::Root;
    for (std::size_t index = *parse + 1; index < count; ++index) {
      if (!AnalyzeUses(index)) {
        return;
      }
    }
    for (Reg reg = 0; reg < function_.register_count; ++reg) {
      const auto origin = Origin(reg);
      if (!origin || nodes_[*origin] == Node::None) {
        continue;
      }
      // 所有借用节点保存在原生帧的整数槽，GC、宿主和脚本均无法获得节点地址。
      function_.value_types[reg] = {.kind = Kind::Int, .name = frontend::kIntTypeName};
    }
    RewriteInstructions(*parse);
  }

 private:
  const ir::Instruction& Code(std::size_t index) const { return function_.instructions[index]; }

  std::optional<std::size_t> Origin(Reg reg) const { return flow_.values.OriginDefinition(reg); }

  Node NodeOf(Reg reg) const {
    const auto origin = Origin(reg);
    return origin ? nodes_[*origin] : Node::None;
  }

  const ir::Instruction* Producer(Reg reg, Opcode opcode) const {
    const auto origin = Origin(reg);
    return origin && Code(*origin).opcode == opcode ? &Code(*origin) : nullptr;
  }

  std::optional<std::string_view> StringConstant(Reg reg) const {
    const auto* source = Producer(reg, Opcode::LoadString);
    return source == nullptr ? std::nullopt
                             : std::optional<std::string_view>(program_.strings[source->index]);
  }

  std::optional<std::int64_t> IntConstant(Reg reg) const {
    const auto* source = Producer(reg, Opcode::LoadInt);
    return source == nullptr ? std::nullopt : std::optional(source->immediate);
  }

  std::optional<std::size_t> FindParse() const {
    const auto& code = function_.instructions;
    for (std::size_t index = 0; index < code.size(); ++index) {
      const auto& instruction = code[index];
      if (!IsJsonBuiltinCall(program_, instruction, Builtin::JsonParse)) {
        continue;
      }
      const auto source = Origin(instruction.lhs);
      if (!source || !ir::IsBuiltinCall(Code(*source), Builtin::JsonStringifyIntegerRecords)) {
        continue;
      }
      // 同一激活帧只创建一次解析 arena。回到 parse 前的循环可能仍借用上一轮的节点。
      const auto loop = std::ranges::any_of(
          std::span(code).subspan(index + 1),
          [&](const auto& op) { return IsJumpOpcode(op.opcode) && op.index <= index; });
      if (!loop) {
        return index;
      }
    }
    return std::nullopt;
  }

  bool AnalyzeUses(std::size_t index) {
    const auto& instruction = Code(index);
    std::optional<Reg> node;
    std::size_t count = 0;
    ir::ForEachUse(instruction, flow_.accesses[index], [&](Reg reg) {
      if (NodeOf(reg) != Node::None) {
        node = reg;
        ++count;
      }
    });
    if (count == 0) {
      return true;
    }
    if (count != 1) {
      return false;
    }
    const auto kind = NodeOf(*node);
    switch (instruction.opcode) {
      case Opcode::Move:
        return Origin(instruction.dst) == Origin(*node);
      case Opcode::CheckedCast:
        return Cast(index, kind);
      case Opcode::GetIndex:
        return Index(index, kind, *node);
      case Opcode::EqualString:
      case Opcode::NotEqualString:
        return CompareString(index, kind, *node);
      case Opcode::BuiltinCall:
        return AnalyzeBuiltin(index, kind, *node);
      default:
        return false;
    }
  }

  bool Add(std::size_t index, Read read, Reg receiver, Reg argument, Node result = Node::None) {
    projections_[index] = Projection{.read = read, .receiver = receiver, .argument = argument};
    nodes_[index] = result;
    return true;
  }

  bool Cast(std::size_t index, Node kind) {
    if (kind != Node::Root && kind != Node::Value) {
      return false;
    }
    const auto& instruction = Code(index);
    const auto& type = program_.layouts.types[instruction.index];
    if (type.nullable) {
      return false;
    }
    const auto reg = instruction.lhs;
    if (type.kind == Kind::Array &&
        program_.layouts.arrays[type.index].element.kind == Kind::Dynamic) {
      return Add(index, Read::CastArray, reg, reg,
                 kind == Node::Root ? Node::RootArray : Node::Array);
    }
    if (type.kind == Kind::Int) {
      return Add(index, Read::CastInteger, reg, reg);
    }
    return type.kind == Kind::String && Add(index, Read::CastString, reg, reg, Node::String);
  }

  bool Index(std::size_t index, Node kind, Reg source) {
    const auto& instruction = Code(index);
    if (source != instruction.lhs || (kind != Node::RootArray && kind != Node::Array)) {
      return false;
    }
    const auto& index_type = function_.value_types[instruction.rhs];
    if (index_type.kind != Kind::Int || index_type.nullable) {
      return false;
    }
    if (kind == Node::Array && !IntConstant(instruction.rhs)) {
      return false;
    }
    return Add(index, kind == Node::RootArray ? Read::RootIndex : Read::Index, source,
               instruction.rhs, Node::Value);
  }

  bool CompareString(std::size_t index, Node kind, Reg source) {
    const auto& instruction = Code(index);
    const auto other = source == instruction.lhs ? instruction.rhs : instruction.lhs;
    const auto& type = function_.value_types[other];
    return kind == Node::String && type.kind == Kind::String && !type.nullable &&
           Add(index,
               instruction.opcode == Opcode::EqualString ? Read::StringEqual : Read::StringNotEqual,
               source, other);
  }

  bool CompareScalar(std::size_t index, Node kind, Reg source) {
    const auto first = Code(index).lhs;
    const auto selector = IntConstant(first);
    if (kind != Node::Value || source == first || !selector) {
      return false;
    }
    const auto equal = *selector == static_cast<std::int64_t>(Opcode::EqualInt);
    if (!equal && *selector != static_cast<std::int64_t>(Opcode::NotEqualInt)) {
      return false;
    }
    const auto other = source == first + 1 ? first + 2 : first + 1;
    const auto& type = function_.value_types[other];
    const auto scalar = type.kind == Kind::Null ||
                        (!type.nullable && (type.kind == Kind::Bool || type.kind == Kind::Int ||
                                            type.kind == Kind::Double));
    return scalar && Add(index, equal ? Read::ScalarEqual : Read::ScalarNotEqual, source, other);
  }

  bool AnalyzeBuiltin(std::size_t index, Node kind, Reg source) {
    const auto& instruction = Code(index);
    const auto builtin = static_cast<Builtin>(instruction.index);
    if (builtin == Builtin::DynamicBinary) {
      return CompareScalar(index, kind, source);
    }
    if (source != instruction.lhs) {
      return false;
    }
    switch (builtin) {
      case Builtin::ArrayLength:
        return (kind == Node::RootArray || kind == Node::Array) &&
               Add(index, Read::Length, source, source);
      case Builtin::StringLength:
      case Builtin::StringByteLength:
        return kind == Node::String &&
               Add(index, builtin == Builtin::StringLength ? Read::CodePointLength : Read::Length,
                   source, source);
      case Builtin::DynamicResolveCall:
        return kind == Node::Value && StringConstant(source + 1) == "get" &&
               Add(index, Read::RequireObject, source, source, Node::Method);
      case Builtin::DynamicMethodCall:
        return kind == Node::Method && Field(index, source);
      default:
        return false;
    }
  }

  std::optional<Reg> TakeSingleArgument(std::size_t call, Reg argument) {
    const auto origin = Origin(argument);
    if (!origin || Code(*origin).opcode != Opcode::NewArray || Code(*origin).immediate != 1) {
      return std::nullopt;
    }
    const auto& blocks = flow_.graph.instruction_blocks;
    if (blocks[*origin] != blocks[call]) {
      return std::nullopt;
    }
    removed_[*origin] = true;
    std::optional<Reg> value;
    for (const auto use : uses_[*origin]) {
      if (use.position == call && use.reg == argument) {
        continue;
      }
      const auto& instruction = Code(use.position);
      if (blocks[use.position] != blocks[call] || use.position >= call) {
        return std::nullopt;
      }
      removed_[use.position] = true;
      if (instruction.opcode == Opcode::Move && Origin(instruction.dst) == origin) {
        continue;
      }
      if (value || instruction.opcode != Opcode::SetIndex || use.reg != instruction.dst ||
          IntConstant(instruction.lhs) != 0) {
        return std::nullopt;
      }
      value = instruction.rhs;
    }
    return value;
  }

  bool Field(std::size_t call, Reg receiver) {
    const auto key = TakeSingleArgument(call, receiver + 1);
    const auto name = TakeSingleArgument(call, receiver + 2);
    return key && name && StringConstant(*key).has_value() && StringConstant(*name) == "" &&
           Add(call, Read::Field, receiver, *key, Node::Value);
  }

  void RewriteInstructions(std::size_t parse) {
    auto original = std::move(function_.instructions);
    std::vector<std::uint32_t> targets(original.size() + 1);
    auto& code = function_.instructions;
    for (std::size_t index = 0; index < original.size(); ++index) {
      targets[index] = static_cast<std::uint32_t>(code.size());
      auto& instruction = original[index];
      if (index == parse) {
        instruction.immediate = static_cast<std::int64_t>(instruction.opcode == Opcode::Call);
        instruction.opcode = Opcode::BuiltinCall;
        instruction.index = static_cast<std::uint32_t>(Builtin::JsonPrivateParse);
      } else if (const auto projection = projections_[index]) {
        const auto first = function_.register_count;
        for (const auto reg : {projection->receiver, projection->argument}) {
          const auto type = function_.value_types[reg];
          function_.value_types.push_back(type);
          code.push_back({.opcode = Opcode::Move,
                          .dst = function_.register_count++,
                          .lhs = reg,
                          .location = instruction.location});
        }
        instruction.opcode = Opcode::BuiltinCall;
        instruction.lhs = first;
        instruction.index = static_cast<std::uint32_t>(Builtin::JsonPrivateRead);
        instruction.immediate = static_cast<std::int64_t>(projection->read);
      }
      if (!removed_[index]) {
        code.push_back(std::move(instruction));
      }
    }
    targets.back() = static_cast<std::uint32_t>(code.size());
    ir::RemapJumpTargets(function_, targets);
  }

  const ir::Program& program_;
  ir::Function& function_;
  ir::FunctionFlow flow_;
  std::vector<std::vector<Use>> uses_;
  std::vector<Node> nodes_;
  std::vector<std::optional<Projection>> projections_;
  std::vector<bool> removed_;
};

}  // namespace

void BorrowPrivateJsonReads(ir::Program& program) {
  for (auto& function : program.functions) {
    if (ir::CanAnalyzeSynchronousFunction(function) &&
        std::ranges::any_of(function.instructions, [&program](const auto& instruction) {
          return IsJsonBuiltinCall(program, instruction, Builtin::JsonParse);
        })) {
      JsonReads(program, function).Rewrite();
    }
  }
}

}  // namespace vela::compiler::aot
