#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

namespace vela::frontend {
namespace {

bool IsSameRefinement(const TypeDescriptor& left, const TypeDescriptor& right) {
  return left.known_non_null == right.known_non_null && IsSameType(left, right);
}

}  // namespace

TypeChecker::Refinements::Refinements(Refinements&& other) noexcept
    : facts_(std::exchange(other.facts_, {})),
      undo_(std::exchange(other.undo_, {})),
      conditions_(std::exchange(other.conditions_, {})),
      dependents_(std::exchange(other.dependents_, {})),
      condition_undo_(std::exchange(other.condition_undo_, {})),
      branch_depth_(std::exchange(other.branch_depth_, 0)) {}

TypeChecker::Refinements& TypeChecker::Refinements::operator=(Refinements&& other) noexcept {
  facts_ = std::exchange(other.facts_, {});
  undo_ = std::exchange(other.undo_, {});
  conditions_ = std::exchange(other.conditions_, {});
  dependents_ = std::exchange(other.dependents_, {});
  condition_undo_ = std::exchange(other.condition_undo_, {});
  branch_depth_ = std::exchange(other.branch_depth_, 0);
  return *this;
}

const TypeChecker::Type* TypeChecker::Refinements::Find(std::uint32_t binding) const {
  const auto found = facts_.find(binding);
  return found == facts_.end() ? nullptr : &found->second;
}

bool TypeChecker::Refinements::IsEmpty() const {
  return facts_.empty() && conditions_.empty();
}

TypeChecker::Refinements TypeChecker::Refinements::Snapshot() const {
  Refinements result;
  result.facts_ = facts_;
  result.conditions_ = conditions_;
  result.dependents_ = dependents_;
  return result;
}

TypeChecker::ConditionFacts TypeChecker::Refinements::FindCondition(std::uint32_t binding) const {
  const auto found = conditions_.find(binding);
  return found == conditions_.end() ? nullptr : found->second;
}

void TypeChecker::Refinements::AssignCondition(std::uint32_t binding, const ConditionFacts& facts) {
  enum class Update : std::uint8_t { Insert, Erase };
  const auto update_dependencies = [&](const ConditionFacts& condition, Update update) {
    if (!condition) {
      return;
    }
    for (const auto* branch : {&condition->when_true, &condition->when_false}) {
      for (const auto& [dependency, type] : *branch) {
        if (update == Update::Insert) {
          dependents_[dependency].insert(binding);
        } else if (const auto found = dependents_.find(dependency); found != dependents_.end()) {
          found->second.erase(binding);
          if (found->second.empty()) {
            dependents_.erase(found);
          }
        }
      }
    }
  };
  update_dependencies(FindCondition(binding), Update::Erase);
  if (facts) {
    conditions_.insert_or_assign(binding, facts);
  } else {
    conditions_.erase(binding);
  }
  update_dependencies(facts, Update::Insert);
}

void TypeChecker::Refinements::SetCondition(std::uint32_t binding, const ConditionFacts& facts) {
  const auto previous = FindCondition(binding);
  if (previous == facts) {
    return;
  }
  if (branch_depth_ != 0) {
    condition_undo_.emplace_back(binding, previous);
  }
  AssignCondition(binding, facts);
}

void TypeChecker::Refinements::Invalidate(std::uint32_t binding) {
  Erase(binding);
  SetCondition(binding, nullptr);
  if (const auto found = dependents_.find(binding); found != dependents_.end()) {
    // SetCondition 会更新反向索引，先复制这次需要撤销的别名。
    const auto aliases = found->second;
    for (const auto alias : aliases) {
      SetCondition(alias, nullptr);
    }
  }
}

void TypeChecker::Refinements::Save(std::uint32_t binding, const Type* previous, Effect effect) {
  if (branch_depth_ != 0) {
    undo_.push_back({
        .binding = binding,
        .previous = previous == nullptr ? std::nullopt : std::optional(*previous),
        .effect = effect,
    });
  }
}

void TypeChecker::Refinements::Set(std::uint32_t binding, const Type& type) {
  const auto* previous = Find(binding);
  if (previous != nullptr && IsSameRefinement(*previous, type)) {
    return;
  }
  Save(binding, previous, Effect::Refine);
  facts_.insert_or_assign(binding, type);
}

void TypeChecker::Refinements::Erase(std::uint32_t binding) {
  const auto found = facts_.find(binding);
  if (found == facts_.end()) {
    return;
  }
  Save(binding, &found->second, Effect::Invalidate);
  facts_.erase(found);
}

void TypeChecker::Refinements::Clear() {
  if (branch_depth_ != 0) {
    for (const auto& [binding, type] : facts_) {
      Save(binding, &type, Effect::Invalidate);
    }
  }
  facts_.clear();
  if (branch_depth_ != 0) {
    for (const auto& [binding, facts] : conditions_) {
      condition_undo_.emplace_back(binding, facts);
    }
  }
  conditions_.clear();
  dependents_.clear();
}

void TypeChecker::Refinements::Erase(const absl::flat_hash_set<std::uint32_t>& bindings) {
  if (bindings.size() <= facts_.size() + conditions_.size() + dependents_.size()) {
    for (const auto binding : bindings) {
      Invalidate(binding);
    }
    return;
  }
  // 编译单元中的赋值集合可能大于当前流事实，只收集实际需要撤销的键。
  std::vector<std::uint32_t> invalidated;
  const auto collect = [&](const auto& entries) {
    for (const auto& [binding, value] : entries) {
      if (bindings.contains(binding)) {
        invalidated.push_back(binding);
      }
    }
  };
  collect(facts_);
  collect(conditions_);
  collect(dependents_);
  for (const auto binding : invalidated) {
    Invalidate(binding);
  }
}

TypeChecker::Refinements::Checkpoint TypeChecker::Refinements::BeginBranch() {
  ++branch_depth_;
  return {.offset = undo_.size(), .condition_offset = condition_undo_.size()};
}

void TypeChecker::Refinements::Discard(Checkpoint checkpoint) {
  // 分支按嵌套顺序退出；恢复直接写入事实表，不把撤销动作再次记入日志。
  while (undo_.size() > checkpoint.offset) {
    auto change = undo_.back();
    undo_.pop_back();
    if (change.previous) {
      facts_.insert_or_assign(change.binding, *change.previous);
    } else {
      facts_.erase(change.binding);
    }
  }
  while (condition_undo_.size() > checkpoint.condition_offset) {
    auto [binding, facts] = std::move(condition_undo_.back());
    condition_undo_.pop_back();
    AssignCondition(binding, facts);
  }
  --branch_depth_;
}

TypeChecker::RefinementDelta TypeChecker::Refinements::Capture(Checkpoint checkpoint) {
  RefinementDelta changes;
  for (std::size_t index = checkpoint.offset; index < undo_.size(); ++index) {
    const auto& change = undo_.at(index);
    const auto binding = change.binding;
    if (change.effect == Effect::Invalidate) {
      changes.invalidated.insert(binding);
    }
    if (!changes.types.contains(binding)) {
      const auto* type = Find(binding);
      changes.types.emplace(binding, type == nullptr ? std::nullopt : std::optional(*type));
    }
  }
  for (std::size_t index = checkpoint.condition_offset; index < condition_undo_.size(); ++index) {
    const auto binding = condition_undo_[index].first;
    changes.conditions.try_emplace(binding, FindCondition(binding));
  }
  Discard(checkpoint);
  return changes;
}

void TypeChecker::Refinements::Apply(const RefinementDelta& changes) {
  for (const auto& [binding, type] : changes.types) {
    // 即使内层分支建立了新事实，外层分支仍需知道原值已经失效。
    if (!type || changes.invalidated.contains(binding)) {
      Erase(binding);
    }
    if (type) {
      Set(binding, *type);
    }
  }
  for (const auto& [binding, facts] : changes.conditions) {
    SetCondition(binding, facts);
  }
}

void TypeChecker::Refinements::MergeAlternatives(RefinementDelta& first,
                                                 const RefinementDelta& second,
                                                 AlternativeCompletions completes) {
  if (!completes.first) {
    Apply(second);
    return;
  }
  if (completes.second) {
    Intersect(first, second);
  }
  Apply(first);
}

std::optional<TypeChecker::Type> TypeChecker::Refinements::CommonType(
    std::uint32_t binding,
    const RefinementDelta& first,
    const RefinementDelta& second) const {
  const auto* baseline = Find(binding);
  const auto after = [&](const RefinementDelta& branch) -> const Type* {
    const auto found = branch.types.find(binding);
    if (found == branch.types.end()) {
      return baseline;
    }
    return found->second ? &*found->second : nullptr;
  };
  const auto* left = after(first);
  const auto* right = after(second);
  if (left == nullptr || right == nullptr) {
    return std::nullopt;
  }
  if (IsSameRefinement(*left, *right)) {
    return *left;
  }
  if (baseline == nullptr) {
    return std::nullopt;
  }
  // 两侧继续收窄同一个值时，共同的入口事实仍成立，包括不能表示为交集的接口类型。
  // 改写过绑定的路径只有在重新证明该事实时才能参与保留。
  const auto preserves = [&](const RefinementDelta& branch, const Type& result) {
    return !branch.invalidated.contains(binding) || IsSameRefinement(result, *baseline);
  };
  return preserves(first, *left) && preserves(second, *right) ? std::optional(*baseline)
                                                              : std::nullopt;
}

void TypeChecker::Refinements::Intersect(RefinementDelta& target,
                                         const RefinementDelta& other) const {
  for (auto& [binding, type] : target.types) {
    type = CommonType(binding, target, other);
  }
  for (const auto& [binding, type] : other.types) {
    if (!target.types.contains(binding)) {
      target.types.emplace(binding, CommonType(binding, target, other));
    }
  }
  target.invalidated.insert(other.invalidated.begin(), other.invalidated.end());
  for (auto& [binding, facts] : target.conditions) {
    const auto found = other.conditions.find(binding);
    const auto right = found == other.conditions.end() ? FindCondition(binding) : found->second;
    if (facts != right) {
      facts.reset();
    }
  }
  for (const auto& [binding, facts] : other.conditions) {
    if (!target.conditions.contains(binding) && facts != FindCondition(binding)) {
      target.conditions.emplace(binding, nullptr);
    }
  }
}

}  // namespace vela::frontend
