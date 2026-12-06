#include "compiler/native/escape_analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/native/call_targets.h"
#include "compiler/native/escape_dataflow.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <numeric>
#include <optional>
#include <span>
#include <utility>
#include <variant>
#include <vector>

#include "base/callable.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/reactivity.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/layout_description.h"
#include "compiler/ir/optimizer.h"
#include "compiler/ir/register_set.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/native_image_data.h"
#include "compiler/native/transient_computed.h"

namespace vela::compiler::native {
namespace internal {

// 预算限制优化工作量，超出预算的合法程序仍使用普通实例存储。
constexpr std::size_t kMaximumObjects = std::numeric_limits<std::uint64_t>::digits;

std::uint64_t MayHeap(const State& state) {
  return state.at(state.size() - 2).objects;
}

std::uint64_t MustHeap(const State& state) {
  return state.back().objects;
}

bool IsVirtual(const EscapePlan& plan, std::size_t object) {
  return plan.allocations.at(object).can_scalar_replace;
}

std::uint64_t Reachable(const EscapePlan& plan,
                        const State& state,
                        std::uint64_t roots,
                        std::uint64_t materialized) {
  auto reached = roots;
  auto pending = roots;
  while (pending != 0) {
    const auto object = static_cast<std::size_t>(std::countr_zero(pending));
    pending &= pending - 1;
    const auto& allocation = plan.allocations.at(object);
    if (!allocation.can_scalar_replace) {
      continue;
    }
    const auto count = allocation.fields.size();
    for (std::size_t field = 0; field < count; ++field) {
      const auto children =
          state.at(allocation.state_offset + field).objects & ~(reached | materialized);
      pending |= children;
      reached |= children;
    }
  }
  return reached;
}

void Publish(const EscapePlan& plan, State& state, std::uint64_t roots) {
  const auto objects = Reachable(plan, state, roots);
  state.at(state.size() - 2).objects |= objects;
  state.back().objects |= objects;
}

std::optional<std::size_t> Object(const Provenance& value) {
  if (value.other || !std::has_single_bit(value.objects)) {
    return std::nullopt;
  }
  return SingleObjectIndex(value);
}

std::vector<std::optional<ir::FieldId>> CaptureFields(const ir::Class& type) {
  if (!type.callable || std::ranges::none_of(type.field_types, [](const auto& field) {
        return ir::FieldSlotCount(field) > 1;
      })) {
    return {};
  }
  std::vector<std::optional<ir::FieldId>> fields;
  ir::FieldId index = 0;
  for (const auto& field : type.field_types) {
    fields.emplace_back(index++);
    fields.resize(fields.size() + ir::FieldSlotCount(field) - 1);
  }
  return fields;
}

std::optional<VirtualFieldAccess> VirtualField(const EscapePlan& plan,
                                               const ir::Instruction& instruction,
                                               const State& values) {
  const auto reg = instruction.opcode == Opcode::SetField ? instruction.dst : instruction.lhs;
  const auto receiver = Object(values.at(reg));
  if (!receiver) {
    return std::nullopt;
  }
  const auto& allocation = plan.allocations.at(*receiver);
  if (!allocation.can_scalar_replace) {
    return std::nullopt;
  }
  auto field = instruction.index;
  if (!allocation.capture_fields.empty()) {
    if (field >= allocation.capture_fields.size()) {
      return std::nullopt;
    }
    const auto logical = allocation.capture_fields[field];
    if (!logical) {
      return std::nullopt;
    }
    field = *logical;
  }
  // 数据流保守遍历类型测试的两侧；派生类分支的字段不属于精确基类分配的记录。
  if (field >= allocation.fields.size()) {
    return std::nullopt;
  }
  const auto bit = std::uint64_t{1} << *receiver;
  const VirtualFieldAccess access{.allocation = *receiver, .field = field};
  if ((MayHeap(values) & bit) == 0) {
    return access;
  }
  if ((MustHeap(values) & bit) != 0) {
    return std::nullopt;
  }
  return values.at(allocation.state_offset + field).objects == 0 &&
                 (instruction.opcode == Opcode::GetField || values.at(instruction.lhs).objects == 0)
             ? std::optional(access)
             : std::nullopt;
}

std::optional<bool> TestVirtualType(const ir::Program& program,
                                    const AllocationSite& allocation,
                                    std::uint32_t type_index) {
  const auto& type = program.layouts.types.at(type_index);
  if (type.kind == layout::Type::Kind::Dynamic) {
    return true;
  }
  const auto class_index = allocation.type;
  const auto& source = program.classes.at(class_index);
  if (type.kind == layout::Type::Kind::Class) {
    if (type.index == class_index) {
      return true;
    }
    if (source.base_class == DeclarationId{}) {
      return false;
    }
  }
  if (type.kind == layout::Type::Kind::Interface) {
    return std::ranges::contains(source.interfaces, type.index);
  }
  return std::nullopt;
}

bool HasAmbiguousScalarOrigin(const EscapePlan& plan, const Provenance& value) {
  if (!value.other && std::has_single_bit(value.objects)) {
    return false;
  }
  auto objects = value.objects;
  while (objects != 0) {
    const auto index = static_cast<std::size_t>(std::countr_zero(objects));
    if (IsVirtual(plan, index)) {
      return true;
    }
    objects &= objects - 1;
  }
  return false;
}

const Provenance* BorrowedFieldValue(const EscapePlan& plan,
                                     const State& values,
                                     std::size_t position,
                                     std::optional<ir::ClassId> cell) {
  const auto& field = values.at(position);
  if (!cell) {
    return &field;
  }
  const auto child = ScalarObject(plan, field);
  if (!field.initialized || !child || (MayHeap(values) & (std::uint64_t{1} << *child)) != 0) {
    return nullptr;
  }
  const auto& projected = plan.allocations[*child];
  return projected.type == *cell ? &values[projected.state_offset] : nullptr;
}

std::optional<BorrowedObject> BorrowedReceiver(const EscapePlan& plan,
                                               const ir::Program& program,
                                               const ir::Instruction& instruction,
                                               const State& values) {
  if (instruction.opcode != Opcode::Call || plan.borrowable.empty()) {
    return std::nullopt;
  }
  const auto object = ScalarObject(plan, values.at(instruction.lhs));
  if (!object || (MayHeap(values) & (std::uint64_t{1} << *object)) != 0) {
    return std::nullopt;
  }
  const auto& site = plan.allocations.at(*object);
  std::optional<std::uint32_t> update_callback;
  auto target = instruction.index;
  const auto* callee = &program.functions[target];
  if (IsReactiveUpdateWrapper(*callee)) {
    const auto& callable = program.classes[site.type].callable;
    if (!callable || callable->mode != CallableMode::Closure) {
      return std::nullopt;
    }
    target = callable->function;
    callee = &program.functions[target];
    if (callee->parameter_count != 1 ||
        callee->return_type.kind != frontend::TypeDescriptor::Kind::Void) {
      return std::nullopt;
    }
    update_callback = target;
  }
  const auto& layout = plan.borrowable[target];
  if (!layout || site.type != layout->type) {
    return std::nullopt;
  }
  const auto virtual_objects = ~MustHeap(values);
  // 显式实参可以是真实托管引用，但不能借此传递尚未物化的接收者或其他虚拟身份。
  for (std::size_t parameter = 1; parameter < callee->parameter_count; ++parameter) {
    const auto& argument = values.at(instruction.lhs + parameter);
    if ((argument.objects & virtual_objects) != 0) {
      return std::nullopt;
    }
  }
  for (std::size_t field = 0; field < site.fields.size(); ++field) {
    const auto* value =
        BorrowedFieldValue(plan, values, site.state_offset + field, layout->capture_cells[field]);
    if (value == nullptr || !value->initialized || (value->objects & virtual_objects) != 0 ||
        HasAmbiguousScalarOrigin(plan, *value)) {
      return std::nullopt;
    }
  }
  return BorrowedObject(*object, *layout, update_callback);
}

void InvalidateBorrowedFields(const EscapePlan& plan,
                              std::optional<BorrowedObject> receiver,
                              State& values) {
  if (!receiver) {
    return;
  }
  const auto& site = plan.allocations[receiver->allocation];
  const auto& capture_cells = receiver->layout->capture_cells;
  for (std::size_t field = 0; field < site.fields.size(); ++field) {
    auto offset = site.state_offset + field;
    if (capture_cells[field]) {
      offset = plan.allocations[SingleObjectIndex(values[offset])].state_offset;
    }
    // 同步调用可写入真实引用；失效旧来源，不能沿用调用前的对象别名。
    values[offset] = {.initialized = true};
  }
}

struct EscapeOperands final {
  std::optional<VirtualFieldAccess> field;
  std::optional<BorrowedObject> borrowed;
  bool needs_heap;
};

EscapeOperands ClassifyOperands(const EscapePlan& plan,
                                const ir::Program& program,
                                const ir::Instruction& instruction,
                                const State& values) {
  EscapeOperands operands{.field = {}, .borrowed = {}, .needs_heap = true};
  switch (instruction.opcode) {
    case Opcode::Move:
    case Opcode::JumpIfNull:
      operands.needs_heap = false;
      break;
    case Opcode::IsType:
    case Opcode::CheckedCast: {
      const auto object = Object(values.at(instruction.lhs));
      if (object) {
        const auto match =
            TestVirtualType(program, plan.allocations.at(*object), instruction.index);
        operands.needs_heap = instruction.opcode == Opcode::IsType ? !match : match != true;
      }
      break;
    }
    case Opcode::Call:
      operands.borrowed = BorrowedReceiver(plan, program, instruction, values);
      operands.needs_heap =
          !operands.borrowed && !ir::IsTrivialConstructor(program.functions.at(instruction.index));
      break;
    case Opcode::GetField:
    case Opcode::SetField:
      operands.field = VirtualField(plan, instruction, values);
      operands.needs_heap = !operands.field;
      break;
    case Opcode::EqualValue:
    case Opcode::NotEqualValue:
      operands.needs_heap =
          !Object(values.at(instruction.lhs)) || !Object(values.at(instruction.rhs));
      break;
    default:
      break;
  }
  return operands;
}

bool NeedsHeap(const EscapePlan& plan,
               const ir::Program& program,
               const ir::Instruction& instruction,
               const State& values) {
  return ClassifyOperands(plan, program, instruction, values).needs_heap;
}

bool Merge(BlockState& destination, const State& source) {
  if (!destination.reached) {
    destination.values = source;
    destination.reached = true;
    return true;
  }
  bool changed = false;
  for (std::size_t reg = 0; reg < source.size(); ++reg) {
    auto& value = destination.values.at(reg);
    const auto& incoming = source.at(reg);
    const Provenance merged{
        .objects = reg + 1 == source.size() ? value.objects & incoming.objects
                                            : value.objects | incoming.objects,
        .other = value.other || incoming.other,
        .initialized = value.initialized && incoming.initialized,
    };
    changed = changed || value != merged;
    value = merged;
  }
  return changed;
}

void Transfer(const ir::Instruction& instruction,
              const ir::RegisterAccess& access,
              std::optional<std::size_t> allocation,
              const EscapePlan& plan,
              const EscapeOperands& operands,
              State& values) {
  const auto& member = operands.field;
  if (instruction.opcode == Opcode::SetField && member) {
    const auto field = plan.allocations.at(member->allocation).state_offset + member->field;
    values.at(field) = values.at(instruction.lhs);
    values.at(field).initialized = true;
    return;
  }
  if (operands.needs_heap) {
    ir::ForEachUse(instruction, access,
                   [&](ir::RegisterId reg) { Publish(plan, values, values.at(reg).objects); });
  }
  InvalidateBorrowedFields(plan, operands.borrowed, values);
  if (!access.defines_value) {
    return;
  }
  Provenance value;
  if (allocation && *allocation < kMaximumObjects) {
    value = {.objects = std::uint64_t{1} << *allocation, .other = false};
    values.at(values.size() - 2).objects &= ~value.objects;
    values.back().objects &= ~value.objects;
    const auto& object = plan.allocations.at(*allocation);
    for (std::size_t field = 0; field < object.fields.size(); ++field) {
      values.at(object.state_offset + field) = {};
    }
    if (!IsVirtual(plan, *allocation)) {
      Publish(plan, values, value.objects);
    }
  } else if (instruction.opcode == Opcode::Move ||
             (instruction.opcode == Opcode::CheckedCast && !operands.needs_heap)) {
    value = values.at(instruction.lhs);
  } else if (instruction.opcode == Opcode::GetField && member) {
    value = values.at(plan.allocations.at(member->allocation).state_offset + member->field);
  }
  values.at(instruction.dst) = value;
}

void Transfer(const ir::Instruction& instruction,
              const ir::RegisterAccess& access,
              std::optional<std::size_t> allocation,
              const EscapePlan& plan,
              const ir::Program& program,
              State& values) {
  Transfer(instruction, access, allocation, plan,
           ClassifyOperands(plan, program, instruction, values), values);
}

State BeforeFailure(const EscapePlan& plan,
                    const ir::Instruction& instruction,
                    const ir::RegisterAccess& access,
                    const EscapeOperands& operands,
                    const State& values) {
  auto exceptional = values;
  if (operands.needs_heap) {
    std::uint64_t published = 0;
    ir::ForEachUse(instruction, access,
                   [&](ir::RegisterId reg) { published |= values.at(reg).objects; });
    // 物化可能先失败，也可能调用已进入并修改对象后才抛错。
    // 异常合流必须保留这两种表示，不能假定失败意味着尚未物化。
    exceptional.at(exceptional.size() - 2).objects |= Reachable(plan, values, published);
  }
  InvalidateBorrowedFields(plan, operands.borrowed, exceptional);
  return exceptional;
}

std::vector<BlockState> Solve(const ir::Function& function,
                              const ir::Program& program,
                              const ir::FlowGraph& graph,
                              std::span<const ir::RegisterAccess> accesses,
                              std::span<const std::optional<std::size_t>> allocations,
                              const EscapePlan& plan,
                              std::size_t state_size,
                              State entry) {
  std::vector<BlockState> states(graph.blocks.size());
  if (states.empty()) {
    return states;
  }
  states.front() = {
      .values = entry.empty() ? State(state_size) : std::move(entry),
      .reached = true,
  };
  std::deque<std::size_t> pending{0};
  std::vector<std::uint8_t> queued(states.size());
  queued.front() = 1;
  while (!pending.empty()) {
    const auto index = pending.front();
    pending.pop_front();
    queued.at(index) = 0;
    auto values = states.at(index).values;
    const auto& block = graph.blocks.at(index);
    State exceptional;
    std::optional<std::size_t> handler;
    for (auto position = block.begin; position < block.end; ++position) {
      const auto& instruction = function.instructions.at(position);
      const auto& access = accesses[position];
      const auto operands = ClassifyOperands(plan, program, instruction, values);
      if (instruction.handler && ir::AnalyzeEffects(function, instruction, access).may_fail) {
        exceptional = BeforeFailure(plan, instruction, access, operands, values);
        handler = graph.instruction_blocks.at(function.handlers.at(*instruction.handler).target);
      }
      Transfer(instruction, access, allocations[position], plan, operands, values);
    }
    const auto propagate = [&](std::size_t successor, const State& incoming) {
      if (Merge(states.at(successor), incoming) && queued.at(successor) == 0) {
        queued.at(successor) = 1;
        pending.push_back(successor);
      }
    };
    // 同一块可以同时以正常边和异常边进入同一 handler，分别合并两种定义状态。
    for (const auto successor : block.NormalSuccessors()) {
      propagate(successor, values);
    }
    if (handler) {
      propagate(*handler, exceptional);
    }
  }
  return states;
}

void Exclude(EscapePlan& plan, std::uint64_t objects) {
  while (objects != 0) {
    const auto index = static_cast<std::size_t>(std::countr_zero(objects));
    plan.allocations.at(index).can_scalar_replace = false;
    objects &= objects - 1;
  }
}

void InspectProvenance(EscapePlan& plan, const Provenance& value) {
  if (value.objects != 0 && !Object(value)) {
    Exclude(plan, value.objects);
  }
}

std::vector<std::vector<ir::RegisterId>> LiveBefore(const ir::Function& function,
                                                    const ir::FlowGraph& graph,
                                                    std::span<const ir::RegisterAccess> accesses) {
  const auto blocks = ir::AnalyzeBlockLiveness(function, graph, accesses);
  std::vector<std::vector<ir::RegisterId>> result(function.instructions.size());
  for (std::size_t index = 0; index < graph.blocks.size(); ++index) {
    const auto& block = graph.blocks.at(index);
    auto live = blocks.at(index).live_out;
    for (auto position = block.end; position > block.begin;) {
      const auto& instruction = function.instructions.at(--position);
      ir::TransferLiveness(function, graph, blocks, instruction, accesses[position], live);
      live.ForEach([&](ir::RegisterId reg) { result.at(position).push_back(reg); });
    }
  }
  return result;
}

void CheckMaterialization(EscapePlan& plan, std::size_t root, const State& values) {
  const auto root_bit = std::uint64_t{1} << root;
  const auto materialized = MustHeap(values);
  if (!IsVirtual(plan, root) || (materialized & root_bit) != 0) {
    return;
  }
  const auto maybe_materialized = MayHeap(values);
  auto pending = Reachable(plan, values, root_bit, materialized);
  while (pending != 0) {
    const auto node = static_cast<std::size_t>(std::countr_zero(pending));
    pending &= pending - 1;
    const auto& allocation = plan.allocations.at(node);
    if (!allocation.can_scalar_replace) {
      continue;
    }
    const auto node_bit = std::uint64_t{1} << node;
    if (node != root && (maybe_materialized & node_bit) != 0) {
      Exclude(plan, root_bit);
    }
    for (std::size_t field = 0; field < allocation.fields.size(); ++field) {
      const auto& value = values.at(allocation.state_offset + field);
      if (value.objects != 0 && !Object(value)) {
        Exclude(plan, value.objects);
      }
    }
  }
}

void InspectRecovery(EscapePlan& plan,
                     const ir::Instruction& instruction,
                     const State& values,
                     std::span<const ir::RegisterId> live) {
  if (instruction.opcode == Opcode::GetField) {
    const auto member = VirtualField(plan, instruction, values);
    if (member && !values.at(plan.allocations.at(member->allocation).state_offset + member->field)
                       .initialized) {
      Exclude(plan, std::uint64_t{1} << member->allocation);
    }
  }
  for (const auto reg : live) {
    if (const auto root = Object(values.at(reg))) {
      CheckMaterialization(plan, *root, values);
    }
  }
}

void InspectBoundary(EscapePlan& plan,
                     const ir::Program& program,
                     const ir::Instruction& instruction,
                     const ir::RegisterAccess& access,
                     const State& values,
                     bool needs_heap) {
  if (instruction.handler && !ir::AnalyzeEffects(plan.function.get(), instruction).may_fail &&
      needs_heap) {
    ir::ForEachUse(instruction, access,
                   [&](ir::RegisterId reg) { Exclude(plan, values.at(reg).objects); });
  }
  if (instruction.opcode == Opcode::Call) {
    const auto& callee = program.functions.at(instruction.index);
    if (callee.name.ends_with(".$constructor") && !ir::IsTrivialConstructor(callee)) {
      ir::ForEachUse(instruction, access,
                     [&](ir::RegisterId reg) { Exclude(plan, values.at(reg).objects); });
    }
  }
}

void InspectLifetime(EscapePlan& plan,
                     const ir::Instruction& instruction,
                     std::optional<std::size_t> allocation,
                     const State& values,
                     std::span<const ir::RegisterId> live) {
  std::uint64_t live_objects = 0;
  for (const auto reg : live) {
    live_objects |= values.at(reg).objects;
  }
  if (instruction.opcode == Opcode::Await) {
    Exclude(plan, live_objects);
  }
  if (allocation && *allocation < kMaximumObjects) {
    const auto object = std::uint64_t{1} << *allocation;
    if ((Reachable(plan, values, live_objects) & object) != 0) {
      Exclude(plan, object);
    }
  }
}

void InspectInstruction(EscapePlan& plan,
                        const ir::Program& program,
                        const ir::Instruction& instruction,
                        const ir::RegisterAccess& access,
                        std::optional<std::size_t> allocation,
                        const State& values,
                        std::span<const ir::RegisterId> live) {
  const auto needs_heap = NeedsHeap(plan, program, instruction, values);
  if (program.native_mode == NativeProgramMode::Reloadable) {
    InspectRecovery(plan, instruction, values, live);
  }
  InspectBoundary(plan, program, instruction, access, values, needs_heap);
  InspectLifetime(plan, instruction, allocation, values, live);
  ir::ForEachUse(instruction, access,
                 [&](ir::RegisterId reg) { InspectProvenance(plan, values.at(reg)); });
  if (needs_heap) {
    ir::ForEachUse(instruction, access, [&](ir::RegisterId reg) {
      if (const auto root = Object(values.at(reg))) {
        CheckMaterialization(plan, *root, values);
      }
    });
  }
}

void Inspect(EscapePlan& plan,
             const ir::Program& program,
             const ir::FlowGraph& graph,
             std::span<const ir::RegisterAccess> accesses,
             std::span<const BlockState> blocks,
             std::span<const std::optional<std::size_t>> allocations,
             std::span<const std::vector<ir::RegisterId>> live) {
  const auto& function = plan.function.get();
  for (std::size_t index = 0; index < graph.blocks.size(); ++index) {
    const auto& state = blocks[index];
    if (!state.reached) {
      continue;
    }
    auto values = state.values;
    const auto& block = graph.blocks.at(index);
    for (auto position = block.begin; position < block.end; ++position) {
      const auto& instruction = function.instructions.at(position);
      const auto allocation = allocations[position];
      InspectInstruction(plan, program, instruction, accesses[position], allocation, values,
                         live[position]);
      Transfer(instruction, accesses[position], allocation, plan, program, values);
    }
  }
}

bool CanScalarReplace(const ir::Program& program,
                      const ir::Instruction& instruction,
                      std::size_t count,
                      EscapeOptimization optimization,
                      NativeCodeTier tier) {
  if (optimization == EscapeOptimization::Disabled) {
    return false;
  }
  if (program.native_mode == NativeProgramMode::Reloadable && tier != NativeCodeTier::Optimized) {
    return false;
  }
  if (count >= kMaximumObjects) {
    return false;
  }
  const auto& type = program.classes.at(instruction.index);
  // 封闭闭包的逃逸仍由普通 NewInstance 物化，恢复其程序环境和完整捕获字段。
  // 可重载检查点尚不携带 callable 的版本绑定，因此不扩大该模式的虚拟对象域。
  const auto private_cell = program.native_mode == NativeProgramMode::Closed &&
                            type.kind == ir::Class::Kind::CaptureCell &&
                            type.name == ir::kCaptureCellName;
  return (type.kind == ir::Class::Kind::Instance || private_cell) &&
         (!type.callable || (program.native_mode == NativeProgramMode::Closed &&
                             type.callable->mode == CallableMode::Closure));
}

std::size_t IndexAllocations(EscapePlan& plan,
                             const ir::Program& program,
                             EscapeOptimization optimization,
                             NativeCodeTier tier,
                             std::vector<std::optional<std::size_t>>& allocations) {
  const auto& function = plan.function.get();
  std::size_t state_size = function.register_count;
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions.at(index);
    if (instruction.opcode != Opcode::NewInstance) {
      continue;
    }
    const auto count = plan.allocations.size();
    allocations.at(index) = count;
    const auto& type = program.classes.at(instruction.index);
    const auto field_count = type.field_types.size();
    auto can_replace = CanScalarReplace(program, instruction, count, optimization, tier);
    if (can_replace && state_size + field_count + 2 > kMaximumStateCells) {
      can_replace = false;
    }
    const auto field_slots = can_replace ? field_count : 0;
    plan.allocations.push_back({
        .type = instruction.index,
        .can_scalar_replace = can_replace,
        .fields = std::vector<ir::RegisterId>(field_slots),
        .capture_fields =
            can_replace ? CaptureFields(type) : std::vector<std::optional<ir::FieldId>>{},
        .state_offset = state_size,
    });
    state_size += field_slots;
  }
  return state_size + 2;
}

std::size_t EligibleCount(const EscapePlan& plan) {
  return static_cast<std::size_t>(std::ranges::count_if(
      plan.allocations, [](const auto& site) { return site.can_scalar_replace; }));
}

std::optional<std::size_t> ScalarObject(const EscapePlan& plan, const Provenance& value) {
  const auto object = Object(value);
  return object && plan.allocations.at(*object).can_scalar_replace ? object : std::nullopt;
}

}  // namespace internal

