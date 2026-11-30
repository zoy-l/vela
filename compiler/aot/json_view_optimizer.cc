#include "compiler/aot/json_record_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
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

enum class Node : std::uint8_t { None, Root, RootArray, Array, Value, String, Place, Method };

struct Projection final {
  Read read;
  Reg receiver;
  std::uint32_t operand;
};

class JsonReads final {
 public:
  JsonReads(const ir::Program& program, ir::Function& function)
      : program_(&program),
        function_(&function),
        flow_(ir::AnalyzeFunctionFlow(function, program.functions)),
        uses_(ir::FindOriginUses(function, flow_)) {}

  void Rewrite() {
    const auto parse = FindParse();
    if (!parse) {
      return;
    }
    const auto count = function_->instructions.size();
    nodes_.resize(count);
    projections_.resize(count);
    dereferences_.resize(count);
    removed_.resize(count);
    nodes_[*parse] = Node::Root;
    for (std::size_t index = *parse + 1; index < count; ++index) {
      if (!AnalyzeUses(index)) {
        return;
      }
    }
    for (Reg reg = 0; reg < function_->register_count; ++reg) {
      const auto origin = Origin(reg);
      if (!origin || nodes_[*origin] == Node::None) {
        continue;
      }
      // 所有借用节点保存在原生帧的整数槽，GC、宿主和脚本均无法获得节点地址。
      function_->value_types[reg] = {.kind = Kind::Int, .name = frontend::kIntTypeName};
    }
    RewriteInstructions(*parse);
    const auto keep = ir::AnalyzeNecessaryLiveness(*function_, ir::BuildFlowGraph(*function_),
                                                   program_->functions);
    ir::CompactInstructions(*function_, keep);
  }

 private:
  [[nodiscard]] const ir::Instruction& Code(std::size_t index) const {
    return function_->instructions[index];
  }

  [[nodiscard]] std::optional<std::size_t> Origin(Reg reg) const {
    return flow_.values.OriginDefinition(reg);
  }

  [[nodiscard]] Node NodeOf(Reg reg) const {
    const auto origin = Origin(reg);
    return origin ? nodes_[*origin] : Node::None;
  }

  [[nodiscard]] const ir::Instruction* Producer(Reg reg, Opcode opcode) const {
    const auto origin = Origin(reg);
    if (!origin) {
      return nullptr;
    }
    const auto& instruction = Code(*origin);
    return instruction.opcode == opcode ? &instruction : nullptr;
  }

  [[nodiscard]] std::optional<std::string_view> StringConstant(Reg reg) const {
    const auto* source = Producer(reg, Opcode::LoadString);
    return source == nullptr ? std::nullopt
                             : std::optional<std::string_view>(program_->strings[source->index]);
  }

  [[nodiscard]] std::optional<std::int64_t> IntConstant(Reg reg) const {
    const auto* source = Producer(reg, Opcode::LoadInt);
    return source == nullptr ? std::nullopt : std::optional(source->immediate);
  }

  [[nodiscard]] std::optional<std::size_t> FindParse() const {
    const auto& code = function_->instructions;
    for (std::size_t index = 0; index < code.size(); ++index) {
      const auto& instruction = code[index];
      if (!IsJsonWrapperCall(*program_, instruction, Builtin::JsonParse)) {
        continue;
      }
      const auto source = Origin(instruction.lhs);
      if (!source || !ir::IsBuiltinCall(Code(*source), Builtin::JsonStringifyIntegerRecords)) {
        continue;
      }
      // 同一激活帧只创建一次解析 arena。回到 parse 前的循环可能仍借用上一轮的节点。
      const auto loop = std::ranges::any_of(
          std::span(code).subspan(index + 1),
          [&](const auto& candidate) { return ir::IsBackJump(candidate, index); });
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
        return Index(index, kind, *node, instruction.rhs);
      case Opcode::EqualString:
      case Opcode::NotEqualString:
        return CompareString(index, kind, *node);
      case Opcode::BuiltinCall:
        return AnalyzeBuiltin(index, kind, *node);
      default:
        return false;
    }
  }

  bool Add(std::size_t index,
           Read read,
           Reg receiver,
           std::uint32_t operand = 0,
           Node result = Node::None) {
    projections_[index] = Projection{.read = read, .receiver = receiver, .operand = operand};
    nodes_[index] = result;
    return true;
  }

  bool Cast(std::size_t index, Node kind) {
    if (kind != Node::Root && kind != Node::Value) {
      return false;
    }
    const auto& instruction = Code(index);
    const auto& type = program_->layouts.types[instruction.index];
    if (type.nullable) {
      return false;
    }
    const auto reg = instruction.lhs;
    if (type.kind == Kind::Array &&
        program_->layouts.arrays[type.index].element.kind == Kind::Dynamic) {
      return Add(index, Read::CastArray, reg, 0,
                 kind == Node::Root ? Node::RootArray : Node::Array);
    }
    if (type.kind == Kind::Int) {
      return Add(index, Read::CastInteger, reg);
    }
    return type.kind == Kind::String && Add(index, Read::CastString, reg, 0, Node::String);
  }

  bool Index(std::size_t index, Node kind, Reg source, Reg subscript, Node result = Node::Value) {
    const auto& instruction = Code(index);
    if (source != instruction.lhs || (kind != Node::RootArray && kind != Node::Array)) {
      return false;
    }
    const auto& index_type = function_->value_types[subscript];
    if (index_type.kind != Kind::Int || index_type.nullable) {
      return false;
    }
    const auto constant = IntConstant(subscript);
    if (constant && *constant >= 0 && *constant <= kMaximumInlineJsonIndex) {
      return Add(index, Read::InlineIndex, source, static_cast<std::uint32_t>(*constant), result);
    }
    if (kind == Node::Array && !constant) {
      return false;
    }
    return Add(index, kind == Node::RootArray && !constant ? Read::RootIndex : Read::Index, source,
               subscript, result);
  }

