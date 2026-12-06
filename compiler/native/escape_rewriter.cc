#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <utility>
#include <vector>
#include "base/layout_description.h"
#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/optimizer.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/native/escape_dataflow.h"
namespace vela::compiler::native::internal {
namespace {
std::optional<bool> KnownIdentity(const EscapePlan& plan,
                                  const ir::Instruction& instruction,
                                  const State& values) {
  if (instruction.opcode != Opcode::EqualValue && instruction.opcode != Opcode::NotEqualValue) {
    return std::nullopt;
  }
  const auto left = Object(values.at(instruction.lhs));
  const auto right = Object(values.at(instruction.rhs));
  if (!left || !right || (!IsVirtual(plan, *left) && !IsVirtual(plan, *right))) {
    return std::nullopt;
  }
  // 虚拟候选已排除重叠迭代；与另一个分配来源的堆实例必然身份不同。
  return (*left == *right) == (instruction.opcode == Opcode::EqualValue);
}

class ScalarRewriter final {
 public:
  ScalarRewriter(EscapePlan& plan,
                 const ir::Program& program,
                 std::span<const std::vector<ir::RegisterId>> live)
      : plan_(&plan),
        function_(&plan.function.Rewrite()),
        program_(&program),
        live_(live),
        original_(std::move(function_->instructions)),
        origins_(std::exchange(plan.origins, {})),
        targets_(original_.size() + 1) {
    if (origins_.empty()) {
      origins_.resize(original_.size());
      std::ranges::iota(origins_, std::size_t{0});
    }
    if (program_->native_mode == NativeProgramMode::Reloadable) {
      plan_->checkpoints.resize(original_.size());
    }
    for (std::size_t node = 0; node < plan_->allocations.size(); ++node) {
      auto& allocation = plan_->allocations.at(node);
      if (!allocation.can_scalar_replace) {
        continue;
      }
      const auto& type = program_->classes.at(allocation.type);
      const auto& types = type.field_types;
      for (std::size_t field = 0; field < types.size(); ++field) {
        allocation.fields.at(field) =
            AddValue(type.kind == ir::Class::Kind::CaptureCell
                         ? frontend::TypeDescriptor{.kind = frontend::TypeDescriptor::Kind::Dynamic,
                                                    .name = frontend::kDynamicTypeName,}
                         : types.at(field));
      }
      allocation.reference = AddValue(frontend::MakeNullableType({
          .kind = frontend::TypeDescriptor::Kind::Class,
          .name = type.name,
      }));
      virtual_allocations_ |= std::uint64_t{1} << node;
      plan_->reference_count = node + 1;
    }
    if (!plan_->checkpoints.empty()) {
      marker_ =
          AddValue({.kind = frontend::TypeDescriptor::Kind::Null, .name = frontend::kNullTypeName});
    }
  }

  void Run(const ir::FlowGraph& graph,
           std::span<const BlockState> blocks,
           std::span<const ir::RegisterAccess> accesses,
           std::span<const std::optional<std::size_t>> allocations) {
    for (std::size_t index = 0; index < graph.blocks.size(); ++index) {
      const auto& state = blocks[index];
      auto values = state.reached ? state.values : State(blocks.front().values.size());
      const auto& block = graph.blocks.at(index);
      for (auto position = block.begin; position < block.end; ++position) {
        position_ = position;
        targets_.at(position) = function_->instructions.size();
        const auto& instruction = original_.at(position);
        RecordCheckpoint(values);
        const auto& access = accesses[position];
        RewriteInstruction(instruction, access, allocations[position], values);
        if (!plan_->checkpoints.empty() &&
            function_->instructions.size() == targets_.at(position)) {
          Emit({.opcode = Opcode::LoadNull, .dst = marker_, .location = {}});
        }
        Transfer(instruction, access, allocations[position], *plan_, *program_, values);
      }
    }
    targets_.back() = function_->instructions.size();
    for (const auto& [position, target] : branches_) {
      Patch(position, targets_.at(target));
    }
    for (auto& handler : function_->handlers) {
      handler.target = static_cast<std::uint32_t>(targets_.at(handler.target));
    }
  }

