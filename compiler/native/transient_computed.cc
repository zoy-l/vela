#include "compiler/native/transient_computed.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/opcode.h"
#include "base/reactivity.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/native_image_data.h"

namespace vela::compiler::native {
namespace {

using Kind = frontend::TypeDescriptor::Kind;

struct TransientRead final {
  std::size_t begin;
  std::size_t read;
  std::size_t constructor;
  std::uint32_t getter;
  std::uint32_t callback;
  std::vector<std::size_t> captures;
  std::vector<std::size_t> omitted;
};

bool IsFieldStore(const ir::Instruction& store) {
  return store.opcode == Opcode::SetField && !store.field_declaration && !store.inline_value;
}

bool IsStore(const ir::Instruction& store,
             ir::RegisterId receiver,
             ir::RegisterId value,
             std::uint32_t field) {
  return IsFieldStore(store) && store.dst == receiver && store.lhs == value && store.index == field;
}

std::optional<std::uint32_t> FindGetter(const ir::Program& program,
                                        const FieldTargets& fields,
                                        const ir::Class& owner,
                                        const ir::Function& initializer,
                                        std::uint32_t computed_slot) {
  constexpr std::size_t kAllocationAndStoreCount = 5;
  const auto code = std::span(initializer.instructions);
  if (!initializer.is_generated_constructor || initializer.parameter_count != 1 ||
      !ir::CanAnalyzeSynchronousFunction(initializer) ||
      initializer.value_types.front().name != owner.name ||
      code.size() <= kAllocationAndStoreCount || code.back().opcode != Opcode::Return ||
      code[0].opcode != Opcode::NewInstance || code[2].opcode != Opcode::NewInstance ||
      program.classes[code[2].index].name != ir::kComputedCellName) {
    return {};
  }
  const auto& callable = program.classes[code[0].index].callable;
  const auto& head = code[0];
  const auto& cell = code[2];
  if (!callable || callable->mode != CallableMode::Closure || !IsStore(code[1], head.dst, 0, 0) ||
      !IsStore(code[3], cell.dst, head.dst,
               static_cast<std::uint32_t>(ComputedStorageField::Function)) ||
      !IsStore(code[4], 0, cell.dst, computed_slot) ||
      !std::ranges::all_of(
          code.first(code.size() - 1).subspan(kAllocationAndStoreCount),
          [](const auto& instruction) { return instruction.opcode == Opcode::LoadNull; }) ||
      !IsForwardedComputedGetter(program, fields, callable->function)) {
    return {};
  }
  const auto& getter = program.functions[callable->function];
  return getter.value_types[getter.instructions[1].lhs].name == owner.name
             ? std::optional(callable->function)
             : std::nullopt;
}

struct ReceiverUses final {
  std::size_t initializer;
  std::size_t constructor;
};

struct ReadAnalysis final {
  ReadAnalysis(const ir::Program& source_program,
               const FieldTargets& field_targets,
               const ir::Function& body,
               const ir::FunctionFlow& body_flow,
               std::span<const std::vector<ir::OriginUse>> origin_uses,
               std::span<const std::optional<BorrowedLayout>> borrowed_layouts)
      : program(&source_program),
        fields(&field_targets),
        function(&body),
        flow(&body_flow),
        uses(origin_uses),
        borrows(borrowed_layouts) {}

  const ir::Program* program;
  const FieldTargets* fields;
  const ir::Function* function;
  const ir::FunctionFlow* flow;
  std::span<const std::vector<ir::OriginUse>> uses;
  std::span<const std::optional<BorrowedLayout>> borrows;

