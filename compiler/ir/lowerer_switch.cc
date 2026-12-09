#include "compiler/ir/lowerer.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/ir.h"

namespace vela::ir {

RegisterId Lowerer::LowerConstantLabel(const frontend::Expression& source) {
  return EmitConstantValue(model_.case_values.at(&source), source.location);
}

RegisterId Lowerer::EmitConstantValue(const frontend::ConstantValue& constant,
                                      frontend::SourceLocation location) {
  if (const auto* text = std::get_if<std::string>(&constant)) {
    return EmitStringConstant(*text, location).reg;
  }
  if (const auto* number = std::get_if<double>(&constant)) {
    return EmitDoubleConstant(*number, location).reg;
  }
  if (const auto* boolean = std::get_if<bool>(&constant)) {
    return EmitBooleanConstant(*boolean, location);
  }
  const auto result = AllocateRegister(location);
  if (const auto* integer = std::get_if<std::int64_t>(&constant)) {
    Emit({
        .opcode = Opcode::LoadInt,
        .dst = result,
        .immediate = *integer,
        .location = location,
    });
  } else {
    Emit({.opcode = Opcode::LoadNull, .dst = result, .location = location});
  }
  return result;
}

RegisterId Lowerer::EmitBooleanConstant(bool value, frontend::SourceLocation location) {
  return EmitTemporary(
      {.opcode = Opcode::LoadBool, .immediate = value ? 1 : 0, .location = location});
}

std::size_t Lowerer::LowerLabelMismatch(const LoweredValue& selector,
                                        RegisterId label,
                                        frontend::SourceLocation location) {
  const auto equal = AllocateRegister(location);
  Emit({
      .opcode = SelectEqualityOpcode(frontend::TokenKind::EqualEqual, selector.type),
      .dst = equal,
      .lhs = selector.reg,
      .rhs = label,
      .location = location,
  });
  const auto mismatch = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = equal, .location = location});
  return mismatch;
}

void Lowerer::LowerSwitch(const frontend::Statement& statement) {
  const auto value = LowerExpression(*statement.condition);
  if (model_.non_completing_expressions.contains(statement.condition.get())) {
    return;
  }
  std::vector<std::optional<std::size_t>> entries(statement.cases.size());
  std::optional<std::size_t> default_branch;
  for (std::size_t index = 0; index < statement.cases.size(); ++index) {
    const auto& branch = statement.cases.at(index);
    if (!branch.label) {
      default_branch = index;
      continue;
    }
    const auto label = LowerConstantLabel(*branch.label);
    const auto mismatch = LowerLabelMismatch(value, label, branch.location);
    entries.at(index) = current_function_->instructions.size();
    Emit({.opcode = Opcode::Jump, .location = branch.location});
    BindJump(mismatch);
  }
  const auto unmatched = current_function_->instructions.size();
  Emit({.opcode = Opcode::Jump, .location = statement.location});
  BeginControl(ControlTargets::Kind::Switch);
  for (std::size_t index = 0; index < statement.cases.size(); ++index) {
    const auto target = static_cast<std::uint32_t>(current_function_->instructions.size());
    if (const auto entry = entries.at(index)) {
      current_function_->instructions.at(*entry).index = target;
    }
    if (default_branch == index) {
      current_function_->instructions.at(unmatched).index = target;
    }
    LowerBlock(*statement.cases.at(index).body);
  }
  const auto end = static_cast<std::uint32_t>(current_function_->instructions.size());
  if (!default_branch) {
    current_function_->instructions.at(unmatched).index = end;
  }
  FinishControl(std::nullopt);
}

}  // namespace vela::ir
