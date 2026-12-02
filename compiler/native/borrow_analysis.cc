#include "compiler/native/borrow_analysis.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include <absl/container/flat_hash_map.h>
#include <utility>
#include <vector>

#include "base/callable.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/escape_dataflow.h"

namespace vela::compiler::native {
namespace {

using namespace internal;
using Kind = frontend::TypeDescriptor::Kind;

std::optional<ir::ClassId> BorrowedType(
    const ir::Program& program,
    const ir::Function& function,
    const absl::flat_hash_map<std::string_view, ir::ClassId>& classes,
    std::optional<ir::ClassId> closure) {
  if (function.parameter_count == 0 || function.is_async || !function.native_symbol.empty() ||
      function.is_generated_constructor || function.instructions.empty()) {
    return std::nullopt;
  }
  const auto& parameter = function.value_types.front();
  const auto environment = parameter.kind == Kind::Function && closure.has_value();
  if ((parameter.kind != Kind::Class && !environment) || parameter.nullable) {
    return std::nullopt;
  }
  for (std::size_t index = 1; index < function.parameter_count; ++index) {
    const auto& type = function.value_types.at(index);
    const auto kind = type.kind;
    if ((kind == Kind::Class && type.value_layout == nullptr) || kind == Kind::Interface ||
        kind == Kind::Dynamic || kind == Kind::Function) {
      return std::nullopt;
    }
  }
  if (environment) {
    return closure;
  }
  const auto found = classes.find(parameter.name);
  if (found == classes.end()) {
    return std::nullopt;
  }
  const auto& type = program.classes.at(found->second);
  if (type.kind != ir::Class::Kind::Instance || type.callable || type.field_types.empty()) {
    return std::nullopt;
  }
  return found->second;
}

// 此入口不传播栈记录。字段本身可以保存真实托管引用，但不能写入参数的虚拟身份。
bool IsBorrowedUse(const EscapePlan& plan,
                   const ir::Program& program,
                   const ir::Instruction& instruction,
                   const ir::RegisterAccess& access,
                   const State& values) {
  bool has_alias = false;
  bool ambiguous = false;
  ir::ForEachUse(instruction, access, [&](ir::RegisterId reg) {
    const auto& value = values.at(reg);
    has_alias = has_alias || value.objects != 0;
    ambiguous = ambiguous || (value.objects != 0 && !Object(value));
  });
  if (!has_alias) {
    return true;
  }
  return !ambiguous && !NeedsHeap(plan, program, instruction, values) &&
         (instruction.opcode != Opcode::SetField || values.at(instruction.lhs).objects == 0);
}

ir::Instruction BorrowedInstruction(const EscapePlan& plan,
                                    const ir::Program& program,
                                    const ir::Instruction& original,
                                    const State& values,
                                    ir::RegisterId marker) {
  auto instruction = original;
  const auto left = Object(values.at(original.lhs));
  const auto destination = Object(values.at(original.dst));
  if (original.opcode == Opcode::GetField && left) {
    instruction.opcode = Opcode::Move;
    const auto& receiver = plan.allocations[*left];
    if (ScalarObject(plan, values[receiver.state_offset + original.index])) {
      instruction.opcode = Opcode::LoadNull;
    } else {
      instruction.lhs = receiver.fields[original.index];
    }
  } else if (original.opcode == Opcode::SetField && destination) {
    instruction.opcode = Opcode::Move;
    instruction.dst = plan.allocations[*destination].fields[original.index];
  } else if (original.opcode == Opcode::IsType && left) {
    if (const auto match = TestVirtualType(program, plan.allocations.at(*left), original.index)) {
      instruction.opcode = Opcode::LoadBool;
      instruction.immediate = static_cast<std::int64_t>(*match);
    }
  } else if ((original.opcode == Opcode::EqualValue || original.opcode == Opcode::NotEqualValue) &&
             left) {
    instruction.opcode = Opcode::LoadBool;
    instruction.immediate = static_cast<std::int64_t>((left == Object(values[original.rhs])) ==
                                                      (original.opcode == Opcode::EqualValue));
  } else if ((original.opcode == Opcode::Move || original.opcode == Opcode::CheckedCast ||
              original.opcode == Opcode::JumpIfNull) &&
             left) {
    instruction.opcode = Opcode::LoadNull;
    if (original.opcode == Opcode::JumpIfNull) {
      instruction.dst = marker;
    }
  }
  return instruction;
}

std::optional<BorrowedFunction> PlanBorrow(const ir::Program& program,
                                           const ir::Function& source,
                                           BorrowedLayout layout) {
  EscapePlan plan(source);
  auto fields = program.classes.at(layout.type).field_types;
  std::size_t cells = 0;
  for (const auto cell : layout.capture_cells) {
    cells += static_cast<std::size_t>(cell.has_value());
  }
  if (cells >= std::numeric_limits<std::uint64_t>::digits) {
    return std::nullopt;
  }
  const auto state_size = source.register_count + fields.size() + cells + 2;
  plan.borrowed_field_slots.resize(state_size);
  plan.mutable_borrowed_field_slots.resize(state_size);
  const auto graph = ir::BuildFlowGraph(source);
  if (state_size * graph.blocks.size() > kMaximumStateCells) {
    return std::nullopt;
  }
  plan.allocations.push_back({
      .type = layout.type,
      .fields = std::vector<ir::RegisterId>(fields.size()),
      .state_offset = source.register_count,
  });
  State entry(state_size);
  entry.front() = {.objects = 1, .other = false, .initialized = true};
  for (std::size_t field = 0; field < fields.size(); ++field) {
    const auto reg = static_cast<ir::RegisterId>(source.register_count + field);
    plan.allocations.front().fields[field] = reg;
    plan.borrowed_field_slots[reg] = static_cast<std::uint32_t>(field);
    plan.borrowed_fields.push_back(reg);
    auto& value = entry[reg];
    value.initialized = true;
    if (const auto cell = layout.capture_cells[field]) {
      const auto child = plan.allocations.size();
      const auto offset = source.register_count + fields.size() + child - 1;
      value = {.objects = std::uint64_t{1} << child, .other = false, .initialized = true};
      entry[offset].initialized = true;
      plan.allocations.push_back({.type = *cell, .fields = {reg}, .state_offset = offset});
      fields[field] = {.kind = Kind::Dynamic, .name = frontend::kDynamicTypeName};
      plan.mutable_borrowed_field_slots[reg] = 1;
    }
  }
  const auto marker = static_cast<ir::RegisterId>(source.register_count + fields.size());
  std::vector<std::pair<std::size_t, ir::Instruction>> changes;
  const std::vector<std::optional<std::size_t>> allocations(source.instructions.size());
  const auto accesses = ir::AnalyzeRegisterAccesses(source, program.functions);
  const auto states =
      Solve(source, program, graph, accesses, allocations, plan, state_size, std::move(entry));
  for (std::size_t index = 0; index < graph.blocks.size(); ++index) {
    auto values = states.at(index).reached ? states.at(index).values : State(state_size);
    const auto& block = graph.blocks.at(index);
    for (auto position = block.begin; position < block.end; ++position) {
      const auto& original = source.instructions.at(position);
      const auto& access = accesses[position];
      if (!IsBorrowedUse(plan, program, original, access, values)) {
        return std::nullopt;
      }
      const auto replacement = BorrowedInstruction(plan, program, original, values, marker);
      if (replacement.opcode != original.opcode) {
        changes.emplace_back(position, replacement);
      }
      Transfer(original, access, std::nullopt, plan, program, values);
    }
  }
  auto& rewritten = plan.function.Rewrite();
  rewritten.register_count = marker + 1;
  rewritten.value_types.insert(rewritten.value_types.end(), fields.begin(), fields.end());
  rewritten.value_types.push_back({.kind = Kind::Null, .name = frontend::kNullTypeName});
  for (const auto& [position, instruction] : changes) {
    rewritten.instructions[position] = instruction;
  }
  plan.ResetOrigins();
  plan.allocations.clear();
  return BorrowedFunction{.layout = std::move(layout), .plan = std::move(plan)};
}

}  // namespace

std::vector<std::optional<BorrowedFunction>> PlanBorrows(const ir::Program& program) {
  std::vector<std::optional<BorrowedFunction>> result(program.functions.size());
  if (program.native_mode != NativeProgramMode::Closed) {
    return result;
  }
  absl::flat_hash_map<std::string_view, ir::ClassId> classes;
  classes.reserve(program.classes.size());
  std::vector<std::optional<ir::ClassId>> closures(program.functions.size());
  std::vector<std::size_t> closure_layouts(program.functions.size());
  for (std::size_t index = 0; index < program.classes.size(); ++index) {
    const auto& type = program.classes[index];
    const auto class_id = static_cast<ir::ClassId>(index);
    classes.emplace(type.name, class_id);
    if (type.callable && type.callable->mode == CallableMode::Closure) {
      const auto target = type.callable->function;
      auto& closure = closures[target];
      if (++closure_layouts[target] == 1) {
        closure = class_id;
      } else {
        closure.reset();
      }
    }
  }
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto& function = program.functions.at(index);
    if (const auto type = BorrowedType(program, function, classes, closures[index])) {
      const auto& owner = program.classes[*type];
      BorrowedLayout layout{
          .type = *type,
          .capture_cells = std::vector<std::optional<ir::ClassId>>(owner.field_types.size()),
      };
      if (owner.callable) {
        for (std::size_t field = 0; field < owner.field_types.size(); ++field) {
          const auto& captured = owner.field_types[field];
          if (captured.kind == Kind::Class && !captured.nullable &&
              captured.name == ir::kCaptureCellName) {
            layout.capture_cells[field] = classes.at(captured.name);
          }
        }
      }
      result.at(index) = PlanBorrow(program, function, std::move(layout));
    }
  }
  return result;
}

}  // namespace vela::compiler::native
