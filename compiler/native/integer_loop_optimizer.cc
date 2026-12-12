#include "compiler/native/integer_loop_optimizer.h"
#include "runtime/native/native_memory_layout.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AliasAnalysis.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/Analysis/ConstantFolding.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/MemoryLocation.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/ScalarEvolutionExpressions.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/Analysis.h>
#include <llvm/IR/Argument.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/PatternMatch.h>
#include <llvm/IR/ValueHandle.h>
#include <llvm/Support/AtomicOrdering.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ModRef.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/CorrelatedValuePropagation.h>
#include <llvm/Transforms/Scalar/DCE.h>
#include <llvm/Transforms/Scalar/DeadStoreElimination.h>
#include <llvm/Transforms/Scalar/EarlyCSE.h>
#include <llvm/Transforms/Scalar/JumpThreading.h>
#include <llvm/Transforms/Scalar/LICM.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/LCSSA.h>
#include <llvm/Transforms/Utils/Local.h>
#include <llvm/Transforms/Utils/LoopSimplify.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>
#include <llvm/Transforms/Utils/ScalarEvolutionExpander.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

#include "compiler/native/field_loop_optimizer.h"
#include "compiler/native/function_emitter.h"
#include "compiler/native/local_ssa.h"
#include "compiler/native/loop_cloning.h"
#include "compiler/native/memory_regions.h"
#include "compiler/native/strided_bounds.h"
#include "runtime/value/value.h"

namespace vela::compiler::native {

std::optional<CheckedUpdate> MatchCheckedUpdate(llvm::Value* result,
                                                const llvm::Loop& loop,
                                                llvm::ArrayRef<llvm::Intrinsic::ID> operations) {
  auto* value = llvm::dyn_cast<llvm::ExtractValueInst>(result);
  if (value == nullptr || value->getNumIndices() != 1 || value->getIndices().front() != 0) {
    return std::nullopt;
  }
  auto* call = llvm::dyn_cast<llvm::WithOverflowInst>(value->getAggregateOperand());
  if (call == nullptr || !std::ranges::contains(operations, call->getIntrinsicID()) ||
      !loop.contains(call)) {
    return std::nullopt;
  }
  llvm::ExtractValueInst* overflow = nullptr;
  for (auto* user : call->users()) {
    if (user == value) {
      continue;
    }
    auto* extract = llvm::dyn_cast<llvm::ExtractValueInst>(user);
    if (extract == nullptr || overflow != nullptr || extract->getNumIndices() != 1 ||
        extract->getIndices().front() != 1) {
      return std::nullopt;
    }
    overflow = extract;
  }
  if (overflow == nullptr || !overflow->hasOneUse()) {
    return std::nullopt;
  }
  auto* branch = llvm::dyn_cast<llvm::CondBrInst>(call->getParent()->getTerminator());
  if (branch == nullptr) {
    return std::nullopt;
  }
  auto* condition = branch->getCondition();
  unsigned failure_edge = 0;
  if (condition != overflow) {
    if (!llvm::PatternMatch::match(
            condition, llvm::PatternMatch::m_Not(llvm::PatternMatch::m_Specific(overflow)))) {
      return std::nullopt;
    }
    failure_edge = 1;
  }
  auto* failed = branch->getSuccessor(failure_edge);
  auto* ready = branch->getSuccessor(1 - failure_edge);
  if (loop.contains(failed) || !loop.contains(ready)) {
    return std::nullopt;
  }
  return CheckedUpdate{
      .call = call,
      .value = value,
      .overflow = overflow,
      .branch = branch,
      .failed = failed,
      .ready = ready,
  };
}

namespace {

constexpr auto kIntegerBits = std::numeric_limits<std::uint64_t>::digits;
constexpr auto kValueKindBits = std::numeric_limits<std::uint8_t>::digits;
// 常见的归约只有两组受查更新，内联容纳其指令集合。
constexpr unsigned kInlineAllowedValues = 16;
using AllowedInstructions = llvm::SmallPtrSet<llvm::Value*, kInlineAllowedValues>;
constexpr unsigned kInlinePollBlocks = 16;
constexpr unsigned kInlineGuardValues = 32;

constexpr std::array<llvm::Intrinsic::ID, 2> kAdditiveUpdates{
    llvm::Intrinsic::sadd_with_overflow,
    llvm::Intrinsic::ssub_with_overflow,
};

struct CountedLoop {
  llvm::Loop* loop;
  llvm::PHINode* index;
  llvm::Value* bound;
  llvm::ICmpInst* comparison;
  llvm::CondBrInst* condition;
  unsigned exit_edge;
  llvm::Instruction* increment;
  std::optional<CheckedUpdate> step;
  int direction;
};

struct IndexStep final {
  llvm::Instruction* increment;
  std::optional<CheckedUpdate> checked;
  int direction;
};

std::optional<IndexStep> MatchIndexStep(llvm::Loop& loop, llvm::PHINode& index) {
  auto* incoming = index.getIncomingValueForBlock(loop.getLoopLatch());
  const auto checked = MatchCheckedUpdate(incoming, loop, kAdditiveUpdates);
  auto* increment = checked ? static_cast<llvm::Instruction*>(checked->call)
                            : llvm::dyn_cast<llvm::BinaryOperator>(incoming);
  if (increment == nullptr || !loop.contains(increment)) {
    return std::nullopt;
  }
  const auto opcode = increment->getOpcode();
  if (!checked && opcode != llvm::Instruction::Add && opcode != llvm::Instruction::Sub) {
    return std::nullopt;
  }
  auto* left = increment->getOperand(0);
  auto* right = increment->getOperand(1);
  const bool adding = checked
                          ? checked->call->getIntrinsicID() == llvm::Intrinsic::sadd_with_overflow
                          : opcode == llvm::Instruction::Add;
  if (right == &index && adding) {
    std::swap(left, right);
  }
  const auto* constant = llvm::dyn_cast<llvm::ConstantInt>(right);
  if (left != &index || constant == nullptr || (!constant->isOne() && !constant->isMinusOne())) {
    return std::nullopt;
  }
  return IndexStep{
      .increment = increment,
      .checked = checked,
      .direction = (adding ? 1 : -1) * (constant->isOne() ? 1 : -1),
  };
}

llvm::CmpInst::Predicate EffectivePredicate(const llvm::ICmpInst& comparison) {
  // LLVM 可将已证明同号的有符号比较改为 unsigned；保留其范围证明。
  return comparison.hasSameSign() ? comparison.getSignedPredicate() : comparison.getPredicate();
}

std::optional<CountedLoop> MatchLoopExit(llvm::Loop& loop,
                                         llvm::BasicBlock* block,
                                         llvm::DominatorTree& dominators,
                                         const llvm::SmallPtrSetImpl<llvm::Value*>* stable) {
  auto* branch = llvm::dyn_cast<llvm::CondBrInst>(block->getTerminator());
  if (branch == nullptr) {
    return std::nullopt;
  }
  auto* condition = branch->getCondition();
  llvm::Value* unwrapped = nullptr;
  const bool inverted = llvm::PatternMatch::match(
      condition, llvm::PatternMatch::m_Not(llvm::PatternMatch::m_Value(unwrapped)));
  auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(inverted ? unwrapped : condition);
  if (comparison == nullptr) {
    return std::nullopt;
  }
  const auto true_inside = loop.contains(branch->getSuccessor(0));
  const auto false_inside = loop.contains(branch->getSuccessor(1));
  if (true_inside == false_inside) {
    return std::nullopt;
  }
  const unsigned exit_edge = true_inside ? 1U : 0U;
  auto predicate = EffectivePredicate(*comparison);
  if (inverted == (exit_edge == 1)) {
    predicate = llvm::CmpInst::getInversePredicate(predicate);
  }
  auto* index = llvm::dyn_cast<llvm::PHINode>(comparison->getOperand(0));
  auto* bound = comparison->getOperand(1);
  if (index == nullptr || index->getParent() != loop.getHeader()) {
    index = llvm::dyn_cast<llvm::PHINode>(bound);
    bound = comparison->getOperand(0);
    predicate = llvm::CmpInst::getSwappedPredicate(predicate);
  }
  if (index == nullptr || index->getParent() != loop.getHeader() ||
      !index->getType()->isIntegerTy(kIntegerBits) ||
      (!loop.isLoopInvariant(bound) && (stable == nullptr || !stable->contains(bound)))) {
    return std::nullopt;
  }
  const auto step = MatchIndexStep(loop, *index);
  if (!step) {
    return std::nullopt;
  }
  auto* increment = step->increment;
  auto* update_block = increment->getParent();
  // 严格有符号比较的继续边支配单位步进时，即使 NSW 丢失也能证明不会溢出。
  if (!dominators.dominates(block, update_block) ||
      (!step->checked && !increment->hasNoSignedWrap() &&
       !dominators.dominates(llvm::BasicBlockEdge(block, branch->getSuccessor(1 - exit_edge)),
                             update_block))) {
    return std::nullopt;
  }
  const auto expected = step->direction == 1 ? llvm::CmpInst::ICMP_SLT : llvm::CmpInst::ICMP_SGT;
  if (predicate == expected) {
    return CountedLoop{
        .loop = &loop,
        .index = index,
        .bound = bound,
        .comparison = comparison,
        .condition = branch,
        .exit_edge = exit_edge,
        .increment = increment,
        .step = step->checked,
        .direction = step->direction,
    };
  }
  return std::nullopt;
}

std::optional<CountedLoop> MatchCountedLoop(
    llvm::Loop& loop,
    llvm::DominatorTree& dominators,
    const llvm::SmallPtrSetImpl<llvm::Value*>* stable = nullptr) {
  if (!loop.isLoopSimplifyForm()) {
    return std::nullopt;
  }
  auto* header = loop.getHeader();
  if (loop.isLoopExiting(header)) {
    if (const auto counted = MatchLoopExit(loop, header, dominators, stable)) {
      return counted;
    }
  }
  llvm::SmallVector<llvm::BasicBlock*> exits;
  loop.getExitingBlocks(exits);
  for (auto* block : exits) {
    if (block == header) {
      continue;
    }
    const auto counted = MatchLoopExit(loop, block, dominators, stable);
    if (counted) {
      return counted;
    }
  }
  return std::nullopt;
}

// 纯计算内核最多延迟一个有界片段的停止请求。入口保留请求检查；包含宿主、分配、
// 非纯脚本调用或调试逐行观测的循环仍执行原安全点。限制同时覆盖迭代数与代码体积。

struct BoundedPoll final {
  llvm::CondBrInst* branch;
  unsigned ready_edge;
  bool guarded_poll = false;
};

struct BoundedRegion final {
  // 保持非聚合类型；return {} 不能对 DenseMap 的 explicit 构造器做拷贝列表初始化。
  BoundedRegion() = default;
  std::vector<BoundedPoll> polls;
  std::vector<BoundedPoll> guards;
  llvm::SmallVector<llvm::BasicBlock*, kInlinePollBlocks> blocks;
  llvm::SmallVector<const llvm::StoreInst*, kInlinePollBlocks> stores;
  llvm::SmallVector<const llvm::CallBase*, kInlinePollBlocks> writing_calls;
  llvm::SmallVector<const llvm::IntrinsicInst*, kInlinePollBlocks> checked_additions;
  llvm::DenseMap<const llvm::Value*, llvm::Value*> projections;
  std::uint64_t instructions = 0;
  bool has_other_writes = false;
};

llvm::Constant* PollReadyValue(llvm::Value* value, const llvm::DataLayout& layout) {
  if (auto* constant = llvm::dyn_cast<llvm::Constant>(value)) {
    return constant;
  }
  auto* instruction = llvm::dyn_cast<llvm::Instruction>(value);
  if (instruction == nullptr) {
    return nullptr;
  }
  if (const auto* state = instruction->getMetadata(kNativePollReadyStateMetadata)) {
    return llvm::mdconst::extract<llvm::Constant>(state->getOperand(0));
  }
  if (!llvm::isa<llvm::CastInst, llvm::BinaryOperator, llvm::ICmpInst>(instruction)) {
    return nullptr;
  }
  llvm::SmallVector<llvm::Constant*, 2> operands;
  for (auto& operand : instruction->operands()) {
    auto* ready = PollReadyValue(operand, layout);
    if (ready == nullptr) {
      return nullptr;
    }
    operands.push_back(ready);
  }
  return llvm::ConstantFoldInstOperands(instruction, operands, layout);
}

void ProjectSuccessfulPhis(const llvm::Loop& loop, BoundedRegion& region) {
  const llvm::SmallPtrSet<llvm::BasicBlock*, kInlinePollBlocks> successful(region.blocks.begin(),
                                                                           region.blocks.end());
  for (auto* block : region.blocks) {
    if (block == loop.getHeader()) {
      continue;
    }
    for (auto& phi : block->phis()) {
      llvm::Value* selected = nullptr;
      bool unique = true;
      for (unsigned index = 0; index < phi.getNumIncomingValues(); ++index) {
        if (!successful.contains(phi.getIncomingBlock(index))) {
          continue;
        }
        auto* incoming = phi.getIncomingValue(index);
        if (selected != nullptr && selected != incoming) {
          unique = false;
          break;
        }
        selected = incoming;
      }
      if (unique && selected != nullptr) {
        region.projections.try_emplace(&phi, selected);
      }
    }
  }
}

BoundedRegion FindBoundedRegion(const llvm::Loop& loop,
                                const llvm::SmallPtrSetImpl<const llvm::BasicBlock*>& failures) {
  BoundedRegion region;
  if (!loop.getSubLoops().empty()) {
    return region;
  }
  llvm::SmallVector<llvm::BasicBlock*, kInlinePollBlocks> pending{loop.getHeader()};
  llvm::SmallPtrSet<llvm::BasicBlock*, kInlinePollBlocks> visited;
  while (!pending.empty()) {
    auto* block = pending.pop_back_val();
    if (!loop.contains(block) || !visited.insert(block).second) {
      continue;
    }
    // 只累计无请求路径可执行的块；冷恢复、物化和错误处理不消耗免轮询工作预算。
    region.instructions += block->size();
    region.blocks.push_back(block);
    if (std::ranges::any_of(*block, [](const auto& instruction) {
          const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction);
          return call != nullptr && !llvm::isa<llvm::IntrinsicInst>(call);
        })) {
      return {};
    }
    auto* branch = llvm::dyn_cast<llvm::CondBrInst>(block->getTerminator());
    if (branch == nullptr) {
      pending.append(llvm::succ_begin(block), llvm::succ_end(block));
      continue;
    }
    const auto first_failed = failures.contains(branch->getSuccessor(0));
    const auto second_failed = failures.contains(branch->getSuccessor(1));
    if (branch->getMetadata(kNativeBoundedPollMetadata) != nullptr) {
      const auto ready = FindReadyPollEdge(*branch);
      if (!ready) {
        if (first_failed == second_failed) {
          return {};
        }
        // LLVM 可把请求检查与缓存守卫合并；只有真实冷恢复边才能进入稳定性证明，
        // 不能把守卫的未知条件直接当作无请求常量删除。
        const auto ready_edge = static_cast<unsigned>(first_failed);
        region.guards.push_back({.branch = branch, .ready_edge = ready_edge, .guarded_poll = true});
        pending.push_back(branch->getSuccessor(ready_edge));
        continue;
      }
      region.polls.push_back({.branch = branch, .ready_edge = *ready});
      // 标记的慢边负责请求处理；纯叶调用的正常计算不包含那里的运行时调用。
      pending.push_back(branch->getSuccessor(*ready));
    } else if (first_failed || second_failed) {
      if (first_failed == second_failed) {
        return {};
      }
      const auto ready_edge = static_cast<unsigned>(first_failed);
      region.guards.push_back({.branch = branch, .ready_edge = ready_edge});
      pending.push_back(branch->getSuccessor(ready_edge));
    } else {
      pending.append(llvm::succ_begin(block), llvm::succ_end(block));
    }
  }
  ProjectSuccessfulPhis(loop, region);
  return region;
}

using GuardEqualities = llvm::DenseMap<llvm::Value*, llvm::Constant*>;

bool IsPollConditionInstruction(const llvm::Instruction& instruction) {
  return llvm::isa<llvm::LoadInst, llvm::GetElementPtrInst, llvm::CastInst, llvm::BinaryOperator,
                   llvm::ICmpInst>(instruction);
}

void CollectGuardEqualities(llvm::Value* value, bool ready, GuardEqualities& equalities) {
  llvm::Value* inverted = nullptr;
  if (llvm::PatternMatch::match(value,
                                llvm::PatternMatch::m_Not(llvm::PatternMatch::m_Value(inverted)))) {
    CollectGuardEqualities(inverted, !ready, equalities);
    return;
  }
  if (auto* binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    if ((ready && binary->getOpcode() == llvm::Instruction::And) ||
        (!ready && binary->getOpcode() == llvm::Instruction::Or)) {
      CollectGuardEqualities(binary->getOperand(0), ready, equalities);
      CollectGuardEqualities(binary->getOperand(1), ready, equalities);
    }
    return;
  }
  const auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(value);
  if (comparison == nullptr || (ready ? comparison->getPredicate() != llvm::CmpInst::ICMP_EQ
                                      : comparison->getPredicate() != llvm::CmpInst::ICMP_NE)) {
    return;
  }
  auto* left = comparison->getOperand(0);
  auto* right = comparison->getOperand(1);
  if (llvm::isa<llvm::Constant>(left)) {
    std::swap(left, right);
  }
  if (auto* constant = llvm::dyn_cast<llvm::Constant>(right)) {
    equalities.try_emplace(left, constant);
  }
}

enum class GuardLoadMode : std::uint8_t { Stable, BoundedPoll };

bool IsDeferredPollLoad(const llvm::LoadInst& load) {
  return !load.isVolatile() && load.isAtomic() &&
         load.getOrdering() == llvm::AtomicOrdering::Monotonic &&
         load.getMetadata(kNativePollRequestMetadata) != nullptr;
}

void CollectGuardWrites(BoundedRegion& region) {
  for (const auto* block : region.blocks) {
    for (const auto& instruction : *block) {
      if (const auto* intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction);
          intrinsic != nullptr &&
          intrinsic->getIntrinsicID() == llvm::Intrinsic::sadd_with_overflow) {
        region.checked_additions.push_back(intrinsic);
      }
      if (!instruction.mayWriteToMemory()) {
        continue;
      }
      if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        region.stores.push_back(store);
      } else if (const auto* call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        region.writing_calls.push_back(call);
      } else if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
                 load == nullptr || !IsDeferredPollLoad(*load)) {
        region.has_other_writes = true;
      }
    }
  }
}