using namespace internal;

namespace {

struct ComputedGetterStore final {
  std::size_t allocation;
  std::size_t store;
  std::uint32_t function;
};

bool IsDirectGetterStore(const ir::Instruction& instruction,
                         ir::RegisterId closure,
                         const ir::Function& function) {
  constexpr auto kFunctionSlot = static_cast<std::uint32_t>(ComputedStorageField::Function);
  return instruction.opcode == Opcode::SetField && instruction.lhs == closure &&
         instruction.index == kFunctionSlot && !instruction.field_declaration &&
         !instruction.inline_value &&
         function.value_types[instruction.dst].name == ir::kComputedCellName;
}

std::optional<ComputedGetterStore> FindComputedGetterStore(
    const ir::Program& program,
    const FieldTargets& fields,
    const ir::Function& function,
    std::span<const ir::RegisterUse> uses,
    std::span<const ir::RegisterDefinition> defs,
    std::span<const std::optional<BorrowedLayout>> borrowed,
    std::size_t index,
    std::size_t end) {
  const auto& code = function.instructions;
  const auto& allocation = code[index];
  if (allocation.opcode != Opcode::NewInstance || allocation.inline_value ||
      uses[allocation.dst].count != 2 || defs[allocation.dst].count != 1 || index + 2 >= end) {
    return {};
  }
  const auto& capture = code[index + 1];
  if (capture.opcode != Opcode::SetField || capture.dst != allocation.dst || capture.index != 0 ||
      capture.field_declaration || capture.inline_value) {
    return {};
  }
  const auto& type = program.classes[allocation.index];
  if (!type.callable || type.callable->mode != CallableMode::Closure) {
    return {};
  }
  const auto target = type.callable->function;
  const auto& layout = borrowed[target];
  if (!layout || layout->type != allocation.index || layout->capture_cells.size() != 1 ||
      layout->capture_cells.front() || !IsForwardedComputedGetter(program, fields, target)) {
    return {};
  }
  auto reg = allocation.dst;
  for (auto store = index + 2; store < end; ++store) {
    const auto& next = code[store];
    if (IsDirectGetterStore(next, reg, function)) {
      const auto& cell = defs[next.dst];
      if (cell.count != 1 || !cell.first || code[*cell.first].opcode != Opcode::NewInstance) {
        return {};
      }
      return ComputedGetterStore{.allocation = index, .store = store, .function = target};
    }
    if (next.dst == capture.lhs) {
      break;
    }
    if (next.opcode == Opcode::Move && next.lhs == reg && uses[next.dst].count == 1 &&
        defs[next.dst].count == 1) {
      reg = next.dst;
    } else if (next.opcode != Opcode::NewInstance ||
               program.classes[next.index].name != ir::kComputedCellName) {
      break;
    }
  }
  return {};
}

void BorrowComputedGetters(EscapePlan& plan,
                           const ir::Program& program,
                           const FieldTargets& fields,
                           std::span<const std::optional<BorrowedLayout>> borrowed,
                           std::vector<ir::RegisterAccess>& accesses,
                           std::optional<ir::FlowGraph>& graph) {
  if (borrowed.empty()) {
    return;
  }
  const auto& source = plan.function.get();
  if (std::ranges::none_of(source.instructions, [&](const auto& instruction) {
        return instruction.opcode == Opcode::NewInstance &&
               program.classes[instruction.index].name == ir::kComputedCellName;
      })) {
    return;
  }
  accesses = ir::AnalyzeRegisterAccesses(source, program.functions);
  const auto uses = ir::FindRegisterUses(source, accesses);
  const auto defs = ir::FindRegisterDefinitions(source, accesses);
  std::vector<ComputedGetterStore> stores;
  graph = ir::BuildFlowGraph(source);
  for (const auto& block : graph->blocks) {
    for (auto index = block.begin; index < block.end; ++index) {
      if (auto store = FindComputedGetterStore(program, fields, source, uses, defs, borrowed, index,
                                               block.end)) {
        stores.push_back(*store);
      }
    }
  }
  if (stores.empty()) {
    return;
  }
  accesses.clear();
  graph.reset();
  auto& code = plan.function.Rewrite().instructions;
  for (const auto& store : stores) {
    const auto& capture = code[store.allocation + 1];
    auto& destination = code[store.store];
    destination.lhs = capture.lhs;
    // 原生分流的私有字段初始化以一基函数编号携带借用入口。
    destination.immediate = static_cast<std::int64_t>(store.function) + 1;
    for (auto index = store.allocation; index < store.store; ++index) {
      auto& instruction = code[index];
      if (index > store.allocation + 1 && instruction.opcode != Opcode::Move) {
        continue;
      }
      instruction = {
          .opcode = Opcode::LoadNull,
          .dst = instruction.dst,
          .location = instruction.location,
      };
    }
  }
}

}  // namespace