 private:
  template <typename Visitor>
  void ForEachAllocation(std::uint64_t objects, Visitor visit) {
    while (objects != 0) {
      const auto node = static_cast<std::size_t>(std::countr_zero(objects));
      objects &= objects - 1;
      visit(node, plan_->allocations.at(node));
    }
  }

  void RecordCheckpoint(const State& values) {
    if (plan_->checkpoints.empty()) {
      return;
    }
    auto& checkpoint = plan_->checkpoints.at(position_);
    std::uint64_t objects = 0;
    for (const auto reg : live_[position_]) {
      const auto object = ScalarObject(*plan_, values.at(reg));
      if (object) {
        checkpoint.aliases.push_back({.reg = reg, .allocation = *object});
        objects |= std::uint64_t{1} << *object;
      } else {
        checkpoint.required.push_back(reg);
      }
    }
    const auto reachable = Reachable(*plan_, values, {.roots = objects}) & virtual_allocations_;
    ForEachAllocation(reachable, [&](std::size_t node, const AllocationSite& allocation) {
      const auto& type = program_->classes.at(allocation.type);
      EscapeObjectSnapshot snapshot{.allocation = node, .fields = {}};
      checkpoint.required.push_back(allocation.reference);
      for (std::size_t field = 0; field < allocation.fields.size(); ++field) {
        const auto& value = values.at(allocation.state_offset + field);
        const auto child = ScalarObject(*plan_, value);
        snapshot.fields.push_back({
            .declaration = type.fields.at(field).declaration,
            .value = allocation.fields.at(field),
            .object = child,
            .initialized = value.initialized,
        });
        if (!child) {
          checkpoint.required.push_back(allocation.fields.at(field));
        }
      }
      checkpoint.objects.push_back(std::move(snapshot));
    });
    std::ranges::sort(checkpoint.required);
    const auto duplicate = std::ranges::unique(checkpoint.required);
    checkpoint.required.erase(duplicate.begin(), duplicate.end());
  }

  ir::RegisterId AddValue(const frontend::TypeDescriptor& type) {
    auto& function = *function_;
    function.value_types.push_back(type);
    return function.register_count++;
  }

  std::size_t Emit(ir::Instruction instruction) {
    const auto& source = original_.at(position_);
    instruction.location = source.location;
    instruction.handler = source.handler;
    auto& code = function_->instructions;
    const auto position = code.size();
    code.push_back(std::move(instruction));
    plan_->origins.push_back(origins_[position_]);
    plan_->borrowed_calls.emplace_back(std::nullopt);
    return position;
  }

  void Patch(std::size_t position, std::size_t target) {
    function_->instructions.at(position).index = static_cast<std::uint32_t>(target);
  }