bool IsGuardLoadPreserved(const llvm::LoadInst& load,
                          const llvm::MemoryLocation& location,
                          const llvm::StoreInst& store,
                          llvm::Constant* expected,
                          llvm::AAResults& aliases) {
  const auto overlap = aliases.alias(location, llvm::MemoryLocation::get(&store));
  if (overlap == llvm::AliasResult::NoAlias) {
    return true;
  }
  // 已检查的标签可在片段内重复写入同一值。宽存储只有 MustAlias 才能
  // 保留此证明，防止相同常量的错位部分覆盖改变读取结果。
  return expected != nullptr && store.isSimple() && store.getValueOperand() == expected &&
         (load.getType()->isIntegerTy(kValueKindBits) || overlap == llvm::AliasResult::MustAlias);
}

bool CanCopyGuardLoad(llvm::LoadInst& load,
                      const BoundedRegion& region,
                      llvm::Constant* expected,
                      llvm::AAResults& aliases,
                      GuardLoadMode mode) {
  const auto deferred_request = mode == GuardLoadMode::BoundedPoll && IsDeferredPollLoad(load);
  if (deferred_request) {
    // 标记的请求字只能由控制协议写入；它不要求片段内值恒定，而是与独立轮询
    // 一样允许延迟到下个有界片段。其余缓存读取仍须通过完整的别名证明。
    return true;
  }
  if (!load.isSimple()) {
    return false;
  }
  if (load.getMetadata(llvm::LLVMContext::MD_invariant_load) != nullptr) {
    return true;
  }
  if (region.has_other_writes) {
    return false;
  }
  const auto location = llvm::MemoryLocation::get(&load);
  return std::ranges::all_of(region.stores,
                             [&](const auto* store) {
                               return IsGuardLoadPreserved(load, location, *store, expected,
                                                           aliases);
                             }) &&
         std::ranges::none_of(region.writing_calls, [&](const auto* call) {
           return llvm::isModSet(aliases.getModRefInfo(call, location));
         });
}

bool CanCopyStableGuardLoad(llvm::LoadInst& load,
                            const BoundedRegion& region,
                            llvm::AAResults& aliases) {
  return CanCopyGuardLoad(load, region, nullptr, aliases, GuardLoadMode::Stable);
}

template <class LoadPredicate>
bool CanCopyCondition(llvm::Value* value,
                      const llvm::Loop& loop,
                      llvm::SmallPtrSetImpl<llvm::Value*>& copied,
                      const llvm::DenseMap<const llvm::Value*, llvm::Value*>& projections,
                      const LoadPredicate& can_copy_load) {
  if (copied.contains(value)) {
    return true;
  }
  auto* instruction = llvm::dyn_cast<llvm::Instruction>(value);
  if (instruction == nullptr || !loop.contains(instruction)) {
    return true;
  }
  if (const auto projected = projections.find(value); projected != projections.end()) {
    return CanCopyCondition(projected->second, loop, copied, projections, can_copy_load);
  }
  if (auto* load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
    if (!can_copy_load(*load)) {
      return false;
    }
  } else if (!IsPollConditionInstruction(*instruction)) {
    return false;
  }
  if (!std::ranges::all_of(instruction->operands(), [&](const auto& operand) {
        return CanCopyCondition(operand.get(), loop, copied, projections, can_copy_load);
      })) {
    return false;
  }
  copied.insert(value);
  return true;
}

bool HasSuccessfulDominance(llvm::BasicBlock* before,
                            llvm::BasicBlock* after,
                            const llvm::Loop& loop,
                            const llvm::SmallPtrSetImpl<llvm::BasicBlock*>& blocks,
                            const llvm::DominatorTree& dominators) {
  if (dominators.dominates(before, after)) {
    return true;
  }
  llvm::SmallPtrSet<llvm::BasicBlock*, kInlinePollBlocks> visited;
  llvm::SmallVector<llvm::BasicBlock*, kInlinePollBlocks> pending{after};
  while (!pending.empty()) {
    auto* block = pending.pop_back_val();
    if (block == before || !blocks.contains(block) || !visited.insert(block).second) {
      continue;
    }
    if (block == loop.getHeader()) {
      return false;
    }
    pending.append(llvm::pred_begin(block), llvm::pred_end(block));
  }
  return true;
}

void ProjectStableHeaderLoads(const llvm::Loop& loop,
                              BoundedRegion& region,
                              llvm::AAResults& aliases) {
  llvm::DenseMap<std::pair<llvm::Value*, llvm::Type*>, llvm::LoadInst*> header_loads;
  for (auto& instruction : *loop.getHeader()) {
    auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load != nullptr && CanCopyStableGuardLoad(*load, region, aliases)) {
      header_loads.try_emplace({load->getPointerOperand(), load->getType()}, load);
    }
  }
  // 冷绑定可改写数组长度；成功片段无此写入时，同轮重读可投影到 header 的读值。
  // 只匹配 header 内的读取，不能拿进入循环前可能已被慢路改写的旧快照作证明。
  for (auto* block : region.blocks) {
    for (auto& instruction : *block) {
      auto* load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (load == nullptr || !load->isSimple()) {
        continue;
      }
      const auto found = header_loads.find({load->getPointerOperand(), load->getType()});
      if (found != header_loads.end() && found->second != load) {
        region.projections.try_emplace(load, found->second);
      }
    }
  }
}

llvm::LoadInst* ArrayLengthLoad(llvm::Value* value) {
  auto* widened = llvm::dyn_cast<llvm::ZExtInst>(value);
  if (widened == nullptr) {
    return nullptr;
  }
  return llvm::dyn_cast<llvm::LoadInst>(widened->getOperand(0));
}

void CollectHeaderConditionReads(llvm::Loop& loop,
                                 const BoundedRegion& region,
                                 llvm::AAResults& aliases,
                                 llvm::SmallPtrSetImpl<llvm::Value*>& copied) {
  // 轮询慢路可能改写长度。必须由成功片段的别名证明保护入口重新读取。
  const bool has_guards = !region.guards.empty();
  for (auto& instruction : *loop.getHeader()) {
    auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(&instruction);
    if (comparison == nullptr) {
      continue;
    }
    for (auto* operand : comparison->operand_values()) {
      if (!has_guards) {
        auto* length = ArrayLengthLoad(operand);
        if (length == nullptr || ArrayLengthOwner(*length) == nullptr) {
          continue;
        }
      }
      CanCopyCondition(operand, loop, copied, region.projections,
                       [&](auto& load) { return CanCopyStableGuardLoad(load, region, aliases); });
    }
  }
}

bool CanMoveGuards(llvm::Loop& loop,
                   BoundedRegion& region,
                   llvm::AAResults& aliases,
                   llvm::DominatorTree& dominators,
                   llvm::SmallPtrSetImpl<llvm::Value*>& copied) {
  CollectGuardWrites(region);
  ProjectStableHeaderLoads(loop, region, aliases);
  auto& guards = region.guards;
  // 冷查找可在后续参数检查前重新汇入；完整 CFG 的支配关系会包含这条已排除的边。
  // 按成功片段的支配关系排序，互不支配的条件分支仍不能合并为入口守卫链。
  const llvm::SmallPtrSet<llvm::BasicBlock*, kInlinePollBlocks> blocks(region.blocks.begin(),
                                                                       region.blocks.end());
  const auto dominates = [&](const auto& left, const auto& right) {
    return HasSuccessfulDominance(left.branch->getParent(), right.branch->getParent(), loop, blocks,
                                  dominators);
  };
  for (std::size_t index = 1; index < guards.size(); ++index) {
    for (auto position = index; position != 0; --position) {
      auto& previous = guards[position - 1];
      auto& current = guards[position];
      if (dominates(previous, current)) {
        break;
      }
      if (!dominates(current, previous)) {
        return false;
      }
      std::swap(previous, current);
    }
  }
  GuardEqualities equalities;
  for (const auto& guard : guards) {
    CollectGuardEqualities(guard.branch->getCondition(), guard.ready_edge == 0, equalities);
  }
  if (!std::ranges::all_of(guards, [&](const auto& guard) {
        const auto mode = guard.guarded_poll ? GuardLoadMode::BoundedPoll : GuardLoadMode::Stable;
        return CanCopyCondition(
            guard.branch->getCondition(), loop, copied, region.projections, [&](auto& load) {
              return CanCopyGuardLoad(load, region, equalities.lookup(&load), aliases, mode);
            });
      })) {
    return false;
  }
  CollectHeaderConditionReads(loop, region, aliases, copied);
  return true;
}

