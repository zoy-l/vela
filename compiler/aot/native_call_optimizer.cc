#include "compiler/aot/native_call_optimizer.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "base/builtin.h"
#include "base/callable.h"
#include "base/layout_description.h"
#include "base/member.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/reflection.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"
#include "compiler/ir/optimizer.h"
#include "compiler/native/call_targets.h"

namespace vela::compiler::aot {
namespace {

using TypeKind = frontend::TypeDescriptor::Kind;
constexpr auto kNoClass = std::numeric_limits<ir::ClassId>::max();

using DynamicMethods =
    absl::flat_hash_map<std::pair<std::uint32_t, std::string_view>, std::uint32_t>;

DynamicMethods IndexDynamicMethods(const ir::Program& program) {
  DynamicMethods methods;
  for (const auto& member : program.members) {
    const auto& receiver = program.layouts.types[member.receiver_type];
    if (member.kind != MemberKind::Method || receiver.kind != layout::Type::Kind::Class) {
      continue;
    }
    const auto& callable = *program.classes[member.target].callable;
    const auto target = callable.mode == CallableMode::VirtualMethod
                            ? program.classes[receiver.index].dispatch_targets[callable.function]
                            : callable.function;
    if (target != kInvalidFunctionTarget) {
      methods.emplace(std::pair{receiver.index, std::string_view(member.name)}, target);
    }
  }
  return methods;
}

enum class DynamicStorageKind : std::uint8_t { Plan, Array };

struct PrivateCallStorage final {
  std::vector<std::optional<std::size_t>> stores;
  std::vector<std::size_t> removed;
};

std::optional<PrivateCallStorage> CollectPrivateCallStorage(
    const ir::Function& function,
    const ir::FunctionFlow& flow,
    std::span<const std::vector<ir::OriginUse>> uses,
    ir::RegisterId reg,
    std::size_t call,
    std::size_t count,
    DynamicStorageKind kind) {
  const auto definition = flow.values.OriginDefinition(reg);
  if (!definition || *definition >= call ||
      flow.graph.instruction_blocks[*definition] != flow.graph.instruction_blocks[call]) {
    return std::nullopt;
  }
  const auto& code = function.instructions;
  const auto& allocation = code[*definition];
  if (kind == DynamicStorageKind::Array &&
      (allocation.opcode != Opcode::NewArray || !std::cmp_equal(allocation.immediate, count))) {
    return std::nullopt;
  }
  const auto origin = flow.values.origins[reg];
  PrivateCallStorage storage{
      .stores = std::vector<std::optional<std::size_t>>(count),
      .removed = {*definition},
  };
  for (const auto& use : uses[*definition]) {
    const auto index = use.instruction;
    if (index == call) {
      continue;
    }
    if (index <= *definition || index >= call ||
        flow.graph.instruction_blocks[index] != flow.graph.instruction_blocks[call]) {
      return std::nullopt;
    }
    const auto& instruction = code[index];
    if (instruction.opcode == Opcode::Move && flow.values.origins[instruction.dst] == origin) {
      storage.removed.push_back(index);
      continue;
    }
    if (kind != DynamicStorageKind::Array || instruction.opcode != Opcode::SetIndex ||
        use.reg != instruction.dst || flow.values.origins[instruction.dst] != origin ||
        flow.values.origins[instruction.rhs] == origin) {
      return std::nullopt;
    }
    const auto position = flow.values.OriginDefinition(instruction.lhs);
    if (!position || code[*position].opcode != Opcode::LoadInt) {
      return std::nullopt;
    }
    const auto slot = code[*position].immediate;
    if (slot < 0 || std::cmp_greater_equal(slot, count)) {
      return std::nullopt;
    }
    auto& stored = storage.stores[static_cast<std::size_t>(slot)];
    if (stored) {
      return std::nullopt;
    }
    stored = index;
    storage.removed.push_back(index);
  }
  if (std::ranges::any_of(storage.stores, [](const auto& store) { return !store; })) {
    return std::nullopt;
  }
  return storage;
}

struct DynamicMethodCall final {
  std::uint32_t target;
  PrivateCallStorage plan;
  PrivateCallStorage arguments;
  PrivateCallStorage names;
};

std::optional<DynamicMethodCall> BindDynamicMethodCall(
    const ir::Program& program,
    const DynamicMethods& methods,
    const ir::Function& function,
    const ir::FunctionFlow& flow,
    std::span<const std::vector<ir::OriginUse>> uses,
    std::size_t index) {
  const auto& code = function.instructions;
  const auto& call = code[index];
  const auto resolve = flow.values.OriginDefinition(call.lhs);
  if (!resolve || !ir::IsBuiltinCall(code[*resolve], Builtin::DynamicResolveCall)) {
    return std::nullopt;
  }
  const auto& resolution = code[*resolve];
  const auto receiver = flow.values.OriginDefinition(resolution.lhs);
  const auto name = flow.values.OriginDefinition(resolution.lhs + 1);
  if (!receiver || code[*receiver].opcode != Opcode::NewInstance || !name ||
      code[*name].opcode != Opcode::LoadString) {
    return std::nullopt;
  }
  const auto owner = code[*receiver].index;
  if (program.classes[owner].kind != ir::Class::Kind::Instance) {
    return std::nullopt;
  }
  const auto found = methods.find({owner, program.strings[code[*name].index]});
  if (found == methods.end()) {
    return std::nullopt;
  }
  const auto target = found->second;
  const auto& callee = program.functions[target];
  const auto& signature = callee.signature;
  if (callee.is_async || callee.struct_receiver || !signature ||
      signature->hidden_parameters != 1 ||
      callee.parameter_count != signature->parameters.size() + 1 ||
      std::ranges::any_of(signature->parameters, [](const auto& parameter) {
        return parameter.optional || parameter.rest || parameter.has_default;
      })) {
    return std::nullopt;
  }
  const auto count = signature->parameters.size();
  auto plan =
      CollectPrivateCallStorage(function, flow, uses, call.lhs, index, 0, DynamicStorageKind::Plan);
  auto arguments = CollectPrivateCallStorage(function, flow, uses, call.lhs + 1, index, count,
                                             DynamicStorageKind::Array);
  auto names = CollectPrivateCallStorage(function, flow, uses, call.lhs + 2, index, count,
                                         DynamicStorageKind::Array);
  if (!plan || !arguments || !names) {
    return std::nullopt;
  }
  for (std::size_t parameter = 0; parameter < count; ++parameter) {
    const auto value = code[*arguments->stores[parameter]].rhs;
    const auto text = flow.values.OriginDefinition(code[*names->stores[parameter]].rhs);
    if (!frontend::IsSameType(function.value_types[value], callee.value_types[parameter + 1]) ||
        !text || code[*text].opcode != Opcode::LoadString ||
        !program.strings[code[*text].index].empty()) {
      return std::nullopt;
    }
  }
  return DynamicMethodCall{
      .target = target,
      .plan = std::move(*plan),
      .arguments = std::move(*arguments),
      .names = std::move(*names),
  };
}

void DevirtualizeDynamicMethodCalls(ir::Function& function,
                                    const ir::Program& program,
                                    const DynamicMethods& methods) {
  if (!ir::CanAnalyzeSynchronousFunction(function) ||
      std::ranges::none_of(function.instructions, [](const auto& instruction) {
        return ir::IsBuiltinCall(instruction, Builtin::DynamicMethodCall);
      })) {
    return;
  }
  const auto flow = ir::AnalyzeFunctionFlow(function, program.functions);
  const auto uses = ir::FindOriginUses(function, flow);
  auto& code = function.instructions;
  std::vector<std::uint8_t> removed(code.size());
  std::vector<std::optional<ir::Instruction>> replacements(code.size());
  bool changed = false;
  for (std::size_t index = 0; index < code.size(); ++index) {
    if (!ir::IsBuiltinCall(code[index], Builtin::DynamicMethodCall)) {
      continue;
    }
    const auto bound = BindDynamicMethodCall(program, methods, function, flow, uses, index);
    if (!bound) {
      continue;
    }
    const auto& callee = program.functions[bound->target];
    const auto base = function.register_count;
    function.register_count += callee.parameter_count;
    const auto parameter_types = std::span(callee.value_types).first(callee.parameter_count);
    const std::vector parameters(parameter_types.begin(), parameter_types.end());
    function.value_types.insert(function.value_types.end(), parameters.begin(), parameters.end());
    const auto& call = code[index];
    const auto snapshot = [&](std::size_t position, ir::RegisterId destination,
                              ir::RegisterId value) {
      replacements[position] = ir::Instruction{
          .opcode = Opcode::Move,
          .dst = destination,
          .lhs = value,
          .location = code[position].location,
          .handler = code[position].handler,
      };
    };
    // 在原求值位置保存接收者与每个参数；后续参数的副作用不能改变先前快照。
    const auto resolve = *flow.values.OriginDefinition(call.lhs);
    snapshot(resolve, base, code[resolve].lhs);
    for (std::size_t parameter = 0; parameter < bound->arguments.stores.size(); ++parameter) {
      const auto store = *bound->arguments.stores[parameter];
      snapshot(store, base + static_cast<ir::RegisterId>(parameter + 1), code[store].rhs);
    }
    for (const auto* storage : {&bound->plan, &bound->arguments, &bound->names}) {
      for (const auto position : storage->removed) {
        removed[position] = 1;
      }
    }
    auto direct = call;
    direct.opcode = Opcode::Call;
    direct.lhs = base;
    direct.rhs = 0;
    direct.index = bound->target;
    replacements[index] = std::move(direct);
    changed = true;
  }
  if (!changed) {
    return;
  }
  ir::RewriteInstructions(function, [&](std::size_t index, ir::Instruction& instruction,
                                        std::vector<ir::Instruction>& rewritten) {
    if (replacements[index]) {
      rewritten.push_back(std::move(*replacements[index]));
    } else if (removed[index] == 0) {
      rewritten.push_back(std::move(instruction));
    }
  });
  ir::Optimize(function, program.functions);
}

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
  const auto dynamic_methods = IndexDynamicMethods(program);
  for (std::size_t function_index = 0; function_index < program.functions.size();
       ++function_index) {
    auto& function = program.functions[function_index];
    DevirtualizeDynamicMethodCalls(function, program, dynamic_methods);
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
