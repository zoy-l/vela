#include "compiler/aot/record_array_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/declaration.h"
#include "base/layout_description.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"

namespace vela::compiler::aot {
namespace {

using Kind = frontend::TypeDescriptor::Kind;

struct RecordAnalysis final {
  ir::FunctionFlow flow;
  std::vector<std::vector<ir::OriginUse>> uses;
  std::vector<std::size_t> borrow_barriers;
};

RecordAnalysis AnalyzeRecords(const ir::Function& function,
                              std::span<const ir::Function> functions) {
  auto flow = ir::AnalyzeFunctionFlow(function, functions);
  auto uses = ir::FindOriginUses(function, flow);
  RecordAnalysis analysis{
      .flow = std::move(flow),
      .uses = std::move(uses),
      .borrow_barriers = {0},
  };
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions[index];
    const auto barrier =
        ir::IsBackJump(instruction, index) || instruction.opcode == Opcode::Return ||
        (instruction.opcode != Opcode::GetField && instruction.opcode != Opcode::SetField &&
         ir::AnalyzeEffects(function, instruction, analysis.flow.accesses[index])
             .MayCollectOnSuccess());
    analysis.borrow_barriers.push_back(analysis.borrow_barriers.back() +
                                       static_cast<std::size_t>(barrier));
  }
  return analysis;
}

struct RecordArray final {
  std::uint32_t global;
  std::uint32_t initializer;
  std::size_t allocation;
  std::uint32_t array_type;
  std::uint32_t type;
};

bool IsRecordClass(const ir::Class& type, const ir::Program& program) {
  return type.kind == ir::Class::Kind::Instance && !type.callable && !type.field_types.empty() &&
         std::ranges::all_of(type.field_types,
                             [](const auto& field) {
                               return !field.nullable &&
                                      (field.kind == Kind::Int || field.kind == Kind::Double);
                             }) &&
         (type.constructor == kInvalidFunctionTarget ||
          ir::IsTrivialConstructor(program.functions[type.constructor]));
}

std::optional<RecordArray> FindRecordArray(const ir::Program& program, std::uint32_t global) {
  const auto initializer = program.global_initializers[global];
  const auto& function = program.functions[initializer];
  if (!std::ranges::any_of(function.instructions, [](const auto& instruction) {
        return instruction.opcode == Opcode::NewArray && instruction.immediate == 0;
      })) {
    return std::nullopt;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(function, program.functions);
  const auto flow = ir::AnalyzeRegisterFlow(function, accesses);
  std::optional<std::size_t> origin;
  for (const auto& instruction : function.instructions) {
    if (instruction.opcode == Opcode::Return) {
      const auto source = flow.OriginDefinition(instruction.dst);
      if (!source || (origin && origin != source)) {
        return std::nullopt;
      }
      origin = source;
    } else if (instruction.opcode != Opcode::NewArray && instruction.opcode != Opcode::Move &&
               instruction.opcode != Opcode::LoadNull) {
      return std::nullopt;
    }
  }
  if (!origin) {
    return std::nullopt;
  }
  const auto& allocation = function.instructions[*origin];
  if (allocation.opcode != Opcode::NewArray || allocation.immediate != 0) {
    return std::nullopt;
  }
  const auto& element =
      program.layouts.arrays[program.layouts.array_types[allocation.index]].element;
  if (element.kind != layout::Type::Kind::Class || element.nullable ||
      !IsRecordClass(program.classes[element.index], program)) {
    return std::nullopt;
  }
  return RecordArray{
      .global = global,
      .initializer = initializer,
      .allocation = *origin,
      .array_type = allocation.index,
      .type = element.index,
  };
}

bool IsArrayOrigin(const ir::Function& function,
                   const ir::RegisterFlow& flow,
                   std::size_t function_index,
                   const RecordArray& array,
                   ir::RegisterId reg) {
  const auto source = flow.OriginDefinition(reg);
  if (!source) {
    return false;
  }
  const auto& instruction = function.instructions[*source];
  return (instruction.opcode == Opcode::GetGlobal && instruction.index == array.global) ||
         (function_index == array.initializer && *source == array.allocation);
}

bool HasFieldOnlyUses(const ir::Function& function,
                      const RecordAnalysis& analysis,
                      std::size_t origin,
                      const ir::Class& type) {
  auto last = origin;
  const auto block = analysis.flow.graph.instruction_blocks[origin];
  for (const auto& use : analysis.uses[origin]) {
    const auto index = use.instruction;
    const auto reg = use.reg;
    const auto& instruction = function.instructions[index];
    if (index <= origin || analysis.flow.graph.instruction_blocks[index] != block) {
      return false;
    }
    last = std::max(last, index);
    const auto move = instruction.opcode == Opcode::Move && instruction.lhs == reg &&
                      analysis.flow.values.OriginDefinition(instruction.dst) == origin;
    const auto field = instruction.index < type.field_types.size() &&
                       ((instruction.opcode == Opcode::GetField && instruction.lhs == reg) ||
                        (instruction.opcode == Opcode::SetField && instruction.dst == reg));
    if (!move && !field) {
      return false;
    }
  }
  // 队列动作可在安全点重入并改变数组；元素借用不能跨回边、返回轮询或运行时调用。
  return analysis.borrow_barriers[last + 1] == analysis.borrow_barriers[origin + 1];
}

bool HasExclusiveInitializedUses(const ir::Program& program,
                                 const ir::Function& function,
                                 const RecordAnalysis& analysis,
                                 std::size_t source,
                                 const RecordArray& array,
                                 std::size_t push) {
  const auto& appended = function.instructions[push];
  const auto block = analysis.flow.graph.instruction_blocks[source];
  const auto& type = program.classes[array.type];
  std::vector<bool> initialized(type.field_types.size());
  for (const auto& use : analysis.uses[source]) {
    const auto index = use.instruction;
    const auto reg = use.reg;
    const auto& instruction = function.instructions[index];
    if (index <= source || index > push || analysis.flow.graph.instruction_blocks[index] != block) {
      return false;
    }
    switch (instruction.opcode) {
      case Opcode::Move:
        if (analysis.flow.values.OriginDefinition(instruction.dst) != source) {
          return false;
        }
        break;
      case Opcode::SetField:
        if (instruction.dst != reg || instruction.index >= initialized.size()) {
          return false;
        }
        initialized[instruction.index] = true;
        break;
      case Opcode::GetField:
        if (instruction.index >= initialized.size() || !initialized[instruction.index]) {
          return false;
        }
        break;
      case Opcode::Call:
        if (!ir::IsTrivialConstructor(program.functions[instruction.index])) {
          return false;
        }
        break;
      default:
        if (index != push || reg != appended.lhs + 1) {
          return false;
        }
        break;
    }
  }
  return std::ranges::all_of(initialized, [](bool field) { return field; });
}

bool IsUniqueRecordInput(const ir::Program& program,
                         const ir::Function& function,
                         const RecordAnalysis& analysis,
                         std::size_t push,
                         const RecordArray& array) {
  const auto source = analysis.flow.values.OriginDefinition(function.instructions[push].lhs + 1);
  if (!source || *source >= push) {
    return false;
  }
  const auto& allocation = function.instructions[*source];
  return allocation.opcode == Opcode::NewInstance && allocation.index == array.type &&
         analysis.flow.graph.instruction_blocks[push] ==
             analysis.flow.graph.instruction_blocks[*source] &&
         HasExclusiveInitializedUses(program, function, analysis, *source, array, push);
}

bool IsArrayUse(const ir::Instruction& instruction, ir::RegisterId reg) {
  if (instruction.lhs != reg) {
    return false;
  }
  if (instruction.opcode == Opcode::GetIndex) {
    return true;
  }
  if (instruction.opcode != Opcode::BuiltinCall) {
    return false;
  }
  const auto builtin = static_cast<Builtin>(instruction.index);
  if (IsArrayMetadataRead(builtin)) {
    return true;
  }
  switch (builtin) {
    case Builtin::ArrayReserve:
    case Builtin::ArrayClear:
    case Builtin::ArrayPush:
      return true;
    default:
      return false;
  }
}

bool IsReadOnlyBorrow(const ir::Function& function,
                      const RecordAnalysis& analysis,
                      std::size_t function_index,
                      const RecordArray& array) {
  // 读取者不跨未知调用、惰性初始化或结构写入保存元素。GC 不移动数组数据。
  return std::ranges::all_of(function.instructions, [&](const auto& instruction) {
    if (instruction.opcode == Opcode::GetGlobal && instruction.index == array.global) {
      return true;
    }
    if (instruction.opcode == Opcode::GetField || instruction.opcode == Opcode::SetField) {
      return true;
    }
    if (instruction.opcode == Opcode::BuiltinCall &&
        IsArrayOrigin(function, analysis.flow.values, function_index, array, instruction.lhs)) {
      const auto builtin = static_cast<Builtin>(instruction.index);
      if (!IsArrayMetadataRead(builtin)) {
        return false;
      }
    }
    return instruction.opcode == Opcode::Return ||
           !ir::AnalyzeEffects(function, instruction).MayCollectOnSuccess();
  });
}

bool IsNonEscapingArrayUse(const ir::Program& program,
                           std::size_t function_index,
                           const RecordAnalysis& analysis,
                           const RecordArray& array,
                           const ir::OriginUse& use) {
  const auto& function = program.functions[function_index];
  const auto& instruction = function.instructions[use.instruction];
  const auto reg = use.reg;
  if (!IsArrayOrigin(function, analysis.flow.values, function_index, array, reg)) {
    return true;
  }
  if (instruction.opcode == Opcode::Move) {
    return instruction.lhs == reg &&
           IsArrayOrigin(function, analysis.flow.values, function_index, array, instruction.dst);
  }
  if (instruction.opcode == Opcode::Return && function_index == array.initializer) {
    return instruction.dst == reg;
  }
  if (!IsArrayUse(instruction, reg)) {
    return false;
  }
  if (instruction.opcode == Opcode::GetIndex) {
    return analysis.flow.values.OriginDefinition(instruction.dst) == use.instruction &&
           HasFieldOnlyUses(function, analysis, use.instruction, program.classes[array.type]);
  }
  return !ir::IsBuiltinCall(instruction, Builtin::ArrayPush) ||
         IsUniqueRecordInput(program, function, analysis, use.instruction, array);
}

bool CanPackFunction(const ir::Program& program,
                     std::size_t function_index,
                     const RecordAnalysis& analysis,
                     const RecordArray& array) {
  const auto& function = program.functions[function_index];
  bool used = function_index == array.initializer;
  bool reads = false;
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions[index];
    if ((instruction.opcode == Opcode::SetGlobal && instruction.index == array.global) ||
        (instruction.opcode == Opcode::Call && instruction.index == array.initializer)) {
      return false;
    }
    if (instruction.opcode == Opcode::GetGlobal && instruction.index == array.global) {
      used = true;
      if (analysis.flow.values.OriginDefinition(instruction.dst) != index) {
        return false;
      }
    }
    bool valid = true;
    reads |= instruction.opcode == Opcode::GetIndex &&
             IsArrayOrigin(function, analysis.flow.values, function_index, array, instruction.lhs);
    ir::ForEachUse(instruction, analysis.flow.accesses[index], [&](ir::RegisterId reg) {
      valid &= IsNonEscapingArrayUse(program, function_index, analysis, array,
                                     {.instruction = index, .reg = reg});
    });
    if (!valid) {
      return false;
    }
  }
  return !used || (ir::CanAnalyzeSynchronousFunction(function) &&
                   (!reads || IsReadOnlyBorrow(function, analysis, function_index, array)));
}

template <class ElementPredicate>
void RewriteElementTypes(ir::Function& function,
                         const ir::RegisterFlow& flow,
                         const ElementPredicate& is_element) {
  for (ir::RegisterId reg = 0; reg < function.register_count; ++reg) {
    const auto origin = flow.OriginDefinition(reg);
    if (origin && is_element(function.instructions[*origin])) {
      function.value_types[reg] = {.kind = Kind::Int, .name = frontend::kIntTypeName};
    }
  }
}

void RewriteFunction(ir::Function& function,
                     const RecordAnalysis& analysis,
                     std::size_t function_index,
                     const RecordArray& array,
                     std::uint32_t array_type) {
  auto& instructions = function.instructions;
  const auto is_element = [&](const ir::Instruction& instruction) {
    return instruction.opcode == Opcode::GetIndex &&
           IsArrayOrigin(function, analysis.flow.values, function_index, array, instruction.lhs);
  };
  RewriteElementTypes(function, analysis.flow.values, is_element);
  for (auto& instruction : instructions) {
    if (is_element(instruction)) {
      instruction.opcode = Opcode::CheckRecordIndex;
      instruction.array_type = array_type;
    } else if (ir::IsBuiltinCall(instruction, Builtin::ArrayPush) &&
               IsArrayOrigin(function, analysis.flow.values, function_index, array,
                             instruction.lhs)) {
      instruction.opcode = Opcode::PushRecord;
      instruction.rhs = instruction.lhs + 1;
      instruction.array_type = array_type;
    } else if (instruction.opcode == Opcode::GetField || instruction.opcode == Opcode::SetField) {
      const auto reading = instruction.opcode == Opcode::GetField;
      const auto receiver = reading ? instruction.lhs : instruction.dst;
      const auto origin = analysis.flow.values.OriginDefinition(receiver);
      if (!origin) {
        continue;
      }
      const auto& index = instructions[*origin];
      if (index.opcode != Opcode::CheckRecordIndex || index.array_type != array_type) {
        continue;
      }
      const auto input = instruction.lhs;
      instruction.opcode = reading ? Opcode::GetRecordField : Opcode::SetRecordField;
      instruction.array_type = array_type;
      instruction.field_declaration.reset();
      if (reading) {
        instruction.lhs = index.lhs;
        instruction.rhs = index.dst;
      } else {
        instruction.dst = index.lhs;
        instruction.lhs = index.dst;
        instruction.rhs = input;
      }
    }
  }
}

std::vector<std::vector<std::size_t>> IndexRecordArrayUsers(
    const ir::Program& program,
    std::span<const RecordArray> candidates) {
  std::vector<std::optional<std::size_t>> globals(program.global_initializers.size());
  std::vector<std::optional<std::size_t>> initializers(program.functions.size());
  std::vector<std::vector<std::size_t>> users(candidates.size());
  for (std::size_t index = 0; index < candidates.size(); ++index) {
    const auto& candidate = candidates[index];
    globals[candidate.global] = index;
    initializers[candidate.initializer] = index;
  }
  for (std::size_t function = 0; function < program.functions.size(); ++function) {
    const auto record = [&](std::optional<std::size_t> candidate) {
      if (candidate) {
        auto& functions = users[*candidate];
        if (functions.empty() || functions.back() != function) {
          functions.push_back(function);
        }
      }
    };
    record(initializers[function]);
    for (const auto& instruction : program.functions[function].instructions) {
      if (instruction.opcode == Opcode::GetGlobal || instruction.opcode == Opcode::SetGlobal) {
        record(globals[instruction.index]);
      } else if (instruction.opcode == Opcode::Call) {
        record(initializers[instruction.index]);
      }
    }
  }
  return users;
}

}  // namespace