llvm::Value* CopyPollCondition(
    llvm::Value* value,
    const llvm::Loop& loop,
    llvm::Instruction* before,
    llvm::ValueToValueMapTy& copied,
    const llvm::DenseMap<const llvm::Value*, llvm::Value*>& projections) {
  auto* instruction = llvm::dyn_cast<llvm::Instruction>(value);
  if (instruction == nullptr || !loop.contains(instruction)) {
    return value;
  }
  if (const auto found = copied.find(value); found != copied.end()) {
    return found->second;
  }
  if (const auto projected = projections.find(value); projected != projections.end()) {
    auto* replacement = CopyPollCondition(projected->second, loop, before, copied, projections);
    copied.insert({value, replacement});
    return replacement;
  }
  auto* clone = instruction->clone();
  for (unsigned index = 0; index < instruction->getNumOperands(); ++index) {
    clone->setOperand(index, CopyPollCondition(instruction->getOperand(index), loop, before, copied,
                                               projections));
  }
  clone->insertBefore(before->getIterator());
  copied.insert({value, clone});
  return clone;
}

void ErasePollCondition(llvm::Value* value) {
  auto* instruction = llvm::dyn_cast<llvm::Instruction>(value);
  if (instruction == nullptr || !instruction->use_empty() ||
      !IsPollConditionInstruction(*instruction)) {
    return;
  }
  llvm::SmallVector<llvm::WeakTrackingVH> operands(instruction->operand_values());
  instruction->eraseFromParent();
  for (const auto& operand : operands) {
    if (operand != nullptr) {
      ErasePollCondition(operand);
    }
  }
}

llvm::Value* BoundedDistance(llvm::IRBuilder<>& builder,
                             const CountedLoop& counted,
                             llvm::Value* start,
                             llvm::Value* bound,
                             std::uint64_t limit) {
  auto* distance =
      counted.direction == 1 ? builder.CreateSub(bound, start) : builder.CreateSub(start, bound);
  return builder.CreateICmpULE(distance, builder.getInt64(limit));
}

llvm::Value* BoundedTripCount(llvm::Loop& loop,
                              llvm::ScalarEvolution& evolution,
                              const std::optional<CountedLoop>& counted,
                              std::uint64_t limit) {
  auto* preheader = loop.getLoopPreheader();
  if (preheader == nullptr) {
    return nullptr;
  }
  llvm::IRBuilder<> guard(preheader->getTerminator());
  const auto maximum = evolution.getSmallConstantMaxTripCount(&loop);
  if (maximum != 0 && maximum <= limit) {
    return guard.getTrue();
  }
  if (!counted || !loop.isLoopInvariant(counted->bound)) {
    // 循环旋转和首轮剥离会把比较化简为 next == bound。只使用 SCEV 已证明的
    // 回边次数上界；算术失败可更早退出。比较 backedges < limit 避免加一回绕。
    const auto* backedges = evolution.getSymbolicMaxBackedgeTakenCount(&loop);
    if (const auto* maximum_backedges = llvm::dyn_cast<llvm::SCEVConstant>(backedges);
        maximum_backedges != nullptr && maximum_backedges->getAPInt().getLimitedValue() >= limit) {
      // 已知过大的上界不生成恒 false 副本，也不消费原轮询标记；后续范围收窄
      // 或退出条件化简后仍可重新证明，避免无效的早期版本化封死真正热循环。
      return nullptr;
    }
    llvm::SCEVExpander expander(evolution, "poll.trip");
    if (llvm::isa<llvm::SCEVCouldNotCompute>(backedges) ||
        !expander.isSafeToExpandAt(backedges, preheader->getTerminator())) {
      return nullptr;
    }
    auto* count =
        expander.expandCodeFor(backedges, backedges->getType(), preheader->getTerminator());
    return guard.CreateICmpULT(count, llvm::ConstantInt::get(count->getType(), limit));
  }
  auto* start = counted->index->getIncomingValueForBlock(preheader);
  return BoundedDistance(guard, *counted, start, counted->bound, limit);
}

void FoldReadyBranch(llvm::CondBrInst& branch, unsigned ready_edge) {
  auto* condition = branch.getCondition();
  auto* ready = branch.getSuccessor(ready_edge);
  // 克隆循环也向共享恢复出口的 PHI 增加了输入；删除失败边时同步退休该输入。
  branch.getSuccessor(1 - ready_edge)->removePredecessor(branch.getParent());
  llvm::UncondBrInst::Create(ready, branch.getIterator());
  branch.eraseFromParent();
  ErasePollCondition(condition);
}

void RemoveBoundedPolls(std::span<const BoundedPoll> polls, const llvm::ValueToValueMapTy& mapped) {
  for (const auto& poll : polls) {
    // 原循环保留安全点，但不再作为下一轮优化的复制候选。
    poll.branch->setMetadata(kNativeBoundedPollMetadata, nullptr);
    auto* cloned = llvm::cast<llvm::CondBrInst>(mapped.lookup(poll.branch));
    FoldReadyBranch(*cloned, poll.ready_edge);
  }
}

llvm::Value* WithoutPendingPolls(llvm::Loop& loop,
                                 llvm::Value* bounded,
                                 const BoundedRegion& region,
                                 llvm::Instruction* before,
                                 llvm::ValueToValueMapTy& conditions) {
  llvm::IRBuilder<> guard(before);
  for (const auto& poll : region.polls) {
    auto* condition = CopyPollCondition(poll.branch->getCondition(), loop, before, conditions,
                                        region.projections);
    auto* ready = poll.ready_edge == 0 ? condition : guard.CreateNot(condition);
    bounded = guard.CreateAnd(bounded, ready);
  }
  return bounded;
}

void VersionBoundedLoop(llvm::Loop& loop, llvm::Value* bounded, const BoundedRegion& region) {
  auto* preheader = loop.getLoopPreheader();
  auto* terminator = preheader->getTerminator();
  llvm::ValueToValueMapTy conditions;
  bounded = WithoutPendingPolls(loop, bounded, region, terminator, conditions);
  llvm::ValueToValueMapTy mapped;
  VersionLoop(loop, *bounded, mapped, ".bounded");
  RemoveBoundedPolls(region.polls, mapped);
}

bool IsSameProjectedValue(llvm::Value* left, llvm::Value* right, const BoundedRegion& region) {
  if (const auto found = region.projections.find(left); found != region.projections.end()) {
    return IsSameProjectedValue(found->second, right, region);
  }
  if (const auto found = region.projections.find(right); found != region.projections.end()) {
    return IsSameProjectedValue(left, found->second, region);
  }
  if (left == right) {
    return true;
  }
  const auto* left_cast = llvm::dyn_cast<llvm::CastInst>(left);
  const auto* right_cast = llvm::dyn_cast<llvm::CastInst>(right);
  return left_cast != nullptr && right_cast != nullptr &&
         left_cast->getOpcode() == right_cast->getOpcode() &&
         left_cast->getType() == right_cast->getType() &&
         IsSameProjectedValue(left_cast->getOperand(0), right_cast->getOperand(0), region);
}

std::optional<unsigned> RecheckedHeaderEdge(llvm::CondBrInst& branch,
                                            const CountedLoop& counted,
                                            const BoundedRegion& region) {
  auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(branch.getCondition());
  if (comparison == nullptr) {
    return std::nullopt;
  }
  std::array<llvm::Value*, 2> operands{};
  for (unsigned index = 0; index < operands.size(); ++index) {
    for (auto* candidate : counted.comparison->operand_values()) {
      if (IsSameProjectedValue(comparison->getOperand(index), candidate, region)) {
        operands[index] = candidate;
        break;
      }
    }
    if (operands[index] == nullptr) {
      return std::nullopt;
    }
  }
  const auto predicate = EffectivePredicate(*comparison);
  const auto implied = llvm::isImpliedCondition(
      counted.condition->getCondition(), predicate, operands[0], operands[1],
      branch.getModule()->getDataLayout(), counted.exit_edge == 1);
  return implied ? std::optional<unsigned>(*implied ? 0U : 1U) : std::nullopt;
}

using RecheckedBounds = llvm::DenseMap<llvm::CondBrInst*, unsigned>;

using StridedBoundsMap = llvm::DenseMap<llvm::CondBrInst*, StridedBounds>;

enum class ChunkBound : std::uint8_t { Counted, ArrayIndex };

struct StripMinePlan final {
  CountedLoop counted;
  RecheckedBounds rechecked;
  llvm::LoadInst* array_length = nullptr;
  StridedBoundsMap strided_bounds;
  llvm::LoadInst* leading_array_length = nullptr;
  llvm::Value* index_addend = nullptr;
  ChunkBound bound_kind = ChunkBound::Counted;
};

struct ArrayIndexCheck final {
  llvm::LoadInst* length;
  const llvm::Value* owner;
  unsigned ready_edge;
};

std::optional<ArrayIndexCheck> MatchArrayIndexCheck(llvm::CondBrInst& branch,
                                                    const llvm::Loop& loop,
                                                    const llvm::PHINode& index) {
  auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(branch.getCondition());
  if (comparison == nullptr || comparison->getOperand(0) != &index) {
    return std::nullopt;
  }
  const auto predicate = comparison->getPredicate();
  if (predicate != llvm::CmpInst::ICMP_ULT && predicate != llvm::CmpInst::ICMP_UGE) {
    return std::nullopt;
  }
  auto* length = ArrayLengthLoad(comparison->getOperand(1));
  if (length == nullptr || !loop.contains(length)) {
    return std::nullopt;
  }
  const auto* owner = ArrayLengthOwner(*length);
  if (owner == nullptr) {
    return std::nullopt;
  }
  return ArrayIndexCheck{
      .length = length,
      .owner = owner,
      .ready_edge = static_cast<unsigned>(predicate == llvm::CmpInst::ICMP_UGE),
  };
}

void FindLeadingIndexAddition(StripMinePlan& plan,
                              llvm::CondBrInst& branch,
                              const BoundedRegion& region,
                              llvm::AAResults& aliases) {
  const auto& counted = plan.counted;
  const auto& loop = *counted.loop;
  auto* condition = branch.getCondition();
  llvm::Value* inverted = nullptr;
  const auto failure_edge = static_cast<unsigned>(llvm::PatternMatch::match(
      condition, llvm::PatternMatch::m_Not(llvm::PatternMatch::m_Value(inverted))));
  const auto* flag =
      llvm::dyn_cast<llvm::ExtractValueInst>(inverted != nullptr ? inverted : condition);
  if (flag == nullptr || flag->getNumIndices() != 1 || flag->getIndices().front() != 1 ||
      loop.contains(branch.getSuccessor(failure_edge)) ||
      !loop.contains(branch.getSuccessor(1 - failure_edge))) {
    return;
  }
  const auto* addition = llvm::dyn_cast<llvm::WithOverflowInst>(flag->getAggregateOperand());
  if (addition == nullptr || addition->getIntrinsicID() != llvm::Intrinsic::sadd_with_overflow) {
    return;
  }
  auto* left = addition->getArgOperand(0);
  auto* right = addition->getArgOperand(1);
  if (right == counted.index) {
    std::swap(left, right);
  }
  if (left != counted.index) {
    return;
  }
  if (!loop.isLoopInvariant(right)) {
    auto* load = llvm::dyn_cast<llvm::LoadInst>(right);
    if (load == nullptr || !loop.isLoopInvariant(load->getPointerOperand()) ||
        !CanCopyStableGuardLoad(*load, region, aliases)) {
      return;
    }
  }
  plan.index_addend = right;
  plan.rechecked.try_emplace(&branch, 1 - failure_edge);
}

void FindLeadingChunkChecks(StripMinePlan& plan,
                            const BoundedRegion& region,
                            llvm::AAResults& aliases) {
  const auto& counted = plan.counted;
  const auto& loop = *counted.loop;
  const auto* header = loop.getHeader();
  auto* block = counted.condition->getSuccessor(1 - counted.exit_edge);
  llvm::SmallPtrSet<llvm::BasicBlock*, kInlinePollBlocks> visited;
  while (block != header && loop.contains(block) && visited.insert(block).second) {
    if (!llvm::isGuaranteedToTransferExecutionToSuccessor(block)) {
      return;
    }
    auto* branch = llvm::dyn_cast<llvm::CondBrInst>(block->getTerminator());
    if (branch == nullptr) {
      block = block->getSingleSuccessor();
      if (block == nullptr) {
        return;
      }
      continue;
    }
    if (const auto checked = plan.rechecked.find(branch); checked != plan.rechecked.end()) {
      block = branch->getSuccessor(checked->second);
      continue;
    }
    if (const auto ready = FindReadyPollEdge(*branch)) {
      block = branch->getSuccessor(*ready);
      continue;
    }
    const auto access = MatchArrayIndexCheck(*branch, loop, *counted.index);
    if (!access) {
      if (region.guards.empty()) {
        FindLeadingIndexAddition(plan, *branch, region, aliases);
      }
      return;
    }
    if (plan.leading_array_length != nullptr ||
        loop.contains(branch->getSuccessor(1 - access->ready_edge))) {
      return;
    }
    // 计数、轮询和前置边界均已通过时，非空片段必定执行这次读取。长度和地址
    // 的所有读取还需通过别名证明，才能在本片段内共享，即使全局槽后来被重新赋值。
    llvm::SmallPtrSet<llvm::Value*, kInlineGuardValues> copied;
    if (CanCopyCondition(access->length, loop, copied, region.projections, [&](auto& load) {
          return CanCopyStableGuardLoad(load, region, aliases);
        })) {
      plan.leading_array_length = access->length;
      plan.rechecked.try_emplace(branch, access->ready_edge);
      block = branch->getSuccessor(access->ready_edge);
      continue;
    }
    return;
  }
}

