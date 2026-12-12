#include "compiler/native/native_roots.h"
#include "compiler/native/field_access.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <queue>
#include <span>
#include <tuple>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "base/type_kind.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/ir/analysis.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/register_set.h"
#include "compiler/native/struct_values.h"

namespace vela::compiler::native {
namespace {

bool HasManagedValue(const ir::Function& function, ir::RegisterId reg) {
  return ManagedSlotCount(function.value_types.at(reg)) != 0;
}

void PropagateCopies(std::span<const std::vector<ir::RegisterId>> copies,
                     std::vector<std::uint8_t>& values) {
  std::vector<ir::RegisterId> pending;
  for (ir::RegisterId reg = 0; reg < values.size(); ++reg) {
    if (values[reg] != 0) {
      pending.push_back(reg);
    }
  }
  while (!pending.empty()) {
    const auto reg = pending.back();
    pending.pop_back();
    for (const auto copy : copies[reg]) {
      if (values[copy] == 0) {
        values[copy] = 1;
        pending.push_back(copy);
      }
    }
  }
}

bool HasImmutableField(const ir::Function& function,
                       const ir::Instruction& instruction,
                       const FieldTargets& fields) {
  const auto& receiver = function.value_types[instruction.lhs];
  if (UsesCallableLayout(receiver.kind)) {
    // 闭包字段在创建后不再替换；可变捕获的内容另存于 Cell，其载荷不满足此条件。
    return !instruction.field_declaration;
  }
  const auto* owner = fields.FindClass(receiver);
  if (owner == nullptr || owner->kind != ir::Class::Kind::Instance || owner->callable ||
      function.is_generated_constructor) {
    return false;
  }
  const auto& field = owner->fields[instruction.index];
  return field.binding == frontend::BindingKind::Constant &&
         field.reactivity == frontend::Reactivity::None;
}

std::vector<std::uint8_t> FindInstanceRootedValues(const ir::Function& function,
                                                   std::span<const ir::RegisterAccess> accesses,
                                                   std::span<const std::uint8_t> readonly_globals,
                                                   std::span<const ir::RegisterId> materialized,
                                                   const FieldTargets* fields,
                                                   NativeCallableOwnership callable) {
  const auto count = function.register_count;
  std::vector<std::uint8_t> rooted(count);
  if (function.is_async) {
    return rooted;
  }
  std::vector<std::uint8_t> unknown(count);
  std::vector<std::uint8_t> defined(count);
  std::vector<std::vector<ir::RegisterId>> copies(count);
  for (ir::RegisterId reg = 0; reg < function.parameter_count; ++reg) {
    unknown[reg] = 1;
    defined[reg] = 1;
  }
  const auto& signature = function.signature;
  if (callable == NativeCallableOwnership::CallerRooted && signature &&
      signature->hidden_parameters == 1 && !signature->receiver &&
      UsesCallableLayout(function.value_types.front().kind)) {
    // 普通闭包入口由调用方保活 callable；它的不可变字段链覆盖本次同步调用。
    rooted[0] = 1;
    unknown[0] = 0;
  }
  for (const auto reg : materialized) {
    unknown[reg] = 1;
  }
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions[index];
    if (!accesses[index].defines_value) {
      continue;
    }
    const auto reg = instruction.dst;
    defined[reg] = 1;
    switch (instruction.opcode) {
      case Opcode::LoadNull:
      case Opcode::LoadString:
      case Opcode::LoadConstantCallable:
        rooted[reg] = 1;
        break;
      case Opcode::GetGlobal:
        if (!readonly_globals.empty() && readonly_globals[instruction.index] != 0) {
          rooted[reg] = 1;
        } else {
          unknown[reg] = 1;
        }
        break;
      case Opcode::Move:
        copies[instruction.lhs].push_back(reg);
        break;
      case Opcode::GetField:
        if (fields != nullptr && !instruction.inline_value &&
            function.value_types[reg].value_layout == nullptr &&
            HasImmutableField(function, instruction, *fields)) {
          copies[instruction.lhs].push_back(reg);
        } else {
          unknown[reg] = 1;
        }
        break;
      default:
        unknown[reg] = 1;
        break;
    }
  }
  // 借用入口的字段由原生参数初始化，没有 IR 定义；它们仍须污染全部 Move 派生链。
  for (ir::RegisterId reg = 0; reg < count; ++reg) {
    if (defined[reg] == 0) {
      unknown[reg] = 1;
    }
  }
  // 任一未知定义都会污染整个 Move 派生链；另外要求实际连接到实例根或 null，
  // 无入口来源的循环 Move 不能凭自身证明存活。两次传播都按边线性处理。
  PropagateCopies(copies, unknown);
  PropagateCopies(copies, rooted);
  for (ir::RegisterId reg = 0; reg < count; ++reg) {
    auto& value = rooted[reg];
    value = static_cast<std::uint8_t>(value != 0 && unknown[reg] == 0);
  }
  return rooted;
}

struct RootLifetime final {
  ir::RegisterId reg = 0;
  std::size_t begin = std::numeric_limits<std::size_t>::max();
  std::size_t end = 0;