  std::optional<ReceiverUses> FindReceiverUses(TransientRead& plan) const {
    const auto& code = function->instructions;
    std::optional<std::size_t> initializer;
    std::optional<std::size_t> constructor;
    for (const auto& use : uses[plan.begin]) {
      const auto index = use.instruction;
      const auto& instruction = code[index];
      if (index < plan.begin || index > plan.read) {
        return {};
      }
      if (instruction.opcode == Opcode::Move &&
          flow->values.OriginDefinition(instruction.dst) == plan.begin) {
        plan.omitted.push_back(index);
      } else if (!initializer && IsFieldStore(instruction) && instruction.dst == use.reg) {
        initializer = index;
      } else if (!constructor && instruction.opcode == Opcode::Call && instruction.lhs == use.reg) {
        constructor = index;
      } else if (index != plan.read || instruction.lhs != use.reg) {
        return {};
      }
    }
    return initializer && constructor && *initializer < *constructor && *constructor < plan.read
               ? std::optional(
                     ReceiverUses{.initializer = *initializer, .constructor = *constructor})
               : std::nullopt;
  }

  std::optional<std::uint32_t> FindCallback(TransientRead& plan, std::size_t initializer) const {
    const auto& code = function->instructions;
    const auto closure = flow->values.OriginDefinition(code[initializer].lhs);
    if (!closure || *closure <= plan.begin || *closure >= initializer ||
        code[*closure].opcode != Opcode::NewInstance) {
      return {};
    }
    const auto type = code[*closure].index;
    const auto& closure_type = program->classes[type];
    const auto& callable = closure_type.callable;
    if (!callable || callable->mode != CallableMode::Closure) {
      return {};
    }
    const auto callback = callable->function;
    const auto& layout = borrows[callback];
    const auto& callee = program->functions[callback];
    if (!layout || layout->type != type || callee.parameter_count != 1 ||
        callee.return_type.kind != Kind::Double || callee.return_type.nullable ||
        std::ranges::any_of(layout->capture_cells,
                            [](const auto& cell) { return cell.has_value(); })) {
      return {};
    }
    plan.captures.assign(layout->capture_cells.size(), initializer);
    plan.omitted.push_back(*closure);
    for (const auto& use : uses[*closure]) {
      const auto index = use.instruction;
      const auto& instruction = code[index];
      if (index <= *closure || index > initializer) {
        return {};
      }
      if (index == initializer && instruction.lhs == use.reg) {
        continue;
      }
      if (instruction.opcode == Opcode::Move &&
          flow->values.OriginDefinition(instruction.dst) == closure) {
        plan.omitted.push_back(index);
        continue;
      }
      if (!IsFieldStore(instruction) || instruction.dst != use.reg ||
          instruction.index >= plan.captures.size() ||
          plan.captures[instruction.index] != initializer) {
        return {};
      }
      const auto& field_type = closure_type.field_types[instruction.index];
      if (!frontend::IsSameType(field_type, function->value_types[instruction.lhs])) {
        return {};
      }
      plan.captures[instruction.index] = index;
    }
    return std::ranges::contains(plan.captures, initializer) ? std::nullopt
                                                             : std::optional(callback);
  }

  [[nodiscard]] std::optional<std::uint32_t> ReadSlot(const ir::Class& owner,
                                                      ir::RegisterId reg) const {
    const auto definition = flow->values.OriginDefinition(reg);
    if (!definition) {
      return {};
    }
    const auto& ordinal = function->instructions[*definition];
    if (ordinal.opcode != Opcode::LoadInt || ordinal.immediate < 0) {
      return {};
    }
    std::uint32_t offset = 0;
    for (std::uint32_t slot = 0; slot < owner.fields.size(); ++slot) {
      if (owner.fields[slot].reactivity == Reactivity::Computed &&
          std::cmp_equal(offset, ordinal.immediate)) {
        return slot;
      }
      offset += ir::FieldSlotCount(owner.field_types[slot]);
    }
    return {};
  }