void FindRecheckedBounds(StripMinePlan& plan,
                         const BoundedRegion& region,
                         llvm::AAResults& aliases,
                         llvm::AssumptionCache& assumptions,
                         llvm::DominatorTree& dominators) {
  const auto& counted = plan.counted;
  auto* snapshot = ArrayLengthLoad(counted.bound);
  const auto& loop = *counted.loop;
  const auto* owner = counted.direction == 1 && snapshot != nullptr &&
                              loop.isLoopInvariant(snapshot) &&
                              loop.isLoopInvariant(snapshot->getPointerOperand())
                          ? ArrayLengthOwner(*snapshot)
                          : nullptr;
  for (auto* block : region.blocks) {
    auto* branch = llvm::dyn_cast<llvm::CondBrInst>(block->getTerminator());
    if (branch == nullptr || branch == counted.condition) {
      continue;
    }
    auto ready = RecheckedHeaderEdge(*branch, counted, region);
    if (!ready && owner != nullptr) {
      const auto access = MatchArrayIndexCheck(*branch, loop, *counted.index);
      if (access && access->owner == owner &&
          CanCopyStableGuardLoad(*access->length, region, aliases)) {
        ready = access->ready_edge;
        plan.array_length = snapshot;
      }
    }
    if (ready) {
      plan.rechecked.try_emplace(branch, *ready);
    } else if (counted.direction == 1) {
      if (const auto strided =
              AnalyzeStridedBounds(*branch, *counted.index, loop, assumptions, dominators)) {
        plan.strided_bounds.try_emplace(branch, *strided);
        plan.rechecked.try_emplace(branch, strided->ready_edge);
      }
    }
  }
  if (counted.direction == 1) {
    FindLeadingChunkChecks(plan, region, aliases);
  }
}

bool CanRepeatLoopHeader(const llvm::BasicBlock& header) {
  // 分块边界会重新执行循环条件；条件前不得有可观察的写入或调用。
  return std::ranges::none_of(header, [](const auto& instruction) {
    return !instruction.isTerminator() && instruction.mayHaveSideEffects() &&
           instruction.getMetadata(kNativeRootClearMetadata) == nullptr;
  });
}

std::optional<StripMinePlan> PlanStripMining(const CountedLoop& counted,
                                             const BoundedRegion& region,
                                             llvm::AAResults& aliases,
                                             llvm::AssumptionCache& assumptions,
                                             llvm::DominatorTree& dominators) {
  const auto& loop = *counted.loop;
  const auto* header = loop.getHeader();
  if (counted.condition->getParent() != header || !CanRepeatLoopHeader(*header)) {
    return std::nullopt;
  }
  StripMinePlan plan{
      .counted = counted,
      .rechecked = RecheckedBounds{},
      .strided_bounds = StridedBoundsMap{},
  };
  FindRecheckedBounds(plan, region, aliases, assumptions, dominators);
  const auto& guards = region.guards;
  if (guards.empty()) {
    return plan;
  }
  llvm::DenseMap<llvm::BasicBlock*, llvm::BasicBlock*> ready_successors;
  for (const auto& poll : region.polls) {
    ready_successors.insert({poll.branch->getParent(), poll.branch->getSuccessor(poll.ready_edge)});
  }
  for (const auto& guard : guards) {
    ready_successors.insert(
        {guard.branch->getParent(), guard.branch->getSuccessor(guard.ready_edge)});
  }
  for (const auto& [branch, edge] : plan.rechecked) {
    ready_successors.try_emplace(branch->getParent(), branch->getSuccessor(edge));
  }
  // 守卫已按成功路径的支配关系排序。每次非空迭代必须到达最后一级守卫，
  // 不能越过可跳过它的分支、break 或 return 提前解引用本轮不使用的参数。
  const auto* last_guard = guards.back().branch->getParent();
  llvm::SmallVector<llvm::BasicBlock*, kInlinePollBlocks> pending{
      counted.condition->getSuccessor(1 - counted.exit_edge),
  };
  llvm::SmallPtrSet<llvm::BasicBlock*, kInlinePollBlocks> visited;
  while (!pending.empty()) {
    auto* block = pending.pop_back_val();
    if (block == last_guard) {
      continue;
    }
    if (block == header || !loop.contains(block)) {
      return std::nullopt;
    }
    if (!visited.insert(block).second) {
      continue;
    }
    if (auto* ready = ready_successors.lookup(block)) {
      pending.push_back(ready);
    } else {
      pending.append(llvm::succ_begin(block), llvm::succ_end(block));
    }
  }
  return plan;
}

std::optional<StripMinePlan> PlanArrayIndexChunks(
    llvm::Loop& loop,
    const llvm::SmallPtrSetImpl<llvm::Value*>& stable) {
  auto* header = loop.getHeader();
  auto* branch = llvm::dyn_cast<llvm::CondBrInst>(header->getTerminator());
  if (branch == nullptr || !loop.isLoopSimplifyForm() || !CanRepeatLoopHeader(*header)) {
    return std::nullopt;
  }
  auto* comparison = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
  auto* index =
      comparison == nullptr ? nullptr : llvm::dyn_cast<llvm::PHINode>(comparison->getOperand(0));
  if (index == nullptr || index->getParent() != header ||
      !index->getType()->isIntegerTy(kIntegerBits)) {
    return std::nullopt;
  }
  auto* length = comparison->getOperand(1);
  const auto access = MatchArrayIndexCheck(*branch, loop, *index);
  if (!access || !stable.contains(length) ||
      !loop.contains(branch->getSuccessor(access->ready_edge)) ||
      loop.contains(branch->getSuccessor(1 - access->ready_edge))) {
    return std::nullopt;
  }
  // 成功边把索引限制在 uint32 数组范围内，int64 单位步进不会溢出。
  const auto step = MatchIndexStep(loop, *index);
  if (!step) {
    return std::nullopt;
  }
  StripMinePlan plan{
      .counted =
          {
              .loop = &loop,
              .index = index,
              .bound = length,
              .comparison = comparison,
              .condition = branch,
              .exit_edge = 1 - access->ready_edge,
              .increment = step->increment,
              .step = step->checked,
              .direction = step->direction,
          },
      .rechecked = RecheckedBounds{},
      .strided_bounds = StridedBoundsMap{},
      .bound_kind = ChunkBound::ArrayIndex,
  };
  if (const auto& checked = step->checked) {
    plan.rechecked.try_emplace(
        checked->branch, static_cast<unsigned>(checked->branch->getSuccessor(1) == checked->ready));
  }
  return plan;
}

struct BoundedLoopValues final {
  llvm::ValueToValueMapTy instructions;
  llvm::ValueToValueMapTy conditions;
};

enum class ChunkSchedule : std::uint8_t { Counted, ArrayScan, LatchCounted };

void BindChunkState(llvm::Loop& loop,
                    llvm::BasicBlock& outer,
                    BoundedLoopValues& values,
                    llvm::BasicBlock& exit,
                    ChunkSchedule schedule) {
  auto* header = loop.getHeader();
  auto* preheader = loop.getLoopPreheader();
  auto* latch = loop.getLoopLatch();
  auto& mapped = values.instructions;
  auto* fast_latch = llvm::cast<llvm::BasicBlock>(mapped.lookup(latch));
  llvm::IRBuilder<> builder(&outer);
  // 数据决定终点的扫描先执行原始检查。首项即命中时不需要计算片段边界，
  // 只有走过第一次回边才开始分块，轮询或失败仍使用原始控制流。
  const auto first_in_header = schedule == ChunkSchedule::ArrayScan;
  for (auto& phi : header->phis()) {
    auto* state = builder.CreatePHI(phi.getType(), 3, phi.getName() + ".chunk");
    if (!first_in_header) {
      state->addIncoming(phi.getIncomingValueForBlock(preheader), preheader);
    }
    state->addIncoming(phi.getIncomingValueForBlock(latch), latch);
    auto* cloned = llvm::cast<llvm::PHINode>(mapped.lookup(&phi));
    auto* fast_value = schedule == ChunkSchedule::LatchCounted
                           ? cloned->getIncomingValueForBlock(fast_latch)
                           : cloned;
    state->addIncoming(fast_value, &exit);
    values.conditions.insert({&phi, state});
    phi.removeIncomingValue(latch, false);
    if (!first_in_header) {
      phi.removeIncomingValue(preheader, false);
    }
    phi.addIncoming(state, &outer);
    const auto cloned_initial = static_cast<unsigned>(cloned->getBasicBlockIndex(preheader));
    cloned->setIncomingBlock(cloned_initial, &outer);
    cloned->setIncomingValue(cloned_initial, state);
  }
  if (!first_in_header) {
    preheader->getTerminator()->replaceSuccessorWith(header, &outer);
  }
  latch->getTerminator()->replaceSuccessorWith(header, &outer);
}

void ReplaceBoundedGuardInputs(const llvm::Loop& loop,
                               const BoundedRegion& region,
                               BoundedLoopValues& values) {
  auto& mapped = values.instructions;
  auto& conditions = values.conditions;
  // 每级守卫保留原短路顺序，只有长度匹配后才读取数组元素。成功片段复用
  // 已证明稳定的地址和标签；任一不匹配从本轮原状态进入完整 binder 路径。
  for (const auto& [original, projected] : region.projections) {
    if (llvm::isa<llvm::LoadInst>(original)) {
      if (const auto found = conditions.find(projected); found != conditions.end()) {
        conditions.insert({original, found->second});
      }
    }
  }
  for (const auto& [original, moved] : conditions) {
    const auto* instruction = llvm::dyn_cast<llvm::Instruction>(original);
    if (instruction == nullptr ||
        (llvm::isa<llvm::PHINode>(instruction) && !region.projections.contains(original)) ||
        !loop.contains(instruction)) {
      continue;
    }
    if (auto* cloned = llvm::dyn_cast_or_null<llvm::Instruction>(mapped.lookup(original))) {
      cloned->replaceAllUsesWith(moved);
      if (const auto* load = llvm::dyn_cast<llvm::LoadInst>(cloned);
          load != nullptr && load->isAtomic()) {
        // 已移到片段入口的请求观察不能只替换其结果；原子 load 不会被普通 DCE 删除。
        cloned->eraseFromParent();
      }
    }
  }
}

llvm::CondBrInst* InsertChunkGuard(llvm::CondBrInst& entry, llvm::StringRef name) {
  auto* fast = entry.getSuccessor(0);
  auto* generic = entry.getSuccessor(1);
  auto* check = llvm::BasicBlock::Create(fast->getContext(), name, fast->getParent(), fast);
  auto* branch = llvm::CondBrInst::Create(entry.getCondition(), fast, generic, check);
  auto* origin = entry.getParent();
  for (auto& phi : fast->phis()) {
    phi.replaceIncomingBlockWith(origin, check);
  }
  for (auto& phi : generic->phis()) {
    phi.addIncoming(phi.getIncomingValueForBlock(origin), check);
  }
  entry.setSuccessor(0, check);
  return branch;
}

void GuardBoundedLoop(llvm::Loop& loop,
                      const BoundedRegion& region,
                      BoundedLoopValues& values,
                      llvm::CondBrInst& entry) {
  auto* branch = &entry;
  for (const auto& guard : region.guards) {
    branch = InsertChunkGuard(*branch, "poll.chunk.guard");
    auto* condition = CopyPollCondition(guard.branch->getCondition(), loop, branch,
                                        values.conditions, region.projections);
    if (guard.ready_edge != 0) {
      condition = llvm::IRBuilder<>(branch).CreateNot(condition);
    }
    branch->setCondition(condition);
  }
  RemoveBoundedPolls(region.guards, values.instructions);
}

llvm::CondBrInst* GuardChunkInputs(const StripMinePlan& plan,
                                   const BoundedRegion& region,
                                   BoundedLoopValues& values,
                                   llvm::Value* bound,
                                   llvm::CondBrInst& entry) {
  auto* branch = &entry;
  const auto& loop = *plan.counted.loop;
  if (auto* length = plan.leading_array_length) {
    branch = InsertChunkGuard(*branch, "poll.chunk.array");
    auto* current = CopyPollCondition(length, loop, branch, values.conditions, region.projections);
    llvm::IRBuilder<> guard(branch);
    branch->setCondition(guard.CreateICmpULE(bound, guard.CreateZExt(current, bound->getType())));
  }
  if (auto* offset = plan.index_addend) {
    branch = InsertChunkGuard(*branch, "poll.chunk.add");
    auto* addend = CopyPollCondition(offset, loop, branch, values.conditions, region.projections);
    llvm::IRBuilder<> guard(branch);
    // 片段索引非负且递增，最后一项的和不溢出就能证明每一项。
    auto* room = guard.CreateSub(guard.getInt64(std::numeric_limits<std::int64_t>::max()),
                                 guard.CreateSub(bound, guard.getInt64(1)));
    branch->setCondition(guard.CreateICmpSLE(addend, room));
  }
  return branch;
}