  void Materialize(std::size_t object, const State& values, std::uint64_t& materialized) {
    const auto root_bit = std::uint64_t{1} << object;
    if ((materialized & root_bit) != 0) {
      return;
    }
    const auto reference = plan_->allocations.at(object).reference;
    const auto missing = Emit({.opcode = Opcode::JumpIfNull, .lhs = reference, .location = {}});
    const auto ready = Emit({.opcode = Opcode::Jump, .location = {}});
    Patch(missing, function_->instructions.size());
    // 临时引用只在完整填充后提交；OOM 的异常后继仍保有原来的字段状态。
    const auto to_materialize =
        Reachable(*plan_, values, {.roots = root_bit, .materialized = materialized}) &
        virtual_allocations_;
    const auto group_start = function_->instructions.size();
    std::vector<ir::RegisterId> temporaries(plan_->allocations.size());
    ForEachAllocation(to_materialize, [&](std::size_t node, AllocationSite& allocation) {
      allocation.materialized = true;
      const auto temporary = AddValue(function_->value_types.at(allocation.reference));
      temporaries.at(node) = temporary;
      Emit({
          .opcode = Opcode::NewInstance,
          .dst = temporary,
          .index = allocation.type,
          .location = {},
      });
    });
    ForEachAllocation(to_materialize, [&](std::size_t node, const AllocationSite& allocation) {
      const auto temporary = temporaries.at(node);
      for (std::size_t field = 0; field < allocation.fields.size(); ++field) {
        auto value = allocation.fields.at(field);
        if (const auto child = ScalarObject(*plan_, values.at(allocation.state_offset + field))) {
          const auto child_bit = std::uint64_t{1} << *child;
          value = (materialized & child_bit) != 0 ? plan_->allocations.at(*child).reference
                                                  : temporaries.at(*child);
        }
        Emit({
            .opcode = Opcode::SetField,
            .dst = temporary,
            .lhs = value,
            .index = static_cast<std::uint32_t>(field),
            .location = {},
            .field_declaration =
                program_->native_mode == NativeProgramMode::Reloadable
                    ? std::optional(
                          program_->classes.at(allocation.type).fields.at(field).declaration)
                    : std::nullopt,
        });
      }
    });
    ForEachAllocation(to_materialize, [&](std::size_t node, const AllocationSite& allocation) {
      Emit({
          .opcode = Opcode::Move,
          .dst = allocation.reference,
          .lhs = temporaries.at(node),
          .location = {},
      });
      for (const auto field : allocation.fields) {
        Emit({.opcode = Opcode::LoadNull, .dst = field, .location = {}});
      }
    });
    if (program_->native_mode == NativeProgramMode::Reloadable) {
      auto& first = function_->instructions.at(group_start);
      first.construction = ir::Construction{
          .type = program_->classes.at(first.index).declaration,
          .supplied = {},
          .generated = false,
      };
      function_->instructions.back().completes_construction = true;
    }
    Patch(ready, function_->instructions.size());
    materialized |= to_materialize;
  }

  void Spill(ir::RegisterId reg, const State& values, std::uint64_t& materialized) {
    if (const auto object = ScalarObject(*plan_, values.at(reg))) {
      Materialize(*object, values, materialized);
      Emit({
          .opcode = Opcode::Move,
          .dst = reg,
          .lhs = plan_->allocations.at(*object).reference,
          .location = {},
      });
    }
  }

  void ConditionalField(ir::Instruction instruction, VirtualFieldAccess member) {
    const auto& allocation = plan_->allocations.at(member.allocation);
    const auto missing =
        Emit({.opcode = Opcode::JumpIfNull, .lhs = allocation.reference, .location = {}});
    auto scalar = instruction;
    instruction.index = member.field;
    if (instruction.opcode == Opcode::GetField) {
      instruction.lhs = allocation.reference;
      scalar.lhs = allocation.fields.at(member.field);
    } else {
      instruction.dst = allocation.reference;
      scalar.dst = allocation.fields.at(member.field);
    }
    Emit(instruction);
    const auto ready = Emit({.opcode = Opcode::Jump, .location = {}});
    Patch(missing, function_->instructions.size());
    scalar.opcode = Opcode::Move;
    Emit(scalar);
    Patch(ready, function_->instructions.size());
  }

  void RewriteField(ir::Instruction instruction, VirtualFieldAccess member, const State& values) {
    if ((MayHeap(values) & (std::uint64_t{1} << member.allocation)) != 0) {
      ConditionalField(instruction, member);
      return;
    }
    const auto& allocation = plan_->allocations.at(member.allocation);
    if (instruction.opcode == Opcode::GetField) {
      if (ScalarObject(*plan_, values.at(allocation.state_offset + member.field))) {
        return;
      }
      instruction.opcode = Opcode::Move;
      instruction.lhs = allocation.fields.at(member.field);
    } else {
      instruction.opcode =
          ScalarObject(*plan_, values.at(instruction.lhs)) ? Opcode::LoadNull : Opcode::Move;
      instruction.dst = allocation.fields.at(member.field);
    }
    Emit(instruction);
  }

