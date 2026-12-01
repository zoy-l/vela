#include "compiler/aot/native_call_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "base/callable.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/reflection.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"
#include "compiler/native/call_targets.h"

namespace vela::compiler::aot {
namespace {

using TypeKind = frontend::TypeDescriptor::Kind;
constexpr auto kNoClass = std::numeric_limits<ir::ClassId>::max();

ir::ClassId ReturnedClosure(const ir::Program& program, const ir::Function& function) {
  if (function.return_type.kind != TypeKind::Function || function.return_type.nullable ||
      !ir::CanAnalyzeSynchronousFunction(function)) {
    return kNoClass;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(function, program.functions);
  const auto flow = ir::AnalyzeRegisterFlow(function, accesses);
  const auto& code = function.instructions;
  auto selected = kNoClass;
  for (const auto& instruction : code) {
    if (instruction.opcode != Opcode::Return) {
      continue;
    }
    const auto origin = flow.OriginDefinition(instruction.dst);
    if (!origin || code[*origin].opcode != Opcode::NewInstance) {
      return kNoClass;
    }
    const auto type = code[*origin].index;
    const auto& callable = program.classes[type].callable;
    if (!callable || callable->mode != CallableMode::Closure ||
        (selected != kNoClass && selected != type)) {
      return kNoClass;
    }
    selected = type;
  }
  return selected;
}

class ClosureOrigins final {
 public:
  explicit ClosureOrigins(const ir::Program& program)
      : program_(program),
        results_(program.functions.size(), kNoClass),
        receivers_(program.functions.size(), kNoClass),
        captures_(program.classes.size()) {
    for (std::size_t index = 0; index < results_.size(); ++index) {
      results_[index] = ReturnedClosure(program, program.functions[index]);
    }
    FindReceivers();
    for (const auto& function : program.functions) {
      FindCaptures(function);
    }
  }

  std::optional<CallableTarget> Resolve(std::size_t function,
                                        const ir::Instruction& source,
                                        const ir::RegisterFlow& flow) const {
    if (source.opcode == Opcode::Call) {
      return Callable(results_[source.index]);
    }
    const auto receiver = receivers_[function];
    if (receiver == kNoClass || source.opcode != Opcode::GetField ||
        flow.origins[source.lhs] != 0) {
      return std::nullopt;
    }
    const auto& capture = captures_[receiver];
    const auto slot = source.index;
    return slot < capture.slots.size() && capture.state == CaptureState::Initialized
               ? Callable(capture.slots[slot])
               : std::nullopt;
  }

 private:
  enum class CaptureState : std::uint8_t { Unseen, Initialized, Unknown };
  struct Captures final {
    CaptureState state = CaptureState::Unseen;
    std::vector<ir::ClassId> slots;
  };

  std::optional<CallableTarget> Callable(ir::ClassId type) const {
    return type == kNoClass ? std::nullopt : program_.classes[type].callable;
  }

  bool HasCallableCapture(const ir::Class& type) const {
    return type.callable && type.callable->mode == CallableMode::Closure &&
           std::ranges::any_of(type.field_types, [](const auto& field) {
             return field.kind == TypeKind::Function && !field.nullable;
           });
  }

  void FindReceivers() {
    std::vector<std::size_t> layouts(receivers_.size());
    for (std::size_t index = 0; index < program_.classes.size(); ++index) {
      const auto& type = program_.classes[index];
      if (type.callable && type.callable->mode != CallableMode::VirtualMethod) {
        const auto function = type.callable->function;
        ++layouts[function];
        if (HasCallableCapture(type)) {
          receivers_[function] = static_cast<ir::ClassId>(index);
        }
      }
    }
    for (std::size_t index = 0; index < layouts.size(); ++index) {
      if (layouts[index] != 1) {
        receivers_[index] = kNoClass;
      }
    }
  }

  ir::ClassId InitializerClosure(const ir::Function& function,
                                 const ir::RegisterFlow& flow,
                                 ir::RegisterId value) const {
    const auto origin = flow.OriginDefinition(value);
    if (!origin) {
      return kNoClass;
    }
    const auto& source = function.instructions[*origin];
    if (source.opcode == Opcode::Call) {
      return results_[source.index];
    }
    if (source.opcode == Opcode::NewInstance) {
      const auto& callable = program_.classes[source.index].callable;
      if (callable && callable->mode == CallableMode::Closure) {
        return source.index;
      }
    }
    return kNoClass;
  }

  void RecordCaptures(const ir::Function& function,
                      const ir::FunctionFlow& flow,
                      std::size_t index) {
    const auto& code = function.instructions;
    const auto& allocation = code[index];
    auto& capture = captures_[allocation.index];
    if (capture.state != CaptureState::Unseen) {
      // 同一布局有多个分配位置时，字段来源也可能不同。
      capture.state = CaptureState::Unknown;
      return;
    }
    const auto block = flow.graph.instruction_blocks[index];
    const auto& fields = program_.classes[allocation.index].field_types;
    const auto end = flow.graph.blocks[block].end;
    if (end - (index + 1) < fields.size()) {
      capture.state = CaptureState::Unknown;
      return;
    }
    std::vector<ir::ClassId> slots;
    auto position = index + 1;
    for (const auto& field : fields) {
      const auto& store = code[position++];
      if (store.opcode != Opcode::SetField || store.dst != allocation.dst ||
          store.index != slots.size()) {
        capture.state = CaptureState::Unknown;
        return;
      }
      const auto type = field.kind == TypeKind::Function && !field.nullable
                            ? InitializerClosure(function, flow.values, store.lhs)
                            : kNoClass;
      slots.push_back(type);
      slots.resize(slots.size() + ir::FieldSlotCount(field) - 1, kNoClass);
    }
    // 可变捕获通过独立的 cell 更新；这里验证的是创建时写入的闭包字段。
    capture.state = CaptureState::Initialized;
    capture.slots = std::move(slots);
  }

  void FindCaptures(const ir::Function& function) {
    const auto& code = function.instructions;
    const auto is_candidate = [&](const ir::Instruction& instruction) {
      return instruction.opcode == Opcode::NewInstance &&
             HasCallableCapture(program_.classes[instruction.index]);
    };
    for (const auto& instruction : code) {
      if (instruction.class_index_constant) {
        // 运行时也能用这类索引建立环境，字段初始化不在当前 IR 内。
        captures_[static_cast<std::size_t>(instruction.immediate)].state = CaptureState::Unknown;
      }
    }
    if (std::ranges::none_of(code, is_candidate)) {
      return;
    }
    const auto flow = ir::AnalyzeFunctionFlow(function, program_.functions);
    for (std::size_t index = 0; index < code.size(); ++index) {
      if (is_candidate(code[index])) {
        RecordCaptures(function, flow, index);
      }
    }
  }

  const ir::Program& program_;
  std::vector<ir::ClassId> results_;
  std::vector<ir::ClassId> receivers_;
  std::vector<Captures> captures_;
};

void DevirtualizeInstanceCalls(ir::Function& function,
                               const ir::Program& program,
                               std::span<const std::optional<std::uint32_t>> unique) {
  if (std::ranges::none_of(function.instructions, [](const auto& instruction) {
        return instruction.opcode == Opcode::CallVirtual;
      })) {
    return;
  }
  const auto accesses = ir::AnalyzeRegisterAccesses(function, program.functions);
  const auto flow = ir::AnalyzeRegisterFlow(function, accesses);
  for (auto& instruction : function.instructions) {
    if (instruction.opcode != Opcode::CallVirtual) {
      continue;
    }
    auto selected = unique[instruction.index];
    const auto definition = flow.OriginDefinition(instruction.lhs);
    if (definition) {
      const auto& source = function.instructions[*definition];
      if (source.opcode == Opcode::NewInstance) {
        const auto target = program.classes[source.index].dispatch_targets.at(instruction.index);
        if (target != kInvalidFunctionTarget) {
          selected = target;
        }
      }
    }
    if (selected) {
      instruction.opcode = Opcode::Call;
      instruction.index = *selected;
    }
  }
}

void BindClosureArguments(ir::Function& function,
                          const ir::Function& callee,
                          ir::Instruction& instruction,
                          CallableMode mode,
                          std::vector<ir::Instruction>& code) {
  const auto base = function.register_count;
  for (std::size_t parameter = 0; parameter < callee.parameter_count; ++parameter) {
    const auto source = parameter == 0 ? instruction.rhs : instruction.lhs + parameter - 1;
    const auto type = parameter == 0 ? callee.value_types.front() : function.value_types.at(source);
    code.push_back({
        .opcode =
            parameter == 0 && mode == CallableMode::BoundMethod ? Opcode::GetField : Opcode::Move,
        .dst = function.register_count++,
        .lhs = static_cast<ir::RegisterId>(source),
        .location = instruction.location,
        .handler = instruction.handler,
    });
    function.value_types.push_back(type);
  }
  instruction.lhs = base;
}

}  // namespace

void DevirtualizeNativeCalls(ir::Program& program) {
  if (program.native_mode != NativeProgramMode::Closed) {
    return;
  }
  const auto unique = native::FindUniqueVirtualTargets(program);
  for (auto& member : program.reflection_members) {
    if ((member.flags & reflection::kVirtual) != 0) {
      if (const auto target = unique[member.target]) {
        member.target = *target;
        member.flags &= ~reflection::kVirtual;
      }
    }
  }
  const auto closures = ClosureOrigins(program);
  for (std::size_t function_index = 0; function_index < program.functions.size();
       ++function_index) {
    auto& function = program.functions[function_index];
    DevirtualizeInstanceCalls(function, program, unique);
    const auto targets = native::FindDirectCalls(
        function, program, [&](const ir::Instruction& source, const ir::RegisterFlow& flow) {
          return closures.Resolve(function_index, source, flow);
        });
    if (std::ranges::none_of(targets, [](const auto& target) { return target.has_value(); })) {
      continue;
    }
    ir::RewriteInstructions(function, [&](std::size_t index, ir::Instruction& instruction,
                                          std::vector<ir::Instruction>& code) {
      const auto target = targets.at(index);
      if (target && instruction.opcode == Opcode::CallIndirect) {
        if (target->mode == CallableMode::Closure || target->mode == CallableMode::BoundMethod) {
          const auto& callee = program.functions.at(target->function);
          BindClosureArguments(function, callee, instruction, target->mode, code);
        }
        // 已证明的目标由当前实例构造；直接调用仍接收原闭包环境。
        instruction.opcode = Opcode::Call;
        instruction.rhs = 0;
        instruction.index = target->function;
      }
      code.push_back(std::move(instruction));
    });
  }
}

}  // namespace vela::compiler::aot