void RemoveRecheckedBounds(const RecheckedBounds& checks, const llvm::ValueToValueMapTy& mapped) {
  for (const auto& [branch, ready_edge] : checks) {
    auto* cloned = llvm::dyn_cast_or_null<llvm::CondBrInst>(mapped.lookup(branch));
    if (cloned == nullptr || cloned->getSuccessor(0) == cloned->getSuccessor(1)) {
      continue;
    }
    FoldReadyBranch(*cloned, ready_edge);
  }
}

llvm::Value* GuardStridedBounds(const StripMinePlan& plan,
                                const BoundedRegion& region,
                                llvm::Value* bound,
                                llvm::UncondBrInst* placeholder,
                                llvm::Value* more) {
  const auto& counted = plan.counted;
  auto& loop = *counted.loop;
  auto* outer = placeholder->getParent();
  llvm::IRBuilder<> guard(placeholder);
  auto* last = guard.CreateSub(bound, guard.getInt64(1));
  for (const auto& [checked, proof] : plan.strided_bounds) {
    llvm::ValueToValueMapTy at_last;
    at_last[counted.index] = last;
    auto* condition_at_last =
        CopyPollCondition(checked->getCondition(), loop, placeholder, at_last, region.projections);
    for (const auto& [original, copied] : at_last) {
      if (copied != original) {
        llvm::Value* projected_value = copied;
        if (auto* projected = llvm::dyn_cast<llvm::Instruction>(projected_value);
            projected != nullptr && projected->getParent() == outer) {
          projected->dropPoisonGeneratingFlags();
        }
      }
    }
    guard.SetInsertPoint(placeholder);
    if (proof.ready_edge != 0) {
      condition_at_last = guard.CreateNot(condition_at_last);
    }
    // uint32 长度域同时限制乘法的最大索引，不能让地址偏移回绕后误通过上界。
    auto* no_wrap = guard.CreateICmpULE(
        last, guard.getInt64(std::numeric_limits<std::uint32_t>::max() / proof.stride));
    more = guard.CreateAnd(more, guard.CreateAnd(no_wrap, condition_at_last));
  }
  return more;
}

void StripMineBoundedLoop(const StripMinePlan& plan,
                          const BoundedRegion& region,
                          std::uint64_t limit) {
  const auto& counted = plan.counted;
  auto& loop = *counted.loop;
  auto* header = loop.getHeader();
  auto* function = header->getParent();
  auto& context = header->getContext();
  auto* outer = llvm::BasicBlock::Create(context, "poll.chunk", function, header);
  auto* exit = llvm::BasicBlock::Create(context, "poll.chunk.exit", function);
  BoundedLoopValues values;
  auto& mapped = values.instructions;
  auto& conditions = values.conditions;
  CloneLoopBody(loop, mapped, ".bounded");
  const auto array_index = plan.bound_kind == ChunkBound::ArrayIndex;
  BindChunkState(loop, *outer, values, *exit,
                 array_index ? ChunkSchedule::ArrayScan : ChunkSchedule::Counted);
  auto* fast = llvm::cast<llvm::BasicBlock>(mapped.lookup(header));
  llvm::IRBuilder<> guard(outer);
  auto* start = static_cast<llvm::Value*>(conditions.lookup(counted.index));
  auto* placeholder = guard.CreateBr(header);
  auto* source_bound =
      CopyPollCondition(counted.bound, loop, placeholder, conditions, region.projections);
  guard.SetInsertPoint(placeholder);
  // 数组片段包括边缘元素，下一次越界访问从普通循环进入原有失败出口。
  auto* full_bound = array_index && counted.direction == -1
                         ? llvm::ConstantInt::getSigned(guard.getInt64Ty(), -1)
                         : source_bound;
  auto* clipped = counted.direction == 1 ? guard.CreateAdd(start, guard.getInt64(limit))
                                         : guard.CreateSub(start, guard.getInt64(limit));
  auto* bound = array_index
                    ? guard.CreateBinaryIntrinsic(
                          counted.direction == 1 ? llvm::Intrinsic::umin : llvm::Intrinsic::smax,
                          full_bound, clipped)
                    : guard.CreateSelect(BoundedDistance(guard, counted, start, full_bound, limit),
                                         full_bound, clipped);
  auto* comparison = llvm::cast<llvm::ICmpInst>(mapped.lookup(counted.comparison));
  const auto bound_operand = counted.comparison->getOperand(0) == counted.index ? 1U : 0U;
  comparison->setOperand(bound_operand, bound);
  if (array_index && counted.direction == -1) {
    // 末段的排他下界是 -1，不能沿用索引与非负数组长度同号的证明。
    comparison->setSameSign(false);
    comparison->setPredicate(counted.exit_edge == 0 ? llvm::CmpInst::ICMP_SLE
                                                    : llvm::CmpInst::ICMP_SGT);
  }
  auto* condition = llvm::cast<llvm::CondBrInst>(mapped.lookup(counted.condition));
  auto* normal_exit = condition->getSuccessor(counted.exit_edge);
  normal_exit->removePredecessor(condition->getParent());
  condition->setSuccessor(counted.exit_edge, exit);
  llvm::IRBuilder<>(exit).CreateBr(outer);
  const auto predicate = counted.direction == 1 ? llvm::CmpInst::ICMP_SLT : llvm::CmpInst::ICMP_SGT;
  auto* more = array_index ? guard.CreateICmpULT(start, source_bound)
                           : guard.CreateICmp(predicate, start, full_bound);
  if (plan.leading_array_length != nullptr || plan.index_addend != nullptr ||
      !plan.strided_bounds.empty() || plan.array_length != nullptr) {
    more = guard.CreateAnd(more, guard.CreateICmpSGE(start, guard.getInt64(0)));
  }
  if (!plan.strided_bounds.empty()) {
    more = GuardStridedBounds(plan, region, bound, placeholder, more);
  }
  if (auto* snapshot = plan.array_length) {
    // 旧长度只用于计数。轮询可能改变数组，必须在每个片段入口重新读取当前长度。
    auto* length = guard.CreateAlignedLoad(snapshot->getType(), snapshot->getPointerOperand(),
                                           snapshot->getAlign());
    length->copyMetadata(*snapshot, {llvm::LLVMContext::MD_tbaa});
    more = guard.CreateAnd(more,
                           guard.CreateICmpULE(bound, guard.CreateZExt(length, bound->getType())));
  }
  auto* branch = guard.CreateCondBr(more, fast, header);
  placeholder->eraseFromParent();
  branch->setCondition(WithoutPendingPolls(loop, more, region, branch, conditions));
  RemoveBoundedPolls(region.polls, mapped);
  auto* inputs_ready = GuardChunkInputs(plan, region, values, bound, *branch);
  GuardBoundedLoop(loop, region, values, *inputs_ready);
  ReplaceBoundedGuardInputs(loop, region, values);
  RemoveRecheckedBounds(plan.rechecked, mapped);
}

unsigned FindLatchTripCount(llvm::Loop& loop, llvm::ScalarEvolution& evolution) {
  if (!loop.isLoopSimplifyForm()) {
    return 0;
  }
  const auto* latch = loop.getLoopLatch();
  const auto* branch = llvm::dyn_cast<llvm::CondBrInst>(latch->getTerminator());
  if (branch == nullptr || !loop.isLoopExiting(latch) ||
      branch->getMetadata(kNativeBoundedPollMetadata) != nullptr) {
    return 0;
  }
  // 只消费正常回边出口上的精确次数。失败可以提前离开，并保留各自的出口值。
  return evolution.getSmallConstantTripCount(&loop, latch);
}

void StripMineLatchCountedLoop(llvm::Loop& loop,
                               const BoundedRegion& region,
                               unsigned trips,
                               std::uint64_t limit) {
  auto* header = loop.getHeader();
  auto* preheader = loop.getLoopPreheader();
  auto* latch = loop.getLoopLatch();
  auto* function = header->getParent();
  auto& context = header->getContext();
  auto* outer = llvm::BasicBlock::Create(context, "poll.chunk", function, header);
  auto* exit = llvm::BasicBlock::Create(context, "poll.chunk.exit", function);
  BoundedLoopValues values;
  auto& mapped = values.instructions;
  CloneLoopBody(loop, mapped, ".bounded");
  BindChunkState(loop, *outer, values, *exit, ChunkSchedule::LatchCounted);
  auto* fast_latch = llvm::cast<llvm::BasicBlock>(mapped.lookup(latch));
  auto* fast = llvm::cast<llvm::BasicBlock>(mapped.lookup(header));
  auto* condition = llvm::cast<llvm::CondBrInst>(fast_latch->getTerminator());
  const auto exit_edge = condition->getSuccessor(0) == fast ? 1U : 0U;
  auto* normal_exit = condition->getSuccessor(exit_edge);

  llvm::IRBuilder<> guard(outer);
  auto* remaining = guard.CreatePHI(guard.getInt64Ty(), 3, "poll.remaining");
  remaining->addIncoming(guard.getInt64(trips), preheader);
  llvm::IRBuilder<> slow_step(latch->getTerminator());
  remaining->addIncoming(slow_step.CreateSub(remaining, slow_step.getInt64(1)), latch);
  auto* budget = guard.getInt64(limit);
  auto* final_chunk = guard.CreateICmpULE(remaining, budget);
  auto* size = guard.CreateSelect(final_chunk, remaining, budget);
  llvm::IRBuilder<> retry(exit);
  remaining->addIncoming(retry.CreateSub(remaining, budget), exit);
  retry.CreateCondBr(final_chunk, normal_exit, outer);
  for (auto& phi : normal_exit->phis()) {
    phi.replaceIncomingBlockWith(fast_latch, exit);
  }

  // 在内层只检查分块计数，最后一块从其末次迭代交付正常出口的 SSA 值。
  llvm::IRBuilder<> iteration(&*fast->getFirstInsertionPt());
  auto* left = iteration.CreatePHI(guard.getInt64Ty(), 2, "poll.chunk.remaining");
  left->addIncoming(size, outer);
  llvm::IRBuilder<> fast_step(condition);
  auto* next = fast_step.CreateSub(left, fast_step.getInt64(1));
  left->addIncoming(next, fast_latch);
  condition->setCondition(
      fast_step.CreateICmp(exit_edge == 0 ? llvm::CmpInst::ICMP_EQ : llvm::CmpInst::ICMP_NE, next,
                           fast_step.getInt64(0)));
  condition->setSuccessor(exit_edge, exit);
  auto* branch = guard.CreateCondBr(guard.getTrue(), fast, header);
  branch->setCondition(
      WithoutPendingPolls(loop, guard.getTrue(), region, branch, values.conditions));
  RemoveBoundedPolls(region.polls, mapped);
}

bool CanMovePolls(const llvm::Loop& loop, const BoundedRegion& region) {
  const auto& polls = region.polls;
  if (polls.empty() && std::ranges::none_of(region.guards, &BoundedPoll::guarded_poll)) {
    return false;
  }
  llvm::SmallPtrSet<llvm::Value*, kInlineGuardValues> copied;
  return std::ranges::all_of(polls, [&](const auto& poll) {
    return CanCopyCondition(poll.branch->getCondition(), loop, copied, region.projections,
                            [](const auto&) { return true; });
  });
}

bool HasArrayReductionCandidate(const llvm::Loop& loop, const BoundedRegion& region) {
  // 捕获变量在存储提升前还没有累加 PHI；先按逐项受查加法预留试算预算，
  // 后续归约阶段再证明完整形状，不能因生产阶段的物理表示不同而漏掉预算。
  return std::ranges::any_of(region.checked_additions, [&loop](const auto* call) {
    const auto arguments = call->args();
    const auto has_element = std::ranges::any_of(arguments, [](const auto& argument) {
      const llvm::Value* term = argument.get();
      if (const auto* reversed = llvm::dyn_cast<llvm::IntrinsicInst>(term);
          reversed != nullptr && reversed->getIntrinsicID() == llvm::Intrinsic::bswap) {
        term = reversed->getArgOperand(0);
      }
      const auto* element = llvm::dyn_cast<llvm::LoadInst>(term);
      return element != nullptr && element->isSimple() &&
             HasStorageTag(*element, MemoryRegion::Elements);
    });
    const auto has_accumulator = std::ranges::any_of(arguments, [&loop](const auto& argument) {
      const llvm::Value* value = argument.get();
      if (const auto* phi = llvm::dyn_cast<llvm::PHINode>(value)) {
        return phi->getParent() == loop.getHeader();
      }
      if (const auto* payload = llvm::dyn_cast<llvm::ExtractValueInst>(value);
          payload != nullptr && payload->getNumIndices() == 1 &&
          payload->getIndices().front() == 0) {
        value = payload->getAggregateOperand();
      }
      const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
      return load != nullptr && load->isSimple() &&
             HasStorageTag(*load, MemoryRegion::CaptureCellPayloads);
    });
    return has_element && has_accumulator;
  });
}