  void RewriteBorrowedCall(const ir::Instruction& instruction,
                           const BorrowedObject& receiver,
                           const State& values) {
    auto& site = plan_->allocations.at(receiver.allocation);
    site.stack_record = true;
    BorrowedCall record{.fields = {}, .update_callback = receiver.update_callback};
    const auto& capture_cells = receiver.layout->capture_cells;
    for (std::size_t field = 0; field < site.fields.size(); ++field) {
      auto storage = site.fields[field];
      auto offset = site.state_offset + field;
      if (capture_cells[field]) {
        const auto child = SingleObjectIndex(values[offset]);
        const auto& cell = plan_->allocations[child];
        storage = cell.fields.front();
        offset = cell.state_offset;
      }
      if (const auto referenced = ScalarObject(*plan_, values[offset])) {
        // 对象可能在捕获后才物化，借用槽中仍是标量替换的空占位。
        Emit({
            .opcode = Opcode::Move,
            .dst = storage,
            .lhs = plan_->allocations[*referenced].reference,
            .location = {},
        });
      }
      record.fields.push_back(storage);
    }
    Emit({.opcode = Opcode::LoadNull, .dst = instruction.lhs, .location = {}});
    const auto call = Emit(instruction);
    plan_->borrowed_calls.at(call) = std::move(record);
  }

  void RewriteInstruction(ir::Instruction instruction,
                          const ir::RegisterAccess& access,
                          std::optional<std::size_t> allocation,
                          const State& values) {
    const auto left = ScalarObject(*plan_, values.at(instruction.lhs));
    if (const auto receiver = BorrowedReceiver(*plan_, *program_, instruction, values)) {
      RewriteBorrowedCall(instruction, *receiver, values);
      return;
    }
    if (instruction.opcode == Opcode::GetField || instruction.opcode == Opcode::SetField) {
      if (const auto member = VirtualField(*plan_, instruction, values)) {
        RewriteField(instruction, *member, values);
        return;
      }
    }
    if (allocation && plan_->allocations.at(*allocation).can_scalar_replace) {
      const auto& object = plan_->allocations.at(*allocation);
      Emit({
          .opcode = Opcode::LoadNull,
          .dst = object.reference,
          .location = {},
          .construction = instruction.construction,
      });
      for (const auto field : object.fields) {
        Emit({.opcode = Opcode::LoadNull, .dst = field, .location = {}});
      }
      return;
    }
    if ((instruction.opcode == Opcode::Move || instruction.opcode == Opcode::JumpIfNull) && left) {
      return;
    }
    if (instruction.opcode == Opcode::CheckedCast && left &&
        TestVirtualType(*program_, plan_->allocations.at(*left), instruction.index) == true) {
      return;
    }
    if (instruction.opcode == Opcode::IsType && left) {
      if (const auto match =
              TestVirtualType(*program_, plan_->allocations.at(*left), instruction.index)) {
        instruction.opcode = Opcode::LoadBool;
        instruction.immediate = static_cast<std::int64_t>(*match);
        Emit(instruction);
        return;
      }
    }
    if (instruction.opcode == Opcode::Call && left &&
        ir::IsTrivialConstructor(program_->functions.at(instruction.index))) {
      plan_->body_dependencies.push_back(instruction.index);
      // 空生成构造不读取 receiver。保留实际调用的逻辑帧、栈检查和失败边，
      // 仅为未使用的私有参数提供 null；虚拟身份不会进入对象 ABI。
      Emit({.opcode = Opcode::LoadNull, .dst = instruction.lhs, .location = {}});
      Emit(instruction);
      return;
    }
    if (const auto comparison = KnownIdentity(*plan_, instruction, values)) {
      instruction.immediate = static_cast<std::int64_t>(*comparison);
      instruction.opcode = Opcode::LoadBool;
      Emit(instruction);
      return;
    }
    // 同一条指令的后续实参复用前面已物化的共享捕获。
    auto materialized = MustHeap(values) & virtual_allocations_;
    ir::ForEachUse(instruction, access,
                   [&](ir::RegisterId reg) { Spill(reg, values, materialized); });
    if (instruction.opcode == Opcode::Jump || instruction.opcode == Opcode::JumpIfFalse ||
        instruction.opcode == Opcode::JumpIfNull) {
      branches_.emplace_back(function_->instructions.size(), instruction.index);
    }
    Emit(instruction);
  }