  void Include(std::size_t instruction) {
    begin = std::min(begin, instruction);
    end = std::max(end, instruction);
  }
};

void AssignRootSlots(NativeRootPlan& plan,
                     const ir::Function& function,
                     std::span<const RootLifetime> lifetimes) {
  ir::RegisterSet candidates(lifetimes.size());
  for (const auto& stores : plan.stores) {
    for (const auto reg : stores) {
      candidates.Insert(reg);
    }
  }
  std::vector<RootLifetime> ordered;
  candidates.ForEach([&](ir::RegisterId reg) {
    auto lifetime = lifetimes[reg];
    lifetime.reg = reg;
    ordered.push_back(lifetime);
  });
  std::ranges::sort(ordered, [](const auto& left, const auto& right) {
    return left.begin != right.begin ? left.begin < right.begin : left.reg < right.reg;
  });
  using SlotEnd = std::tuple<std::size_t, std::size_t, std::size_t>;
  std::priority_queue<SlotEnd, std::vector<SlotEnd>, std::greater<>> active;
  absl::flat_hash_map<std::size_t,
                      std::priority_queue<std::size_t, std::vector<std::size_t>, std::greater<>>>
      free_spans;
  for (const auto& lifetime : ordered) {
    // 同一指令的输入、输出和清空点共用边界，不能因成功路径上的定义而覆盖异常活跃值。
    while (!active.empty() && std::get<0>(active.top()) < lifetime.begin) {
      const auto [end, slot, width] = active.top();
      free_spans[width].push(slot);
      active.pop();
    }
    const auto width = ManagedSlotCount(function.value_types.at(lifetime.reg));
    auto& available = free_spans[width];
    std::size_t slot = 0;
    if (available.empty()) {
      slot = plan.count;
      plan.count += width;
    } else {
      slot = available.top();
      available.pop();
    }
    plan.slots.emplace(lifetime.reg, slot);
    active.emplace(lifetime.end, slot, width);
  }
  for (auto& clears : plan.clears) {
    std::erase_if(clears, [&](ir::RegisterId reg) { return !plan.slots.contains(reg); });
  }
}

void AssignImportRoots(NativeRootPlan& plan, const ir::Function& function) {
  for (ir::RegisterId reg = 0; reg < function.parameter_count; ++reg) {
    if (HasManagedValue(function, reg)) {
      plan.slots.emplace(reg, plan.count);
      plan.count += ManagedSlotCount(function.value_types.at(reg));
    }
  }
}

void PlanSafepoints(NativeRootPlan& plan,
                    const ir::Function& function,
                    std::span<const ir::InstructionEffects> effects,
                    NativeDebugging debugging) {
  const auto& instructions = function.instructions;
  for (std::size_t index = 0; index < instructions.size(); ++index) {
    const auto& instruction = instructions.at(index);
    const auto backward = ir::IsBackJump(instruction, index);
    const auto source_line =
        debugging == NativeDebugging::SourceLines &&
        (index == 0 || instruction.location.line != instructions.at(index - 1).location.line);
    if (debugging == NativeDebugging::Instructions || index == 0 || backward || source_line ||
        instruction.opcode == Opcode::Return) {
      plan.safepoints.at(index) |= kNativeSafepointBoundary;
    }
    if (effects[index].MayCollectOnSuccess()) {
      plan.safepoints.at(index) |= kNativeSafepointBeforeRuntime;
      if (index + 1 < instructions.size()) {
        plan.safepoints.at(index + 1) |= kNativeSafepointAfterRuntime;
      }
    }
    if (instruction.opcode == Opcode::SetField && instruction.field_declaration) {
      plan.safepoints.at(index) |= kNativeSafepointRecovery;
    }
  }
  for (const auto& handler : function.handlers) {
    plan.safepoints.at(handler.target) |= kNativeSafepointBoundary;
  }
}

void RecordSuspension(NativeRootPlan& plan,
                      const ir::Function& function,
                      const ir::FlowGraph& graph,
                      std::span<const ir::BlockLiveness> blocks,
                      std::size_t index,
                      const ir::RegisterSet& live) {
  const auto& instruction = function.instructions.at(index);
  if (instruction.opcode != Opcode::Await) {
    return;
  }
  auto saved_live = live;
  saved_live.Erase(instruction.dst);
  if (instruction.handler) {
    const auto target = function.handlers.at(*instruction.handler).target;
    const auto exceptional_block = blocks.subspan(graph.instruction_blocks.at(target));
    const auto& exceptional = exceptional_block.front().live_in;
    saved_live.UnionWith(exceptional);
  }
  auto& saved = plan.suspended.at(index);
  saved.clear();
  saved_live.ForEach([&](ir::RegisterId reg) { saved.push_back(reg); });
}

void PlanRematerialization(NativeRootPlan& plan,
                           const ir::Function& function,
                           std::span<const ir::RegisterAccess> accesses) {
  if (std::ranges::none_of(plan.suspended, [](const auto& values) { return !values.empty(); })) {
    return;
  }
  std::vector<std::size_t> definitions(function.register_count);
  std::vector<std::size_t> positions(function.register_count);
  for (std::size_t index = 0; index < function.instructions.size(); ++index) {
    const auto& instruction = function.instructions.at(index);
    if (accesses[index].defines_value) {
      ++definitions.at(instruction.dst);
      positions.at(instruction.dst) = index;
    }
  }
  for (std::size_t index = 0; index < plan.suspended.size(); ++index) {
    std::erase_if(plan.suspended.at(index), [&](ir::RegisterId reg) {
      if (reg < function.parameter_count || definitions.at(reg) != 1) {
        return false;
      }
      const auto position = positions.at(reg);
      const auto opcode = function.instructions.at(position).opcode;
      if (opcode != Opcode::LoadInt && opcode != Opcode::LoadDouble && opcode != Opcode::LoadBool &&
          opcode != Opcode::LoadNull) {
        return false;
      }
      plan.rematerialized.at(index).push_back(position);
      return true;
    });
  }
}

NativeRootPlan InitializeRoots(const ir::Function& function,
                               NativeProgramMode mode,
                               NativeDebugging debugging,
                               NativeRecoveryRequirements recovery,
                               std::span<const ir::InstructionEffects> effects) {
  NativeRootPlan plan;
  plan.debug_values = debugging == NativeDebugging::Instructions;
  plan.bounded_polls = debugging == NativeDebugging::Safepoints;
  plan.stores.resize(function.instructions.size());
  plan.clears.resize(function.instructions.size());
  plan.suspended.resize(function.instructions.size());
  plan.rematerialized.resize(function.instructions.size());
  plan.safepoints.resize(function.instructions.size());
  plan.checkpoints.resize(function.instructions.size());
  plan.minimum_temporary_count = recovery.minimum_temporary_count;
  if (!recovery.safepoints.empty()) {
    plan.safepoints.assign(recovery.safepoints.begin(), recovery.safepoints.end());
  } else if (mode == NativeProgramMode::Reloadable || plan.debug_values) {
    PlanSafepoints(plan, function, effects, debugging);
  } else {
    // Closed AOT 的宿主入口和运行时调用已有控制边界；纯脚本回边仍须观察跨线程请求，
    // 否则无分配循环会阻止所属 Isolate 停止。它不需要热更新或逐行调试元数据。
    for (std::size_t index = 0; index < function.instructions.size(); ++index) {
      if (ir::IsBackJump(function.instructions[index], index)) {
        plan.safepoints[index] = kNativeSafepointBoundary;
      }
    }
  }
  return plan;
}

struct InstructionLiveness final {
  std::reference_wrapper<const ir::RegisterSet> before;
  std::reference_wrapper<const ir::RegisterSet> after;
};

void RecordLiveRoots(NativeRootPlan& plan,
                     const ir::Function& function,
                     std::size_t index,
                     const ir::RegisterAccess& access,
                     const ir::InstructionEffects& effects,
                     InstructionLiveness liveness,
                     std::span<const std::uint8_t> instance_roots,
                     std::span<RootLifetime> lifetimes) {
  const auto& instruction = function.instructions[index];
  auto& stores = plan.stores[index];
  auto& clears = plan.clears[index];
  const auto safepoint = plan.safepoints[index] != 0 || effects.MayCollect();
  const auto& after = liveness.after.get();
  liveness.before.get().ForEach([&](ir::RegisterId reg) {
    if (!HasManagedValue(function, reg) || instance_roots[reg] != 0) {
      return;
    }
    lifetimes[reg].Include(index);
    if (safepoint) {
      stores.push_back(reg);
    }
    if (!after.Has(reg)) {
      clears.push_back(reg);
    }
  });
  if (access.defines_value && HasManagedValue(function, instruction.dst) &&
      instance_roots[instruction.dst] == 0) {
    clears.push_back(instruction.dst);
    // 逆向传递只会从成功后继删除 dst；其余 after 值已包含在 before 中。
    lifetimes[instruction.dst].Include(index);
  }
  std::ranges::sort(clears);
  const auto duplicate = std::ranges::unique(clears);
  clears.erase(duplicate.begin(), duplicate.end());
}

}  // namespace