class BoundedPollPass : public llvm::PassInfoMixin<BoundedPollPass> {
  struct Plan final {
    llvm::Loop* loop;
    llvm::Value* bounded;
    BoundedRegion region;
    std::optional<StripMinePlan> strip_mine;
    unsigned latch_trips;
    std::uint64_t limit;
    void Apply() const {
      if (strip_mine) {
        StripMineBoundedLoop(*strip_mine, region, limit);
      } else if (latch_trips != 0) {
        StripMineLatchCountedLoop(*loop, region, latch_trips, limit);
      } else {
        VersionBoundedLoop(*loop, bounded, region);
      }
    }
  };

 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
    auto& dominators = analyses.getResult<llvm::DominatorTreeAnalysis>(function);
    auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(function);
    auto& aliases = analyses.getResult<llvm::AAManager>(function);
    auto& assumptions = analyses.getResult<llvm::AssumptionAnalysis>(function);
    std::vector<Plan> plans;
    llvm::SmallPtrSet<const llvm::BasicBlock*, kInlinePollBlocks> failures;
    FindGuardFailureBlocks(function, failures);
    for (auto* loop : loops.getLoopsInPreorder()) {
      auto region = FindBoundedRegion(*loop, failures);
      if (!CanMovePolls(*loop, region)) {
        continue;
      }
      llvm::SmallPtrSet<llvm::Value*, kInlineGuardValues> stable;
      if (!CanMoveGuards(*loop, region, aliases, dominators, stable)) {
        continue;
      }
      const auto counted = MatchCountedLoop(*loop, dominators, &stable);
      // 逐项受查求和可在后续阶段先做窄域试算；失败后仍会执行原循环，
      // 因此生产片段时即为两次遍历预留同一个免轮询预算。
      const auto passes = HasArrayReductionCandidate(*loop, region) ? 2U : 1U;
      const auto limit = NativePollBudget(region.instructions) / passes;
      auto strip_mine = counted && limit != 0
                            ? PlanStripMining(*counted, region, aliases, assumptions, dominators)
                            : std::nullopt;
      if (!strip_mine && limit != 0 && region.guards.empty()) {
        strip_mine = PlanArrayIndexChunks(*loop, stable);
      }
      if (strip_mine) {
        plans.push_back({
            .loop = loop,
            .bounded = nullptr,
            .region = std::move(region),
            .strip_mine = std::move(strip_mine),
            .latch_trips = 0,
            .limit = limit,
        });
        continue;
      }
      if (!region.guards.empty()) {
        continue;
      }
      const auto latch_trips = FindLatchTripCount(*loop, evolution);
      if (limit != 0 && latch_trips > limit) {
        plans.push_back({
            .loop = loop,
            .bounded = nullptr,
            .region = std::move(region),
            .strip_mine = std::nullopt,
            .latch_trips = latch_trips,
            .limit = limit,
        });
        continue;
      }
      auto* bounded = BoundedTripCount(*loop, evolution, counted, limit);
      if (bounded != nullptr) {
        plans.push_back({
            .loop = loop,
            .bounded = bounded,
            .region = std::move(region),
            .strip_mine = std::nullopt,
            .latch_trips = 0,
            .limit = limit,
        });
      }
    }
    for (const auto& plan : plans) {
      plan.Apply();
    }
    if (!plans.empty()) {
      llvm::removeUnreachableBlocks(function);
      return llvm::PreservedAnalyses::none();
    }
    return llvm::PreservedAnalyses::all();
  }
};

class LateBoundedPollPass : public llvm::PassInfoMixin<LateBoundedPollPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    auto preserved = BoundedPollPass::run(function, analyses);
    if (preserved.areAllPreserved()) {
      return preserved;
    }
    // 只对真正生成了有界片段的函数重做存储提升；其他函数沿用通用 O3 的结果。
    analyses.invalidate(function, preserved);
    llvm::FunctionPassManager cleanup;
    cleanup.addPass(llvm::SimplifyCFGPass());
    cleanup.addPass(llvm::LoopSimplifyPass());
    cleanup.addPass(llvm::LCSSAPass());
    cleanup.addPass(
        llvm::createFunctionToLoopPassAdaptor(llvm::LICMPass(llvm::LICMOptions()), true));
    cleanup.addPass(llvm::DSEPass());
    cleanup.addPass(llvm::InstCombinePass());
    cleanup.addPass(llvm::SimplifyCFGPass());
    cleanup.addPass(llvm::EarlyCSEPass());
    cleanup.addPass(llvm::DCEPass());
    cleanup.run(function, analyses);
    return llvm::PreservedAnalyses::none();
  }
};

struct Reduction {
  llvm::PHINode* accumulator;
  llvm::Value* term;
  CheckedUpdate update;
  bool check_prefix;
};

void AddUpdateInstructions(llvm::SmallPtrSetImpl<llvm::Value*>& allowed,
                           const CheckedUpdate& update) {
  allowed.insert(update.call);
  allowed.insert(update.value);
  allowed.insert(update.overflow);
  allowed.insert(update.branch->getCondition());
}

void AddStepInstructions(AllowedInstructions& allowed, const CountedLoop& counted) {
  if (counted.step) {
    AddUpdateInstructions(allowed, *counted.step);
  } else {
    allowed.insert(counted.increment);
  }
}

llvm::PHINode* FindAccumulator(const CountedLoop& counted) {
  const auto& loop = *counted.loop;
  llvm::PHINode* accumulator = nullptr;
  for (auto& phi : loop.getHeader()->phis()) {
    if (&phi == counted.index) {
      continue;
    }
    if (accumulator != nullptr || !phi.getType()->isIntegerTy(kIntegerBits)) {
      return nullptr;
    }
    accumulator = &phi;
  }
  return accumulator;
}

bool IsMonotoneTerm(const CountedLoop& counted,
                    llvm::Value* term,
                    llvm::ScalarEvolution& evolution) {
  const auto& loop = *counted.loop;
  if (term == counted.index) {
    auto* start = counted.index->getIncomingValueForBlock(loop.getLoopPreheader());
    const auto* start_range = evolution.getSCEV(start);
    const auto* bound_range = evolution.getSCEV(counted.bound);
    // 与 Go loopbce、Dart RangeAnalysis 一样，先用循环条件约束 induction range。
    // 跨零的等差项可能让中间前缀先溢出再回到范围内，不能只检查最终值。
    return counted.direction == 1 ? evolution.isKnownNonNegative(start_range) ||
                                        evolution.isKnownNonPositive(bound_range)
                                  : evolution.isKnownNonPositive(start_range) ||
                                        evolution.isKnownNonNegative(bound_range);
  }
  return loop.isLoopInvariant(term);
}

bool IsReductionInstruction(const llvm::Instruction& instruction,
                            const CountedLoop& counted,
                            const Reduction& reduction,
                            const AllowedInstructions& allowed) {
  if (const auto* branch = llvm::dyn_cast<llvm::CondBrInst>(&instruction)) {
    if (branch != counted.condition && (!counted.step || branch != counted.step->branch) &&
        branch != reduction.update.branch) {
      return false;
    }
  } else if (!llvm::isa<llvm::UncondBrInst>(instruction) && !allowed.contains(&instruction)) {
    return false;
  }
  auto* normal_exit = counted.condition->getSuccessor(counted.exit_edge);
  for (const auto* user : instruction.users()) {
    const auto* use = llvm::cast<llvm::Instruction>(user);
    if (!counted.loop->contains(use) &&
        (use->getParent() != normal_exit ||
         (&instruction != reduction.accumulator && &instruction != counted.index))) {
      return false;
    }
  }
  return true;
}

void AddCountedUpdateInstructions(AllowedInstructions& allowed,
                                  const CountedLoop& counted,
                                  const CheckedUpdate& update) {
  allowed.insert(counted.index);
  allowed.insert(counted.comparison);
  allowed.insert(counted.condition->getCondition());
  AddStepInstructions(allowed, counted);
  AddUpdateInstructions(allowed, update);
}

bool IsReductionBody(const CountedLoop& counted, const Reduction& reduction) {
  const auto& loop = *counted.loop;
  auto* accumulator = reduction.accumulator;
  const auto& update = reduction.update;
  AllowedInstructions allowed;
  allowed.insert(accumulator);
  AddCountedUpdateInstructions(allowed, counted, update);
  for (auto* block : loop.blocks()) {
    for (auto& instruction : *block) {
      if (!IsReductionInstruction(instruction, counted, reduction, allowed)) {
        return false;
      }
    }
  }
  // 累加器只能参与自己的 recurrence；比较、再次使用等都会观察中间值。
  return std::ranges::all_of(accumulator->users(), [&](const auto* user) {
    return !loop.contains(llvm::cast<llvm::Instruction>(user)) || user == update.call;
  });
}

std::optional<Reduction> MatchReduction(const CountedLoop& counted,
                                        llvm::ScalarEvolution& evolution,
                                        llvm::DominatorTree& dominators) {
  const auto& loop = *counted.loop;
  if (!loop.getSubLoops().empty()) {
    return std::nullopt;
  }
  auto* accumulator = FindAccumulator(counted);
  if (accumulator == nullptr) {
    return std::nullopt;
  }
  const auto update = MatchCheckedUpdate(accumulator->getIncomingValueForBlock(loop.getLoopLatch()),
                                         loop, kAdditiveUpdates);
  if (!update || !dominators.dominates(counted.condition->getParent(), update->call->getParent())) {
    return std::nullopt;
  }
  if (std::ranges::any_of(update->failed->phis(), [&](const auto& phi) {
        return !loop.isLoopInvariant(phi.getIncomingValueForBlock(update->branch->getParent()));
      })) {
    return std::nullopt;
  }
  auto* left = update->call->getArgOperand(0);
  auto* term = update->call->getArgOperand(1);
  if (term == accumulator &&
      update->call->getIntrinsicID() == llvm::Intrinsic::sadd_with_overflow) {
    std::swap(left, term);
  }
  if (left != accumulator || (term != counted.index && !loop.isLoopInvariant(term))) {
    return std::nullopt;
  }
  const Reduction reduction{
      .accumulator = accumulator,
      .term = term,
      .update = *update,
      .check_prefix = !IsMonotoneTerm(counted, term, evolution),
  };
  return IsReductionBody(counted, reduction) ? std::optional(reduction) : std::nullopt;
}

void ReplaceUpdate(const CheckedUpdate& update, llvm::Value* result, llvm::Value* overflow) {
  update.value->replaceAllUsesWith(result);
  update.overflow->replaceAllUsesWith(overflow);
  update.value->eraseFromParent();
  update.overflow->eraseFromParent();
  update.call->eraseFromParent();
}

void ReplaceUpdate(const CheckedUpdate& update, llvm::Value* result) {
  ReplaceUpdate(update, result, llvm::ConstantInt::getFalse(update.call->getContext()));
}

bool HasBoundedReductionPrefixes(const CountedLoop& counted,
                                 llvm::PHINode& accumulator,
                                 const CheckedUpdate& update,
                                 llvm::ScalarEvolution& evolution) {
  auto* left = update.call->getArgOperand(0);
  auto* term = update.call->getArgOperand(1);
  const auto subtract = update.call->getIntrinsicID() == llvm::Intrinsic::ssub_with_overflow;
  if (term == &accumulator && !subtract) {
    std::swap(left, term);
  }
  if (left != &accumulator) {
    return false;
  }
  const auto range = [&](llvm::Value* value) {
    return evolution.getSignedRange(evolution.getSCEV(value));
  };
  const auto start =
      range(counted.index->getIncomingValueForBlock(counted.loop->getLoopPreheader()));
  const auto bound = range(counted.bound);
  // 使用 i128 计算整个循环的最大迭代数和所有前缀的上下界，不能只证明片段内
  // 的增量，也不能只检查最终和；正负项抵消时仍须保留首次溢出的可观察位置。
  constexpr unsigned kProofBits = kIntegerBits * 2;
  auto count = counted.direction == 1
                   ? bound.getSignedMax().sext(kProofBits) - start.getSignedMin().sext(kProofBits)
                   : start.getSignedMax().sext(kProofBits) - bound.getSignedMin().sext(kProofBits);
  if (count.isNegative()) {
    count = llvm::APInt(kProofBits, 0);
  }
  const auto initial =
      range(accumulator.getIncomingValueForBlock(counted.loop->getLoopPreheader()));
  const auto terms = range(term);
  const auto minimum =
      subtract ? -terms.getSignedMax().sext(kProofBits) : terms.getSignedMin().sext(kProofBits);
  const auto maximum =
      subtract ? -terms.getSignedMin().sext(kProofBits) : terms.getSignedMax().sext(kProofBits);
  const auto lower = initial.getSignedMin().sext(kProofBits) +
                     (minimum.isNegative() ? minimum * count : llvm::APInt(kProofBits, 0));
  const auto upper = initial.getSignedMax().sext(kProofBits) +
                     (maximum.isStrictlyPositive() ? maximum * count : llvm::APInt(kProofBits, 0));
  return lower.sge(llvm::APInt::getSignedMinValue(kIntegerBits).sext(kProofBits)) &&
         upper.sle(llvm::APInt::getSignedMaxValue(kIntegerBits).sext(kProofBits));
}