  [[nodiscard]] bool IsIsolatedRegion(const TransientRead& plan) const {
    for (auto index = plan.begin + 1; index < plan.read; ++index) {
      const auto& instruction = function->instructions[index];
      if (instruction.construction || instruction.completes_construction ||
          instruction.no_normal_return) {
        return false;
      }
      if (index == plan.constructor || std::ranges::contains(plan.omitted, index) ||
          std::ranges::contains(plan.captures, index)) {
        continue;
      }
      // 任意其他求值都留给普通构造和读取，避免在分支中移动求值或改变捕获顺序。
      switch (instruction.opcode) {
        case Opcode::LoadInt:
        case Opcode::LoadDouble:
        case Opcode::LoadNull:
        case Opcode::LoadBool:
        case Opcode::Move:
          if (ir::AnalyzeEffects(*function, instruction).IsRemovable()) {
            continue;
          }
          [[fallthrough]];
        default:
          return false;
      }
    }
    return true;
  }

  [[nodiscard]] std::optional<TransientRead> FindRead(std::size_t index, std::size_t first) const {
    const auto& code = function->instructions;
    const auto& read = code[index];
    const auto& type = function->value_types[read.dst];
    const auto begin = flow->values.OriginDefinition(read.lhs);
    if (!begin || *begin < first || *begin >= index ||
        index - *begin > kMaximumInlineInstructions ||
        flow->graph.instruction_blocks[*begin] != flow->graph.instruction_blocks[index] ||
        code[*begin].opcode != Opcode::NewInstance || code[*begin].construction ||
        type.kind != Kind::Double || type.nullable) {
      return {};
    }
    const auto& owner = program->classes[code[*begin].index];
    if (owner.kind != ir::Class::Kind::Instance || owner.callable) {
      return {};
    }
    const auto slot = ReadSlot(owner, read.lhs + 2);
    if (!slot) {
      return {};
    }
    TransientRead plan{
        .begin = *begin,
        .read = index,
        .constructor = 0,
        .getter = 0,
        .callback = 0,
        .captures = {},
        .omitted = {*begin},
    };
    const auto receiver = FindReceiverUses(plan);
    if (!receiver) {
      return {};
    }
    const auto& constructor = program->functions[code[receiver->constructor].index];
    const auto getter = FindGetter(*program, *fields, owner, constructor, *slot);
    if (!getter ||
        program->functions[*getter].instructions[1].index != code[receiver->initializer].index) {
      return {};
    }
    plan.constructor = receiver->constructor;
    plan.getter = *getter;
    plan.omitted.push_back(receiver->initializer);
    const auto callback = FindCallback(plan, receiver->initializer);
    if (!callback || !IsIsolatedRegion(plan)) {
      return {};
    }
    plan.callback = *callback;
    return plan;
  }
};

ir::Instruction CallVariant(const ir::Instruction& source,
                            std::uint32_t target,
                            std::uint32_t callback,
                            ir::RegisterId captures,
                            std::size_t count) {
  return {
      .opcode = Opcode::CallTransientComputed,
      .dst = source.dst,
      .lhs = captures,
      .rhs = callback,
      .immediate = static_cast<std::int64_t>(count),
      .index = target,
      .location = source.location,
      .handler = source.handler,
  };
}

struct Branches final {
  std::size_t condition;
  std::size_t skip_ordinary;
  std::size_t ordinary;
};

Branches EmitTransientRegion(ir::Function& function,
                             std::vector<std::size_t>& origins,
                             std::span<const ir::Instruction> original,
                             const TransientRead& plan) {
  auto& output = function.instructions;
  const auto append = [&](std::size_t origin, const ir::Instruction& instruction) {
    origins.push_back(origin);
    output.push_back(instruction);
  };
  const auto condition = function.register_count++;
  function.value_types.push_back({.kind = Kind::Bool, .name = frontend::kBoolTypeName});
  const auto captures = function.register_count;
  for (const auto capture : plan.captures) {
    auto type = function.value_types[original[capture - plan.begin].lhs];
    function.value_types.push_back(std::move(type));
    ++function.register_count;
  }
  append(plan.begin, {
                         .opcode = Opcode::CheckTransientComputed,
                         .dst = condition,
                         .location = original.front().location,
                     });
  const auto branch = output.size();
  append(plan.begin,
         {.opcode = Opcode::JumpIfFalse, .lhs = condition, .location = original.front().location});
  for (auto index = plan.begin + 1; index < plan.read; ++index) {
    const auto& source = original[index - plan.begin];
    if (index == plan.constructor) {
      // 生成构造的分配已消除，调用仍执行原来的栈深度检查和异常边。
      append(index, CallVariant(source, source.index, kInvalidFunctionTarget, 0, 0));
    } else if (const auto found = std::ranges::find(plan.captures, index);
               found != plan.captures.end()) {
      append(index,
             {
                 .opcode = Opcode::Move,
                 .dst = captures + static_cast<ir::RegisterId>(found - plan.captures.begin()),
                 .lhs = source.lhs,
                 .location = source.location,
             });
    } else if (!std::ranges::contains(plan.omitted, index)) {
      append(index, source);
    }
  }
  append(plan.read,
         CallVariant(original.back(), plan.getter, plan.callback, captures, plan.captures.size()));
  const auto skip = output.size();
  append(plan.read, {.opcode = Opcode::Jump, .location = original.back().location});
  return {.condition = branch, .skip_ordinary = skip, .ordinary = output.size()};
}

void RewriteReads(EscapePlan& plan, std::span<const TransientRead> reads) {
  auto& function = plan.function.Rewrite();
  auto original = std::exchange(function.instructions, {});
  auto& output = function.instructions;
  auto& origins = plan.origins;
  origins.clear();
  output.reserve(original.size());
  origins.reserve(original.size());
  std::vector<std::uint32_t> targets(original.size() + 1);
  std::vector<Branches> branches;
  std::size_t next = 0;
  for (std::size_t index = 0; index < original.size(); ++index) {
    targets[index] = static_cast<std::uint32_t>(output.size());
    if (next != reads.size() && reads[next].begin == index) {
      const auto& read = reads[next++];
      branches.push_back(EmitTransientRegion(
          function, origins, std::span(original).subspan(read.begin, read.read - read.begin + 1),
          read));
    }
    output.push_back(std::move(original[index]));
    origins.push_back(index);
  }
  targets.back() = static_cast<std::uint32_t>(output.size());
  ir::RemapJumpTargets(function, targets);
  for (std::size_t index = 0; index < reads.size(); ++index) {
    const auto& branch = branches[index];
    output[branch.condition].index = static_cast<std::uint32_t>(branch.ordinary);
    output[branch.skip_ordinary].index = targets[reads[index].read + 1];
  }
}

}  // namespace

void LowerTransientComputedReads(EscapePlan& plan,
                                 const ir::Program& program,
                                 const FieldTargets& fields) {
  const auto& source = plan.function.get();
  const auto is_computed_read = [](const auto& instruction) {
    return ir::IsBuiltinCall(instruction, Builtin::ReactiveReadComputedField);
  };
  if (plan.borrowable.empty() || !ir::CanAnalyzeSynchronousFunction(source) ||
      std::ranges::none_of(source.instructions, is_computed_read)) {
    return;
  }
  const auto flow = ir::AnalyzeFunctionFlow(source, program.functions);
  const auto uses = ir::FindOriginUses(source, flow);
  const ReadAnalysis analysis(program, fields, source, flow, uses, plan.borrowable);
  std::vector<TransientRead> reads;
  std::size_t first = 0;
  for (std::size_t index = 0; index < source.instructions.size(); ++index) {
    if (!is_computed_read(source.instructions[index])) {
      continue;
    }
    if (auto read = analysis.FindRead(index, first)) {
      reads.push_back(std::move(*read));
      first = index + 1;
    }
  }
  if (!reads.empty()) {
    RewriteReads(plan, reads);
  }
}

}  // namespace vela::compiler::native
