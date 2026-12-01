#include "compiler/aot/json_record_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "base/builtin.h"
#include "base/json_decode.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::aot {
namespace {

using Read = JsonResultRead;
using Reg = ir::RegisterId;
using Kind = frontend::TypeDescriptor::Kind;

class PrivateJSONResult final {
 public:
  PrivateJSONResult(const ir::Program& program, ir::Function& function)
      : program_(program),
        function_(function),
        flow_(ir::AnalyzeFunctionFlow(function, program.functions)),
        nodes_(function.instructions.size()),
        replacements_(function.instructions.size()) {}

  void Rewrite() {
    std::optional<std::size_t> parse;
    for (std::size_t index = 0; index < nodes_.size(); ++index) {
      const auto& instruction = function_.instructions[index];
      if (instruction.opcode != Opcode::Call) {
        continue;
      }
      const auto& callee = program_.functions[instruction.index];
      if (callee.json_decode_plan && std::ranges::any_of(callee.instructions, [](const auto& code) {
            return ir::IsBuiltinCall(code, Builtin::JsonSafeParse);
          })) {
        if (parse) {
          return;
        }
        parse = index;
      }
    }
    if (!parse) {
      return;
    }
    for (std::size_t index = *parse + 1; index < nodes_.size(); ++index) {
      if (ir::IsBackJump(function_.instructions[index], *parse)) {
        return;
      }
    }
    auto replacement = function_.instructions[*parse];
    replacement.immediate = *program_.functions[replacement.index].json_decode_plan;
    replacement.opcode = Opcode::BuiltinCall;
    replacement.index = static_cast<std::uint32_t>(Builtin::JsonPrivateSafeParse);
    replacements_[*parse] = replacement;
    nodes_[*parse] = Read::Result;
    for (std::size_t index = *parse + 1; index < nodes_.size(); ++index) {
      if (!Analyze(index)) {
        return;
      }
    }
    for (Reg reg = 0; reg < function_.register_count; ++reg) {
      if (Node(reg)) {
        function_.value_types[reg] = {.kind = Kind::Int, .name = frontend::kIntTypeName};
      }
    }
    for (std::size_t index = 0; index < replacements_.size(); ++index) {
      if (replacements_[index]) {
        function_.instructions[index] = *replacements_[index];
      }
    }
  }

 private:
  std::optional<Read> Node(Reg reg) const {
    const auto origin = flow_.values.OriginDefinition(reg);
    return origin ? nodes_[*origin] : std::nullopt;
  }

  bool Getter(std::size_t index, Reg source, Read node) {
    const auto& instruction = function_.instructions[index];
    if (instruction.lhs != source) {
      return false;
    }
    const auto& callee = program_.functions[instruction.index];
    if (callee.parameter_count != 1) {
      return false;
    }
    const std::string_view name = callee.name;
    std::optional<Read> operation;
    if (node == Read::Result && name.starts_with("JSONParseResult<")) {
      if (name.ends_with(".$get.success"))
        operation = Read::Success;
      if (name.ends_with(".$get.value"))
        operation = Read::Value;
      if (name.ends_with(".$get.error"))
        operation = Read::Error;
    } else if (node == Read::Error && name.starts_with("JSONParseError.$get.")) {
      const auto field = name.substr(std::string_view("JSONParseError.$get.").size());
      if (field == "code")
        operation = Read::Code;
      if (field == "path")
        operation = Read::Path;
      if (field == "expected")
        operation = Read::Expected;
      if (field == "actual")
        operation = Read::Actual;
      if (field == "offset")
        operation = Read::Offset;
      if (field == "message")
        operation = Read::Message;
    }
    if (!operation) {
      return false;
    }
    auto replacement = instruction;
    if (*operation >= Read::Code) {
      replacement.opcode = Opcode::Move;
      nodes_[index] = *operation;
    } else {
      replacement.opcode = Opcode::BuiltinCall;
      replacement.index = static_cast<std::uint32_t>(Builtin::JsonPrivateResultRead);
      replacement.immediate = static_cast<std::int64_t>(*operation);
      if (*operation == Read::Error) {
        nodes_[index] = Read::Error;
      }
    }
    replacements_[index] = replacement;
    return true;
  }

  bool Compare(std::size_t index, Reg source, Read node) {
    if (node < Read::Code) {
      return false;
    }
    const auto& instruction = function_.instructions[index];
    auto opcode = instruction.opcode;
    auto left = instruction.lhs;
    auto right = instruction.rhs;
    if (ir::IsBuiltinCall(instruction, Builtin::DynamicBinary)) {
      const auto origin = flow_.values.OriginDefinition(left);
      if (!origin || function_.instructions[*origin].opcode != Opcode::LoadInt) {
        return false;
      }
      opcode = static_cast<Opcode>(function_.instructions[*origin].immediate);
      right = left + 2;
      ++left;
    }
    const auto equal =
        opcode == Opcode::EqualString || opcode == Opcode::EqualValue || opcode == Opcode::EqualInt;
    const auto unequal = opcode == Opcode::NotEqualString || opcode == Opcode::NotEqualValue ||
                         opcode == Opcode::NotEqualInt;
    if (!equal && !unequal) {
      return false;
    }
    const auto other = left == source ? right : left;
    const auto& type = function_.value_types[other];
    if (type.kind != Kind::String && type.kind != Kind::Int && type.kind != Kind::Null) {
      return false;
    }
    auto replacement = instruction;
    replacement.opcode = Opcode::BuiltinCall;
    replacement.index = static_cast<std::uint32_t>(Builtin::JsonPrivateErrorCompare);
    replacement.immediate =
        (static_cast<std::int64_t>(node) << 1) | static_cast<std::int64_t>(unequal);
    replacement.lhs = source;
    replacement.rhs = other;
    replacements_[index] = replacement;
    return true;
  }

  bool Analyze(std::size_t index) {
    const auto& instruction = function_.instructions[index];
    std::optional<Reg> source;
    std::size_t count = 0;
    ir::ForEachUse(instruction, flow_.accesses[index], [&](Reg reg) {
      if (Node(reg)) {
        source = reg;
        ++count;
      }
    });
    if (count == 0)
      return true;
    if (count != 1)
      return false;
    if (instruction.opcode == Opcode::Move) {
      return flow_.values.OriginDefinition(instruction.dst) ==
             flow_.values.OriginDefinition(*source);
    }
    const auto node = *Node(*source);
    return instruction.opcode == Opcode::Call ? Getter(index, *source, node)
                                              : Compare(index, *source, node);
  }

  const ir::Program& program_;
  ir::Function& function_;
  ir::FunctionFlow flow_;
  std::vector<std::optional<Read>> nodes_;
  std::vector<std::optional<ir::Instruction>> replacements_;
};

}  // namespace

void BorrowPrivateJSONResults(ir::Program& program) {
  for (auto& function : program.functions) {
    if (ir::CanAnalyzeSynchronousFunction(function)) {
      PrivateJSONResult(program, function).Rewrite();
    }
  }
}

}  // namespace vela::compiler::aot