class BoundedReductionPass : public llvm::PassInfoMixin<BoundedReductionPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
    auto& dominators = analyses.getResult<llvm::DominatorTreeAnalysis>(function);
    auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(function);
    llvm::SmallVector<CheckedUpdate> updates;
    for (auto* loop : loops.getLoopsInPreorder()) {
      const auto counted = MatchCountedLoop(*loop, dominators);
      if (!counted) {
        continue;
      }
      for (auto& phi : loop->getHeader()->phis()) {
        if (&phi == counted->index || !phi.getType()->isIntegerTy(kIntegerBits)) {
          continue;
        }
        const auto update = MatchCheckedUpdate(phi.getIncomingValueForBlock(loop->getLoopLatch()),
                                               *loop, kAdditiveUpdates);
        const llvm::BasicBlockEdge continuing(
            counted->condition->getParent(),
            counted->condition->getSuccessor(1 - counted->exit_edge));
        if (update && dominators.dominates(continuing, update->call->getParent()) &&
            HasBoundedReductionPrefixes(*counted, phi, *update, evolution)) {
          updates.push_back(*update);
        }
      }
    }
    for (const auto& update : updates) {
      llvm::IRBuilder<> builder(update.call);
      auto* left = update.call->getArgOperand(0);
      auto* right = update.call->getArgOperand(1);
      auto* value = update.call->getIntrinsicID() == llvm::Intrinsic::sadd_with_overflow
                        ? builder.CreateNSWAdd(left, right)
                        : builder.CreateNSWSub(left, right);
      ReplaceUpdate(update, value);
    }
    return updates.empty() ? llvm::PreservedAnalyses::all() : llvm::PreservedAnalyses::none();
  }
};

llvm::Value* ReductionPrefixFits(llvm::IRBuilder<>& builder,
                                 const CountedLoop& counted,
                                 llvm::Value* initial,
                                 llvm::Intrinsic::ID operation) {
  auto* wide = builder.getInt128Ty();
  auto* zero = llvm::ConstantInt::get(wide, 0);
  auto* start = builder.CreateSExt(
      counted.index->getIncomingValueForBlock(counted.loop->getLoopPreheader()), wide);
  auto* bound = builder.CreateSExt(counted.bound, wide);
  // 等差项跨零时，最小/最大前缀位于符号切换处。只查最终和会漏掉先溢出、
  // 后抵消的情况。将这个极值与最终和一起检查，不依赖分块索引的 SCEV 符号推断。
  auto* end = builder.CreateBinaryIntrinsic(
      counted.direction == 1 ? llvm::Intrinsic::smin : llvm::Intrinsic::smax, bound, zero);
  auto* distance =
      counted.direction == 1 ? builder.CreateNSWSub(end, start) : builder.CreateNSWSub(start, end);
  auto* count = builder.CreateBinaryIntrinsic(llvm::Intrinsic::smax, distance, zero);
  auto* last = counted.direction == 1 ? builder.CreateNSWSub(end, llvm::ConstantInt::get(wide, 1))
                                      : builder.CreateNSWAdd(end, llvm::ConstantInt::get(wide, 1));
  auto* paired = builder.CreateNSWAdd(start, last);
  auto* sum = builder.CreateAShr(builder.CreateNSWMul(count, paired), 1);
  auto* extreme = operation == llvm::Intrinsic::sadd_with_overflow
                      ? builder.CreateNSWAdd(initial, sum)
                      : builder.CreateNSWSub(initial, sum);
  auto* narrowed = builder.CreateTrunc(extreme, builder.getInt64Ty());
  return builder.CreateICmpEQ(extreme, builder.CreateSExt(narrowed, wide));
}

void WidenReduction(const CountedLoop& counted, const Reduction& reduction) {
  auto& loop = *counted.loop;
  auto* accumulator = reduction.accumulator;
  auto* header = loop.getHeader();
  auto* preheader = loop.getLoopPreheader();
  llvm::IRBuilder<> entry(preheader->getTerminator());
  auto* wide_type = entry.getInt128Ty();
  auto* initial = entry.CreateSExt(accumulator->getIncomingValueForBlock(preheader), wide_type);
  const auto operation = reduction.update.call->getIntrinsicID();
  auto* prefix_fits = reduction.check_prefix
                          ? ReductionPrefixFits(entry, counted, initial, operation)
                          : entry.getTrue();
  auto* wide = llvm::PHINode::Create(wide_type, 2, "sum.wide", accumulator->getIterator());
  wide->addIncoming(initial, preheader);
  llvm::IRBuilder<> body(reduction.update.call);
  auto* term = body.CreateSExt(reduction.term, wide_type);
  // 严格比较、单位步长最多执行 2^64-1 次。任意 int64 初值和 int64
  // 加/减项的所有前缀都能以有符号 i128 精确表示，NSW 不依赖最终 i64 检查。
  auto* next = operation == llvm::Intrinsic::sadd_with_overflow
                   ? body.CreateNSWAdd(wide, term, "sum.next")
                   : body.CreateNSWSub(wide, term, "sum.next");
  wide->addIncoming(next, loop.getLoopLatch());
  ReplaceUpdate(reduction.update, body.CreateTrunc(next, body.getInt64Ty()));
  llvm::IRBuilder<> header_builder(header, header->getFirstInsertionPt());
  auto* narrow = header_builder.CreateTrunc(wide, header_builder.getInt64Ty(), "sum.result");
  accumulator->replaceAllUsesWith(narrow);
  accumulator->eraseFromParent();

  auto* condition = counted.condition;
  auto* normal_exit = condition->getSuccessor(counted.exit_edge);
  auto* check =
      llvm::BasicBlock::Create(header->getContext(), "sum.range", header->getParent(), normal_exit);
  condition->setSuccessor(counted.exit_edge, check);
  normal_exit->replacePhiUsesWith(condition->getParent(), check);
  llvm::IRBuilder<> exit(check);
  auto* fits =
      exit.CreateAnd(prefix_fits, exit.CreateICmpEQ(wide, exit.CreateSExt(narrow, wide_type)));
  // LCSSA 可能为外层逻辑帧标志等不变量保留出口 PHI。新增范围失败边使用相同输入；
  // 依赖当前迭代值的失败输入已在 MatchReduction 排除，不能延后其可观察前缀。
  for (auto& phi : reduction.update.failed->phis()) {
    phi.addIncoming(phi.getIncomingValueForBlock(reduction.update.branch->getParent()), check);
  }
  // 重用原失败块，保留错误类型、源位置、保根与 catch/finally 路径。
  // MatchReduction 已排除所有能在失败路径观察中间迭代状态的 SSA uses。
  exit.CreateCondBr(fits, normal_exit, reduction.update.failed);
}

struct FieldReduction {
  llvm::LoadInst* load;
  llvm::StoreInst* store;
  CheckedUpdate update;
};

struct FieldAccesses {
  llvm::LoadInst* load = nullptr;
  llvm::StoreInst* store = nullptr;
  llvm::StoreInst* tag = nullptr;
};

bool CanIncludeFieldAccess(FieldAccesses& accesses, llvm::Instruction& instruction) {
  if (auto* read = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    if (accesses.load != nullptr || !read->isSimple() ||
        !read->getType()->isIntegerTy(kIntegerBits)) {
      return false;
    }
    accesses.load = read;
  }
  auto* write = llvm::dyn_cast<llvm::StoreInst>(&instruction);
  if (write == nullptr) {
    return true;
  }
  if (!write->isSimple()) {
    return false;
  }
  if (write->getMetadata(kNativeRootClearMetadata) != nullptr) {
    return true;
  }
  if (write->getValueOperand()->getType()->isIntegerTy(kIntegerBits) && accesses.store == nullptr) {
    accesses.store = write;
    return true;
  }
  const auto* kind = llvm::dyn_cast<llvm::ConstantInt>(write->getValueOperand());
  if (kind == nullptr || !kind->getType()->isIntegerTy(kValueKindBits) ||
      kind->getZExtValue() != static_cast<std::uint8_t>(runtime::ValueKind::Integer) ||
      accesses.tag != nullptr) {
    return false;
  }
  accesses.tag = write;
  return true;
}

std::optional<FieldAccesses> MatchFieldAccesses(const llvm::Loop& loop) {
  FieldAccesses accesses;
  for (auto* block : loop.blocks()) {
    for (auto& instruction : *block) {
      if (!CanIncludeFieldAccess(accesses, instruction)) {
        return std::nullopt;
      }
    }
  }
  if (accesses.load == nullptr || accesses.store == nullptr ||
      accesses.load->getPointerOperand() != accesses.store->getPointerOperand()) {
    return std::nullopt;
  }
  return accesses;
}

bool IsFieldInstruction(const llvm::Instruction& instruction,
                        const CountedLoop& counted,
                        const CheckedUpdate& update,
                        const AllowedInstructions& allowed,
                        const llvm::Value* base) {
  if (instruction.getMetadata(kNativeRootClearMetadata) != nullptr) {
    return true;
  }
  if (llvm::isa<llvm::UncondBrInst>(instruction)) {
    return true;
  }
  if (const auto* branch = llvm::dyn_cast<llvm::CondBrInst>(&instruction)) {
    if (branch == counted.condition || (counted.step && branch == counted.step->branch) ||
        branch == update.branch || llvm::isa<llvm::ConstantInt>(branch->getCondition())) {
      return true;
    }
    const auto* check = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
    // 保留第一次迭代的空引用检查；零次迭代不访问对象。
    return check != nullptr && check->isEquality() && check->getOperand(0) == base &&
           llvm::isa<llvm::ConstantPointerNull>(check->getOperand(1));
  }
  const auto is_address = llvm::isa<llvm::GetElementPtrInst>(instruction);
  if (!allowed.contains(&instruction) && !is_address && !llvm::isa<llvm::ICmpInst>(instruction)) {
    return false;
  }
  // 循环索引或临时值若在 catch 等路径可见，不能跳过其中间状态。
  return is_address || std::ranges::all_of(instruction.users(), [&](const auto* user) {
           return counted.loop->contains(llvm::cast<llvm::Instruction>(user));
         });
}

bool IsFieldReductionBody(const CountedLoop& counted,
                          const FieldAccesses& accesses,
                          const CheckedUpdate& update,
                          const llvm::Value* base) {
  AllowedInstructions allowed;
  allowed.insert(accesses.load);
  allowed.insert(accesses.store);
  if (accesses.tag != nullptr) {
    allowed.insert(accesses.tag);
  }
  AddCountedUpdateInstructions(allowed, counted, update);
  for (auto* block : counted.loop->blocks()) {
    for (auto& instruction : *block) {
      if (!IsFieldInstruction(instruction, counted, update, allowed, base)) {
        return false;
      }
    }
  }
  return true;
}

std::optional<FieldReduction> MatchFieldReduction(const CountedLoop& counted,
                                                  llvm::DominatorTree& dominators,
                                                  llvm::AAResults& aliases) {
  const auto& loop = *counted.loop;
  if (!loop.getSubLoops().empty()) {
    return std::nullopt;
  }
  const auto accesses = MatchFieldAccesses(loop);
  if (!accesses) {
    return std::nullopt;
  }
  auto* load = accesses->load;
  auto* store = accesses->store;
  const auto update = MatchCheckedUpdate(store->getValueOperand(), loop, kAdditiveUpdates);
  if (!update || !update->failed->phis().empty() ||
      !dominators.dominates(store, counted.increment) ||
      !dominators.dominates(counted.condition->getParent(), load->getParent())) {
    return std::nullopt;
  }
  auto* term = llvm::dyn_cast<llvm::ConstantInt>(update->call->getArgOperand(1));
  if (update->call->getArgOperand(0) != load || term == nullptr || !term->isOne()) {
    return std::nullopt;
  }
  const auto& layout = load->getModule()->getDataLayout();
  std::int64_t value_offset = 0;
  auto* base =
      llvm::GetPointerBaseWithConstantOffset(load->getPointerOperand(), value_offset, layout);
  // 标签可以位于独立区域；只要求常量标签写入不会覆盖归约载荷。
  // 私有借用字段使用类型化槽，没有标签写入。
  if (accesses->tag != nullptr && !aliases.isNoAlias(llvm::MemoryLocation::get(load),
                                                     llvm::MemoryLocation::get(accesses->tag))) {
    return std::nullopt;
  }
  if (!loop.isLoopInvariant(base) || !IsFieldReductionBody(counted, *accesses, *update, base)) {
    return std::nullopt;
  }
  return FieldReduction{.load = load, .store = store, .update = *update};
}

