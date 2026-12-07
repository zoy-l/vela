#include "compiler/native/json_record_optimizer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "base/json_decode.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/json_borrow_analysis.h"

namespace vela::compiler::native {
namespace {

using Read = JsonResultRead;
using Reg = ir::RegisterId;
using Kind = frontend::TypeDescriptor::Kind;

std::optional<Read> ResultGetter(std::string_view name, Read node) {
  constexpr std::string_view kGetter = ".$get.";
  const auto separator = name.rfind(kGetter);
  if (separator == std::string_view::npos) {
    return std::nullopt;
  }
  const auto field = name.substr(separator + kGetter.size());
  if (node == Read::Result && name.starts_with("JSONParseResult<")) {
    if (field == "success") {
      return Read::Success;
    }
    if (field == "value") {
      return Read::Value;
    }
    if (field == "error") {
      return Read::Error;
    }
  }
  if (node == Read::Error && name.substr(0, separator) == "JSONParseError") {
    constexpr auto kErrorFields = std::to_array<std::pair<std::string_view, Read>>({
        {"code", Read::Code},
        {"path", Read::Path},
        {"expected", Read::Expected},
        {"actual", Read::Actual},
        {"offset", Read::Offset},
        {"message", Read::Message},
    });
    const std::span error_fields(kErrorFields);
    const auto found = std::ranges::find_if(
        error_fields, [field](const auto& entry) { return entry.first == field; });
    if (found != error_fields.end()) {
      return found->second;
    }
  }
  return std::nullopt;
}

class PrivateJSONResult final {
 public:
  PrivateJSONResult(const ir::Program& program, ir::Function& function)
      : program_(&program),
        function_(&function),
        flow_(ir::AnalyzeFunctionFlow(function, program.functions)),
        nodes_(function.instructions.size()),
        replacements_(function.instructions.size()) {}

  void Rewrite() {
    std::uint32_t parse_plan = 0;
    const auto parse = FindBorrowableJsonParse<JsonParseSelection::Unique>(
        function_->instructions, [&](const auto& instruction) {
          if (instruction.opcode != Opcode::Call) {
            return false;
          }
          const auto& callee = program_->functions[instruction.index];
          const auto plan = callee.json_decode_plan;
          if (!plan || std::ranges::none_of(callee.instructions, [](const auto& code) {
                return ir::IsBuiltinCall(code, Builtin::JsonSafeParse);
              })) {
            return false;
          }
          parse_plan = *plan;
          return true;
        });
    if (!parse) {
      return;
    }
    auto replacement = function_->instructions[*parse];
    replacement.immediate = parse_plan;
    replacement.opcode = Opcode::BuiltinCall;
    replacement.index = static_cast<std::uint32_t>(Builtin::JsonPrivateSafeParse);
    replacements_[*parse] = replacement;
    nodes_[*parse] = Read::Result;
    for (std::size_t index = *parse + 1; index < nodes_.size(); ++index) {
      if (!Analyze(index)) {
        return;
      }
    }
    for (Reg reg = 0; reg < function_->register_count; ++reg) {
      if (Node(reg)) {
        function_->value_types[reg] = {.kind = Kind::Int, .name = frontend::kIntTypeName};
      }
    }
    for (std::size_t index = 0; index < replacements_.size(); ++index) {
      auto& rewritten = replacements_[index];
      if (rewritten) {
        function_->instructions[index] = std::move(*rewritten);
      }
    }
  }

 private:
  [[nodiscard]] std::optional<Read> Node(Reg reg) const {
    const auto origin = flow_.values.OriginDefinition(reg);
    return origin ? nodes_[*origin] : std::nullopt;
  }

  bool Getter(ir::OriginUse use, Read node) {
    const auto [index, source] = use;
    const auto& instruction = function_->instructions[index];
    if (instruction.lhs != source) {
      return false;
    }
    const auto& callee = program_->functions[instruction.index];
    if (callee.parameter_count != 1) {
      return false;
    }
    const auto operation = ResultGetter(callee.name, node);
    if (!operation) {
      return false;
    }
    const auto read = *operation;
    auto replacement = instruction;
    if (read >= Read::Code) {
      replacement.opcode = Opcode::Move;
    } else {
      replacement.opcode = Opcode::BuiltinCall;
      replacement.index = static_cast<std::uint32_t>(Builtin::JsonPrivateResultRead);
      replacement.immediate = static_cast<std::int64_t>(read);
    }
    if (read >= Read::Error) {
      nodes_[index] = operation;
    }
    replacements_[index] = replacement;
    return true;
  }

  bool Compare(ir::OriginUse use, Read node) {
    if (node < Read::Code) {
      return false;
    }
    const auto [index, source] = use;
    const auto& instruction = function_->instructions[index];
    const auto comparison = DecodeJsonComparison(*function_, flow_.values, instruction);
    if (!comparison || (source != comparison->left && source != comparison->right)) {
      return false;
    }
    const auto [opcode, left, right] = *comparison;
    const auto equal =
        opcode == Opcode::EqualString || opcode == Opcode::EqualValue || opcode == Opcode::EqualInt;
    const auto unequal = opcode == Opcode::NotEqualString || opcode == Opcode::NotEqualValue ||
                         opcode == Opcode::NotEqualInt;
    if (!equal && !unequal) {
      return false;
    }
    const auto other = left == source ? right : left;
    const auto& type = function_->value_types[other];
    if (type.kind != Kind::String && type.kind != Kind::Int && type.kind != Kind::Null) {
      return false;
    }
    auto replacement = instruction;
    replacement.opcode = Opcode::BuiltinCall;
    replacement.index = static_cast<std::uint32_t>(Builtin::JsonPrivateErrorCompare);
    const auto encoded_field = 2 * static_cast<std::int64_t>(node);
    replacement.immediate = encoded_field + static_cast<std::int64_t>(unequal);
    replacement.lhs = source;
    replacement.rhs = other;
    replacements_[index] = replacement;
    return true;
  }

  bool Analyze(std::size_t index) {
    const auto& instruction = function_->instructions[index];
    return CheckJsonBorrow(
        instruction, flow_, index, [&](Reg reg) { return Node(reg); },
        [&](ir::OriginUse use, Read node) {
          return instruction.opcode == Opcode::Call ? Getter(use, node) : Compare(use, node);
        });
  }

  const ir::Program* program_;
  ir::Function* function_;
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

}  // namespace vela::compiler::native