ir::Function& EscapeFunction::Rewrite() {
  if (const auto* borrowed = std::get_if<std::reference_wrapper<const ir::Function>>(&function_)) {
    function_.emplace<ir::Function>(borrowed->get());
  }
  return std::get<ir::Function>(function_);
}

void EscapePlan::ResetOrigins() {
  origins.resize(function.get().instructions.size());
  std::ranges::iota(origins, std::size_t{0});
}

EscapePlan PlanEscapes(const ir::Program& program,
                       std::size_t function_index,
                       const FieldTargets& fields,
                       EscapeOptimization optimization,
                       NativeCodeTier tier,
                       std::span<const std::optional<BorrowedLayout>> borrowable,
                       NativeCodePlacement placement) {
  EscapePlan plan(program.functions.at(function_index));
  std::vector<ir::RegisterAccess> accesses;
  std::optional<ir::FlowGraph> cached_graph;
  if (optimization == EscapeOptimization::Enabled &&
      program.native_mode == NativeProgramMode::Closed) {
    plan.borrowable = borrowable;
    if (placement == NativeCodePlacement::Linked) {
      LowerTransientComputedReads(plan, program, fields);
    }
    BorrowComputedGetters(plan, program, fields, borrowable, accesses, cached_graph);
  }
  const auto& function = plan.function.get();
  std::vector<std::optional<std::size_t>> allocations(function.instructions.size());
  const auto state_size = IndexAllocations(plan, program, optimization, tier, allocations);
  const auto preserve = [&] {
    plan.borrowable = {};
    if (plan.origins.empty()) {
      plan.ResetOrigins();
    }
  };
  if (EligibleCount(plan) == 0) {
    preserve();
    return plan;
  }
  const auto graph = cached_graph ? std::move(*cached_graph) : ir::BuildFlowGraph(function);
  const auto state_cells = static_cast<std::uint64_t>(state_size) * graph.blocks.size();
  if (state_cells > kMaximumStateCells) {
    for (auto& allocation : plan.allocations) {
      allocation.can_scalar_replace = false;
    }
    preserve();
    return plan;
  }
  if (accesses.empty()) {
    accesses = ir::AnalyzeRegisterAccesses(function, program.functions);
  }
  const auto live = LiveBefore(function, graph, accesses);
  std::vector<BlockState> states;
  auto eligible = EligibleCount(plan);
  while (eligible != 0) {
    const auto previous_count = eligible;
    states = Solve(function, program, graph, accesses, allocations, plan, state_size);
    Inspect(plan, program, graph, accesses, states, allocations, live);
    eligible = EligibleCount(plan);
    if (eligible == previous_count) {
      RewriteEscapes(plan, program, accesses, live, graph, states, allocations);
      if (program.native_mode == NativeProgramMode::Closed &&
          std::ranges::none_of(plan.allocations, &AllocationSite::stack_record)) {
        // 标量替换暴露了原来经过字段的长度消费；没有借用记录或恢复快照时可消除文本。
        ir::Optimize(plan.function.Rewrite(), program.functions, &plan.origins);
      }
      plan.borrowable = {};
      return plan;
    }
  }
  preserve();
  return plan;
}

}  // namespace vela::compiler::native