void FoldFieldReduction(const CountedLoop& counted, const FieldReduction& field) {
  auto* call = field.update.call;
  llvm::IRBuilder<> builder(call);
  auto* wide = builder.getInt128Ty();
  auto* index = builder.CreateSExt(counted.index, wide);
  auto* bound = builder.CreateSExt(counted.bound, wide);
  auto* count = counted.direction == 1 ? builder.CreateNSWSub(bound, index)
                                       : builder.CreateNSWSub(index, bound);
  const bool adding = call->getIntrinsicID() == llvm::Intrinsic::sadd_with_overflow;
  auto* initial = builder.CreateSExt(field.load, wide);
  auto* final =
      adding ? builder.CreateNSWAdd(initial, count) : builder.CreateNSWSub(initial, count);
  auto* result = builder.CreateTrunc(final, builder.getInt64Ty());
  auto* overflow = builder.CreateICmpNE(final, builder.CreateSExt(result, wide));
  ReplaceUpdate(field.update, result, overflow);
  // 单位增减在溢出前必然到达 int64 边界。失败时先写回最后一次成功的字段值，
  // 再进入原错误块，保留对象别名、catch/finally 与源位置可观察的前缀。
  auto* failed = field.update.failed;
  auto* prefix =
      llvm::BasicBlock::Create(failed->getContext(), "field.prefix", failed->getParent(), failed);
  llvm::IRBuilder<> failure(prefix);
  failure.CreateStore(failure.getInt64(std::bit_cast<std::uint64_t>(
                          adding ? std::numeric_limits<std::int64_t>::max()
                                 : std::numeric_limits<std::int64_t>::min())),
                      field.store->getPointerOperand());
  failure.CreateBr(failed);
  field.update.branch->replaceSuccessorWith(failed, prefix);
  if (counted.step) {
    ReplaceUpdate(*counted.step, counted.bound);
  } else {
    counted.increment->replaceAllUsesWith(counted.bound);
    counted.increment->eraseFromParent();
  }
}

class IntegerFieldReductionPass : public llvm::PassInfoMixin<IntegerFieldReductionPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
    auto& dominators = analyses.getResult<llvm::DominatorTreeAnalysis>(function);
    bool changed = false;
    for (auto* loop : loops.getLoopsInPreorder()) {
      const auto counted = MatchCountedLoop(*loop, dominators);
      if (!counted) {
        continue;
      }
      auto& aliases = analyses.getResult<llvm::AAManager>(function);
      const auto field = MatchFieldReduction(*counted, dominators, aliases);
      if (field) {
        FoldFieldReduction(*counted, *field);
        changed = true;
      }
    }
    return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
  }
};

class IntegerLoopPass : public llvm::PassInfoMixin<IntegerLoopPass> {
 public:
  static llvm::PreservedAnalyses run(llvm::Function& function,
                                     llvm::FunctionAnalysisManager& analyses) {
    auto& loops = analyses.getResult<llvm::LoopAnalysis>(function);
    auto& dominators = analyses.getResult<llvm::DominatorTreeAnalysis>(function);
    auto& evolution = analyses.getResult<llvm::ScalarEvolutionAnalysis>(function);
    struct Plan {
      CountedLoop counted;
      std::optional<Reduction> reduction;
    };
    llvm::SmallVector<Plan> plans;
    for (auto* loop : loops.getLoopsInPreorder()) {
      const auto counted = MatchCountedLoop(*loop, dominators);
      if (counted) {
        const auto reduction = MatchReduction(*counted, evolution, dominators);
        if (counted->step || reduction) {
          plans.push_back({.counted = *counted, .reduction = reduction});
        }
      }
    }
    for (const auto& plan : plans) {
      const auto& counted = plan.counted;
      if (plan.reduction) {
        WidenReduction(counted, *plan.reduction);
      }
      if (!counted.step) {
        continue;
      }
      const auto& step = *counted.step;
      llvm::IRBuilder<> builder(step.call);
      // index < bound 保证 index + 1 <= INT64_MAX；递减的严格比较同理。
      auto* next = counted.direction == 1
                       ? builder.CreateNSWAdd(counted.index, builder.getInt64(1))
                       : builder.CreateNSWSub(counted.index, builder.getInt64(1));
      ReplaceUpdate(step, next);
    }
    return plans.empty() ? llvm::PreservedAnalyses::all() : llvm::PreservedAnalyses::none();
  }
};

bool CanCopyLeafInput(const llvm::Value* value,
                      const llvm::Function& body,
                      std::span<const unsigned> array_parameters) {
  if (llvm::isa<llvm::ConstantInt, llvm::Argument>(value)) {
    return true;
  }
  if (array_parameters.empty()) {
    return false;
  }
  if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(value);
      cast != nullptr && (cast->getOpcode() == llvm::Instruction::ZExt ||
                          cast->getOpcode() == llvm::Instruction::SExt ||
                          cast->getOpcode() == llvm::Instruction::Trunc)) {
    return CanCopyLeafInput(cast->getOperand(0), body, array_parameters);
  }
  const auto* load = llvm::dyn_cast<llvm::LoadInst>(value);
  const auto* address = load == nullptr
                            ? nullptr
                            : llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand());
  const auto* array =
      address == nullptr ? nullptr : llvm::dyn_cast<llvm::Argument>(address->getPointerOperand());
  if (array == nullptr ||
      !load->getType()->isIntegerTy(std::numeric_limits<std::uint32_t>::digits) ||
      load->isVolatile() || load->isAtomic() ||
      std::ranges::find(array_parameters, array->getArgNo()) == array_parameters.end()) {
    return false;
  }
  llvm::APInt offset(kIntegerBits, 0);
  return address->accumulateConstantOffset(body.getParent()->getDataLayout(), offset) &&
         offset == runtime::NativeMemoryLayout::kObjectLength;
}

llvm::Value* CopyLeafInput(llvm::Value* value,
                           llvm::Function& guard,
                           llvm::IRBuilder<>& builder,
                           llvm::DenseMap<llvm::Value*, llvm::Value*>& copied) {
  if (llvm::isa<llvm::ConstantInt>(value)) {
    return value;
  }
  if (const auto* argument = llvm::dyn_cast<llvm::Argument>(value)) {
    return guard.getArg(argument->getArgNo());
  }
  if (const auto found = copied.find(value); found != copied.end()) {
    return found->second;
  }
  llvm::Value* result = nullptr;
  if (const auto* cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    result = builder.CreateCast(cast->getOpcode(),
                                CopyLeafInput(cast->getOperand(0), guard, builder, copied),
                                cast->getType());
  } else {
    const auto* load = llvm::cast<llvm::LoadInst>(value);
    const auto* address = llvm::cast<llvm::GetElementPtrInst>(load->getPointerOperand());
    const auto* array = llvm::cast<llvm::Argument>(address->getPointerOperand());
    // 分析阶段已证明为非空数组参数的固定长度头；只发射实际预算依赖的输入。
    auto* pointer = builder.CreateConstGEP1_64(builder.getInt8Ty(), guard.getArg(array->getArgNo()),
                                               runtime::NativeMemoryLayout::kObjectLength);
    auto* length = builder.CreateLoad(builder.getInt32Ty(), pointer);
    length->setMetadata(llvm::LLVMContext::MD_tbaa, load->getMetadata(llvm::LLVMContext::MD_tbaa));
    result = length;
  }
  copied.insert({value, result});
  return result;
}

}  // namespace

void MarkGuardFailure(llvm::Instruction& instruction) {
  instruction.setMetadata(kNativeGuardFailureMetadata,
                          llvm::MDNode::get(instruction.getContext(), {}));
}

void FindGuardFailureBlocks(const llvm::Function& function,
                            llvm::SmallPtrSetImpl<const llvm::BasicBlock*>& failures) {
  llvm::SmallVector<const llvm::BasicBlock*, kInlinePollBlocks> cold;
  llvm::DenseMap<const llvm::BasicBlock*, unsigned> remaining;
  for (const auto& block : function) {
    remaining.try_emplace(&block, block.getTerminator()->getNumSuccessors());
    if (std::ranges::any_of(block, [](const auto& instruction) {
          return instruction.getMetadata(kNativeGuardFailureMetadata) != nullptr;
        })) {
      failures.insert(&block);
      cold.push_back(&block);
    }
  }
  while (!cold.empty()) {
    const auto* block = cold.pop_back_val();
    for (const auto* predecessor : llvm::predecessors(block)) {
      if (!failures.contains(predecessor)) {
        auto& successors = remaining.find(predecessor)->second;
        if (--successors == 0) {
          failures.insert(predecessor);
          cold.push_back(predecessor);
        }
      }
    }
  }
}

std::optional<unsigned> FindReadyPollEdge(const llvm::CondBrInst& branch) {
  if (branch.getMetadata(kNativeBoundedPollMetadata) == nullptr) {
    return std::nullopt;
  }
  const auto* ready = llvm::dyn_cast_or_null<llvm::ConstantInt>(
      PollReadyValue(branch.getCondition(), branch.getModule()->getDataLayout()));
  return ready == nullptr ? std::nullopt : std::optional<unsigned>(ready->isZero());
}

void EmitBoundedLeafGuard(const GeneratedFunction& function,
                          std::span<const unsigned> array_parameters) {
  auto& body = *function.leaf;
  auto& guard = *function.leaf_guard;
  llvm::DominatorTree dominators(body);
  PromoteLocalAllocations(body, dominators);
  llvm::LoopInfo loops(dominators);
  llvm::AssumptionCache assumptions(body);
  for (auto* loop : loops) {
    llvm::simplifyLoop(loop, &dominators, &loops, nullptr, &assumptions, nullptr, false);
  }
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(guard.getContext(), "entry", &guard));
  const auto nested = loops.getLoopsInPreorder();
  const auto instructions = static_cast<std::uint64_t>(body.getInstructionCount());
  if (nested.empty()) {
    builder.CreateRet(builder.getInt1(instructions <= kNativeMaximumUnpolledInstructions));
    return;
  }
  if (nested.size() != 1) {
    builder.CreateRet(builder.getFalse());
    return;
  }
  llvm::SmallPtrSet<llvm::Value*, kInlineAllowedValues> stable;
  if (!array_parameters.empty()) {
    for (auto& block : body) {
      for (auto& instruction : block) {
        if (llvm::isa<llvm::LoadInst, llvm::CastInst>(instruction) &&
            CanCopyLeafInput(&instruction, body, array_parameters)) {
          stable.insert(&instruction);
        }
      }
    }
  }
  const auto counted = MatchCountedLoop(*nested.front(), dominators, &stable);
  if (!counted) {
    builder.CreateRet(builder.getFalse());
    return;
  }
  auto* initial = counted->index->getIncomingValueForBlock(counted->loop->getLoopPreheader());
  if (!CanCopyLeafInput(initial, body, array_parameters) ||
      !CanCopyLeafInput(counted->bound, body, array_parameters)) {
    builder.CreateRet(builder.getFalse());
    return;
  }
  llvm::DenseMap<llvm::Value*, llvm::Value*> copied;
  auto* start = CopyLeafInput(initial, guard, builder, copied);
  auto* bound = CopyLeafInput(counted->bound, guard, builder, copied);
  const auto limit = NativePollBudget(instructions);
  builder.CreateRet(BoundedDistance(builder, *counted, start, bound, limit));
}

void AddBoundedPollPasses(llvm::FunctionPassManager& passes, FieldLoopUnrolling fields) {
  passes.addPass(llvm::PromotePass());
  passes.addPass(llvm::LoopSimplifyPass());
  // 根槽清理不会修改数组头；用别名分析合并隔着这类写入的长度读取，
  // 在循环旋转前去掉重复越界检查，保留后续分块和参数守卫的规范计数形状。
  passes.addPass(llvm::EarlyCSEPass(true));
  passes.addPass(llvm::DCEPass());
  passes.addPass(llvm::SimplifyCFGPass());
  passes.addPass(llvm::LoopSimplifyPass());
  passes.addPass(llvm::LCSSAPass());
  // 先完成规范计数循环的字段折叠和精确归约；后续 CVP/JumpThreading 可把零边界改为
  // 符号测试并剥离首轮，届时原有的有界前缀和证明已不再可见。
  passes.addPass(IntegerFieldReductionPass());
  passes.addPass(IntegerLoopPass());
  // 内联的标量计算先消费 load 范围，再在分块产生循环携带初值之前证明完整归约。
  passes.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::CorrelatedValuePropagationPass());
  passes.addPass(llvm::JumpThreadingPass());
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::SimplifyCFGPass());
  passes.addPass(llvm::LoopSimplifyPass());
  passes.addPass(BoundedReductionPass());
  passes.addPass(llvm::SimplifyCFGPass());
  if (fields == FieldLoopUnrolling::Enabled) {
    // 展开固定内层后，分块才能在完整的单次外层迭代上合并请求检查。
    AddFieldLoopUnrollPass(passes);
  }
  passes.addPass(llvm::LoopSimplifyPass());
  passes.addPass(llvm::LCSSAPass());
  passes.addPass(BoundedPollPass());
  passes.addPass(llvm::SimplifyCFGPass());
  passes.addPass(llvm::LoopSimplifyPass());
  passes.addPass(llvm::EarlyCSEPass());
  passes.addPass(llvm::DCEPass());
}

void AddLateBoundedPollPasses(llvm::FunctionPassManager& passes) {
  passes.addPass(llvm::LoopSimplifyPass());
  passes.addPass(llvm::LCSSAPass());
  passes.addPass(LateBoundedPollPass());
  passes.addPass(llvm::LCSSAPass());
}

void AddIntegerLoopPasses(llvm::FunctionPassManager& passes, FieldLoopUnrolling fields) {
  AddBoundedPollPasses(passes, fields);
  // 分块复制和 CFG 化简会让循环值直接流入外层 PHI；归约检查与改写依赖
  // 专属出口上的 LCSSA，必须在这些变换后重新建立该契约。
  passes.addPass(llvm::LCSSAPass());
  passes.addPass(IntegerFieldReductionPass());
  passes.addPass(IntegerLoopPass());
}

}  // namespace vela::compiler::native