void PackPrivateRecordArrays(ir::Program& program) {
  if (program.global_initializers.empty()) {
    return;
  }
  constexpr auto kUnexposed = static_cast<std::uint32_t>(GlobalFlag::Private) |
                              static_cast<std::uint32_t>(GlobalFlag::ModuleLocal);
  std::vector<std::size_t> initializer_counts(program.functions.size());
  for (const auto initializer : program.global_initializers) {
    ++initializer_counts[initializer];
  }
  absl::flat_hash_set<DeclarationId> reflected;
  for (const auto& member : program.reflection_members) {
    reflected.insert(member.declaration);
  }
  std::vector<RecordArray> candidates;
  for (std::uint32_t global = 0; global < program.global_initializers.size(); ++global) {
    const auto flags = program.global_flags[global];
    if ((flags & kUnexposed) != 0 && !IsReactiveGlobal(flags) &&
        initializer_counts[program.global_initializers[global]] == 1 &&
        !reflected.contains(program.global_declarations[global])) {
      if (const auto candidate = FindRecordArray(program, global)) {
        candidates.push_back(*candidate);
      }
    }
  }
  if (candidates.empty()) {
    return;
  }
  const auto users = IndexRecordArrayUsers(program, candidates);
  absl::flat_hash_map<std::size_t, RecordAnalysis> flows;
  std::vector<std::size_t> eligible;
  for (std::size_t index = 0; index < candidates.size(); ++index) {
    if (std::ranges::all_of(users[index], [&](std::size_t function) {
          auto analysis = flows.find(function);
          if (analysis == flows.end()) {
            analysis = flows
                           .try_emplace(function, AnalyzeRecords(program.functions[function],
                                                                 program.functions))
                           .first;
          }
          return CanPackFunction(program, function, analysis->second, candidates[index]);
        })) {
      eligible.push_back(index);
    }
  }
  for (const auto index : eligible) {
    const auto& array = candidates[index];
    const auto& functions = users[index];
    auto layout = program.layouts.arrays[program.layouts.array_types[array.array_type]];
    layout.name += "$records/" + std::to_string(program.global_declarations[array.global].value);
    layout.record_fields =
        static_cast<std::uint32_t>(program.classes[array.type].field_types.size());
    const auto physical = static_cast<std::uint32_t>(program.layouts.arrays.size());
    program.layouts.arrays.push_back(std::move(layout));
    const auto array_type = static_cast<std::uint32_t>(program.layouts.array_types.size());
    program.layouts.array_types.push_back(physical);
    program.array_types.push_back(program.array_types[array.array_type]);
    for (const auto function : functions) {
      RewriteFunction(program.functions[function], flows.at(function), function, array, array_type);
    }
    program.functions[array.initializer].instructions[array.allocation].index = array_type;
  }
}

}  // namespace vela::compiler::aot