  EscapePlan* plan_;
  ir::Function* function_;
  const ir::Program* program_;
  std::span<const std::vector<ir::RegisterId>> live_;
  std::vector<ir::Instruction> original_;
  std::vector<std::size_t> origins_;
  std::vector<std::size_t> targets_;
  std::vector<std::pair<std::size_t, std::size_t>> branches_;
  std::uint64_t virtual_allocations_ = 0;
  std::size_t position_ = 0;
  ir::RegisterId marker_ = 0;
};

}  // namespace
void RewriteEscapes(EscapePlan& plan,
                    const ir::Program& program,
                    std::span<const ir::RegisterAccess> accesses,
                    std::span<const std::vector<ir::RegisterId>> live,
                    const ir::FlowGraph& graph,
                    std::span<const BlockState> blocks,
                    std::span<const std::optional<std::size_t>> allocations) {
  ScalarRewriter(plan, program, live).Run(graph, blocks, accesses, allocations);
}
}  // namespace vela::compiler::native::internal

namespace vela::compiler::native {
namespace {

constexpr std::size_t kMaxScalarArraySize = 8;

bool IsSmallIntegerArray(const ir::Program& program, const ir::Instruction& instruction) {
  if (instruction.opcode != Opcode::NewArray || instruction.immediate <= 0 ||
      !std::cmp_less_equal(instruction.immediate, kMaxScalarArraySize)) {
    return false;
  }
  const auto& layouts = program.layouts;
  const auto& element = layouts.arrays[layouts.array_types[instruction.index]].element;
  return element.kind == layout::Type::Kind::Int && !element.nullable;
}

std::optional<std::size_t> ScalarArraySlot(std::span<const ir::Instruction> code,
                                           ir::RegisterId index,
                                           const ir::RegisterFlow& flow,
                                           std::size_t size) {
  const auto origin = flow.OriginDefinition(index);
  if (!origin || code[*origin].opcode != Opcode::LoadInt) {
    return std::nullopt;
  }
  const auto slot = code[*origin].immediate;
  return slot >= 0 && std::cmp_less(slot, size) ? std::optional(static_cast<std::size_t>(slot))
                                                : std::nullopt;
}

struct ScalarArrayUse final {
  enum class Action : std::uint8_t { Discard, Read, Write };
  std::size_t instruction;
  Action action;
  std::size_t slot = 0;
};

std::optional<std::vector<ScalarArrayUse>> PlanScalarArray(std::span<const ir::Instruction> code,
                                                           const ir::RegisterFlow& flow,
                                                           std::span<const ir::OriginUse> uses,
                                                           std::size_t allocation) {
  const auto size = static_cast<std::size_t>(code[allocation].immediate);
  std::array<bool, kMaxScalarArraySize> initialized{};
  std::vector<ScalarArrayUse> edits;
  for (const auto& use : uses) {
    const auto& instruction = code[use.instruction];
    if (instruction.opcode == Opcode::Move &&
        flow.OriginDefinition(instruction.dst) == allocation) {
      edits.push_back({.instruction = use.instruction, .action = ScalarArrayUse::Action::Discard});
      continue;
    }
    const auto reading = instruction.opcode == Opcode::GetIndex && use.reg == instruction.lhs;
    const auto writing = instruction.opcode == Opcode::SetIndex && use.reg == instruction.dst;
    if (!reading && !writing) {
      return std::nullopt;
    }
    const auto slot =
        ScalarArraySlot(code, reading ? instruction.rhs : instruction.lhs, flow, size);
    if (!slot || (reading && !initialized[*slot])) {
      return std::nullopt;
    }
    initialized[*slot] = true;
    edits.push_back({
        .instruction = use.instruction,
        .action = reading ? ScalarArrayUse::Action::Read : ScalarArrayUse::Action::Write,
        .slot = *slot,
    });
  }
  return edits;
}

void RewriteScalarArray(ir::Function& function,
                        std::span<ir::Instruction> original,
                        std::span<std::uint8_t> discarded,
                        std::size_t allocation,
                        std::span<const ScalarArrayUse> edits) {
  discarded[allocation] = 1;
  const auto first = function.register_count;
  const auto count = static_cast<ir::RegisterId>(original[allocation].immediate);
  function.register_count += count;
  function.value_types.insert(
      function.value_types.end(), count,
      {.kind = frontend::TypeDescriptor::Kind::Int, .name = frontend::kIntTypeName});
  for (const auto& edit : edits) {
    const auto slot = first + static_cast<ir::RegisterId>(edit.slot);
    auto& instruction = original[edit.instruction];
    if (edit.action == ScalarArrayUse::Action::Discard) {
      discarded[edit.instruction] = 1;
    } else {
      const auto read = edit.action == ScalarArrayUse::Action::Read;
      instruction = {
          .opcode = Opcode::Move,
          .dst = read ? instruction.dst : slot,
          .lhs = read ? slot : instruction.rhs,
          .location = instruction.location,
      };
    }
  }
}

void NormalizeScalarArrayDifferences(ir::Function& function, const ir::Program& program) {
  // await 切开局部副本传播。单定义整数及其副本跨该边界仍有同一个来源。
  const auto accesses = ir::AnalyzeRegisterAccesses(function, program.functions);
  const auto values = ir::AnalyzeRegisterFlow(function, accesses);
  for (auto& instruction : function.instructions) {
    if (instruction.opcode == Opcode::SubInt) {
      const auto left = values.origins[instruction.lhs];
      if (left && left == values.origins[instruction.rhs]) {
        instruction.rhs = instruction.lhs;
      }
    }
  }
}

}  // namespace

void ScalarReplaceAsyncArrays(EscapePlan& plan, const ir::Program& program) {
  const auto& source = plan.function.get();
  if (!source.is_async || !source.handlers.empty() || !plan.borrowed_calls.empty() ||
      std::ranges::any_of(
          source.instructions,
          [](const auto& instruction) { return IsJumpOpcode(instruction.opcode); }) ||
      std::ranges::none_of(source.instructions, [&](const auto& instruction) {
        return IsSmallIntegerArray(program, instruction);
      })) {
    return;
  }
  const auto flow = ir::AnalyzeFunctionFlow(source, program.functions);
  const auto uses = ir::FindOriginUses(source, flow);
  std::vector<std::pair<std::size_t, std::vector<ScalarArrayUse>>> arrays;
  for (std::size_t index = 0; index < source.instructions.size(); ++index) {
    const auto& instruction = source.instructions[index];
    if (IsSmallIntegerArray(program, instruction) &&
        flow.values.OriginDefinition(instruction.dst) == index) {
      if (auto edits = PlanScalarArray(source.instructions, flow.values, uses[index], index)) {
        arrays.emplace_back(index, std::move(*edits));
      }
    }
  }
  if (arrays.empty()) {
    return;
  }
  auto& function = plan.function.Rewrite();
  auto& code = function.instructions;
  auto original = std::exchange(code, {});
  auto origins = std::exchange(plan.origins, {});
  std::vector<std::uint8_t> discarded(original.size());
  for (const auto& [allocation, edits] : arrays) {
    RewriteScalarArray(function, original, discarded, allocation, edits);
  }
  for (std::size_t index = 0; index < original.size(); ++index) {
    if (discarded[index] == 0) {
      code.push_back(std::move(original[index]));
      plan.origins.push_back(origins[index]);
    }
  }
  NormalizeScalarArrayDifferences(function, program);
  ir::Optimize(function, program.functions, &plan.origins);
}

}  // namespace vela::compiler::native