NativeRootPlan PlanNativeRoots(const ir::Function& function,
                               std::span<const ir::Function> functions,
                               NativeProgramMode mode,
                               NativeDebugging debugging,
                               NativeRecoveryRequirements recovery,
                               std::span<const std::uint8_t> readonly_globals,
                               const FieldTargets* fields,
                               NativeCallableOwnership callable) {
  std::vector<ir::RegisterAccess> accesses;
  std::vector<ir::InstructionEffects> effects;
  const auto needs_function_analysis =
      function.native_symbol.empty() ||
      (recovery.safepoints.empty() &&
       (mode == NativeProgramMode::Reloadable || debugging == NativeDebugging::Instructions));
  if (needs_function_analysis) {
    accesses = ir::AnalyzeRegisterAccesses(function, functions);
    effects.reserve(function.instructions.size());
    for (std::size_t index = 0; index < function.instructions.size(); ++index) {
      effects.push_back(
          ir::AnalyzeEffects(function, function.instructions[index], accesses[index]));
    }
  }
  auto plan = InitializeRoots(function, mode, debugging, recovery, effects);
  if (!function.native_symbol.empty()) {
    AssignImportRoots(plan, function);
    return plan;
  }
  const auto graph = ir::BuildFlowGraph(function);
  if (mode != NativeProgramMode::Closed || debugging != NativeDebugging::Safepoints) {
    readonly_globals = {};
    fields = nullptr;
    callable = NativeCallableOwnership::Unknown;
  }
  const auto instance_roots = FindInstanceRootedValues(function, accesses, readonly_globals,
                                                       recovery.materialized, fields, callable);
  const auto required = recovery.values;
  const auto blocks = ir::AnalyzeBlockLiveness(function, graph, accesses, effects, required,
                                               recovery.uniform_values);
  std::vector<RootLifetime> lifetimes(function.register_count);
  ir::RegisterSet after(function.register_count);
  for (std::size_t block_index = 0; block_index < graph.blocks.size(); ++block_index) {
    const auto& block = graph.blocks.at(block_index);
    auto live = blocks.at(block_index).live_out;
    for (auto position = block.end; position > block.begin;) {
      const auto index = --position;
      const auto& instruction = function.instructions.at(index);
      const auto& access = accesses[index];
      after = live;
      RecordSuspension(plan, function, graph, blocks, index, after);
      ir::TransferLiveness(
          function, graph, blocks, instruction, access, live,
          {
              .at_instruction =
                  required.empty() ? std::span<const ir::RegisterId>{} : required[index],
              .uniform = recovery.uniform_values,
          },
          &effects[index]);
      if (mode == NativeProgramMode::Reloadable || plan.debug_values) {
        live.ForEach([&](ir::RegisterId reg) { plan.checkpoints[index].push_back(reg); });
      }
      RecordLiveRoots(plan, function, index, access, effects[index],
                      {.before = live, .after = after}, instance_roots, lifetimes);
    }
  }
  AssignRootSlots(plan, function, lifetimes);
  plan.count = std::max(plan.count, recovery.minimum_root_count);
  PlanRematerialization(plan, function, accesses);
  return plan;
}

}  // namespace vela::compiler::native