  bool Place(std::size_t index, Node kind, Reg source) {
    const auto subscript = source + 1;
    if (flow_.values.definitions[subscript].count != 1 ||
        !Index(index, kind, source, subscript, Node::Place)) {
      return false;
    }
    // 位置只捕获数组和下标；实际读取留在方法解析处，保留越界错误与中间副作用的顺序。
    removed_[index] = true;
    return true;
  }

  bool ResolvePlace(std::size_t index, Node kind, Reg source) {
    const auto* nullable = Producer(source + 2, Opcode::LoadBool);
    if (kind != Node::Place || StringConstant(source + 1) != "get" || nullable == nullptr ||
        nullable->immediate != 0) {
      return false;
    }
    dereferences_[index] = Origin(source);
    return Add(index, Read::RequireObject, Code(index).dst, 0, Node::Method);
  }

  bool CompareString(std::size_t index, Node kind, Reg source) {
    const auto& instruction = Code(index);
    const auto other = source == instruction.lhs ? instruction.rhs : instruction.lhs;
    const auto& type = function_->value_types[other];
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
    const auto& type = function_->value_types[other];
    return JsonComparableScalar(type.kind, type.nullable) != JsonScalarKind::Unsupported &&
           Add(index, equal ? Read::ScalarEqual : Read::ScalarNotEqual, source, other);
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
        return (kind == Node::RootArray || kind == Node::Array) && Add(index, Read::Length, source);
      case Builtin::StringLength:
      case Builtin::StringByteLength:
        return kind == Node::String &&
               Add(index, builtin == Builtin::StringLength ? Read::CodePointLength : Read::Length,
                   source);
      case Builtin::DynamicResolveCall:
        return kind == Node::Value && StringConstant(source + 1) == "get" &&
               Add(index, Read::RequireObject, source, 0, Node::Method);
      case Builtin::DynamicIndexPlace:
        return Place(index, kind, source);
      case Builtin::DynamicPlaceResolveCall:
        return ResolvePlace(index, kind, source);
      case Builtin::DynamicMethodCall:
        return kind == Node::Method && Field(index, source);
      default:
        return false;
    }
  }

  std::optional<Reg> TakeSingleArgument(std::size_t call, Reg argument) {
    const auto origin = Origin(argument);
    if (!origin) {
      return std::nullopt;
    }
    const auto& allocation = Code(*origin);
    if (allocation.opcode != Opcode::NewArray || allocation.immediate != 1) {
      return std::nullopt;
    }
    const auto& blocks = flow_.graph.instruction_blocks;
    if (blocks[*origin] != blocks[call]) {
      return std::nullopt;
    }
    removed_[*origin] = true;
    std::optional<Reg> value;
    for (const auto use : uses_[*origin]) {
      if (use.instruction == call && use.reg == argument) {
        continue;
      }
      const auto& instruction = Code(use.instruction);
      if (blocks[use.instruction] != blocks[call] || use.instruction >= call) {
        return std::nullopt;
      }
      removed_[use.instruction] = true;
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
    bool index_root = false;
    for (std::size_t index = 0; index < projections_.size(); ++index) {
      if (removed_[index]) {
        continue;
      }
      const auto& projection = projections_[dereferences_[index].value_or(index)];
      index_root |= projection && projection->read == Read::RootIndex;
    }
    const auto project = [](ir::Instruction& instruction, const Projection& projection) {
      instruction.opcode = Opcode::BuiltinCall;
      instruction.lhs = projection.receiver;
      instruction.rhs = projection.operand;
      instruction.index = static_cast<std::uint32_t>(Builtin::JsonPrivateRead);
      instruction.immediate = static_cast<std::int64_t>(projection.read);
    };
    ir::RewriteInstructions(*function_, [&](std::size_t index, ir::Instruction& instruction,
                                            std::vector<ir::Instruction>& code) {
      if (index == parse) {
        instruction.immediate = static_cast<std::int64_t>(index_root);
        instruction.opcode = Opcode::BuiltinCall;
        instruction.index = static_cast<std::uint32_t>(Builtin::JsonPrivateParse);
      } else if (const auto projection = projections_[index]) {
        if (const auto dereference = dereferences_[index]) {
          auto indexed = instruction;
          project(indexed, *projections_[*dereference]);
          code.push_back(std::move(indexed));
        }
        project(instruction, *projection);
      }
      if (!removed_[index]) {
        code.push_back(std::move(instruction));
      }
    });
  }

  const ir::Program* program_;
  ir::Function* function_;
  ir::FunctionFlow flow_;
  std::vector<std::vector<ir::OriginUse>> uses_;
  std::vector<Node> nodes_;
  std::vector<std::optional<Projection>> projections_;
  std::vector<std::optional<std::size_t>> dereferences_;
  std::vector<bool> removed_;
};

}  // namespace

void BorrowPrivateJsonReads(ir::Program& program) {
  for (auto& function : program.functions) {
    if (ir::CanAnalyzeSynchronousFunction(function) &&
        std::ranges::any_of(function.instructions, [](const auto& instruction) {
          return ir::IsBuiltinCall(instruction, Builtin::JsonStringifyIntegerRecords);
        })) {
      JsonReads(program, function).Rewrite();
    }
  }
}

}  // namespace vela::compiler::aot
