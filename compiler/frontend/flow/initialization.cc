#include "compiler/frontend/flow/initialization.h"
#include "compiler/frontend/syntax/names.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/inlined_vector.h>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"

namespace vela::frontend {
namespace {

using FieldBits = absl::InlinedVector<std::uint64_t, 1>;
constexpr auto kWordBits = std::numeric_limits<std::uint64_t>::digits;

void InsertFieldBit(FieldBits& bits, std::size_t index) {
  bits[index / kWordBits] |= std::uint64_t{1} << (index % kWordBits);
}

bool IsFieldBitSet(const FieldBits& bits, std::size_t index) {
  return (bits[index / kWordBits] & (std::uint64_t{1} << (index % kWordBits))) != 0;
}

void MergeFieldBits(FieldBits& target, const FieldBits& source) {
  for (std::size_t index = 0; index < target.size(); ++index) {
    target[index] |= source[index];
  }
}

struct Initialized final {
  enum class Base : unsigned char { Pending, Complete, Maybe };
  FieldBits fields;
  FieldBits written;
  Base base = Base::Pending;
  bool operator==(const Initialized&) const = default;

  void Insert(std::size_t index) {
    InsertFieldBit(fields, index);
    InsertFieldBit(written, index);
  }
  [[nodiscard]] bool Has(std::size_t index) const { return IsFieldBitSet(fields, index); }
  [[nodiscard]] bool WasWritten(std::size_t index) const { return IsFieldBitSet(written, index); }
};
using Path = std::optional<Initialized>;

void Intersect(Initialized& left, const Initialized& right) {
  for (std::size_t index = 0; index < left.fields.size(); ++index) {
    left.fields[index] &= right.fields[index];
    left.written[index] |= right.written[index];
  }
  if (left.base != right.base) {
    left.base = Initialized::Base::Maybe;
  }
}

Path Merge(Path left, const Path& right) {
  if (!left) {
    return right;
  }
  if (right) {
    Intersect(*left, *right);
  }
  return left;
}

bool IsThis(const Expression& expression) {
  return expression.kind == Expression::Kind::Name && expression.text == kReceiverName;
}

class Initialization final {
 public:
  Initialization(const Class& owner, const ConstructorInitializationFacts& facts)
      : owner_(owner), facts_(facts) {}
  ~Initialization() = default;
  Initialization(const Initialization&) = delete;
  Initialization& operator=(const Initialization&) = delete;
  Initialization(Initialization&&) = delete;
  Initialization& operator=(Initialization&&) = delete;
  Diagnostics Run();

 private:
  struct Control final {
    enum class Kind : unsigned char { Loop, Switch };
    Kind kind = Kind::Loop;
    Path breaks;
    Path continues;
    std::size_t finally_depth = 0;
  };
  struct Finally final {
    const Statement* body = nullptr;
    std::size_t control_depth = 0;
  };
  struct PossibleWrites final {
    FieldBits fields;
    bool calls_base = false;

    [[nodiscard]] Initialized ExceptionEntry(Initialized entry) const {
      if (calls_base && entry.base == Initialized::Base::Pending) {
        entry.base = Initialized::Base::Maybe;
      }
      MergeFieldBits(entry.written, fields);
      return entry;
    }
    void Include(const PossibleWrites& other) {
      calls_base = calls_base || other.calls_base;
      MergeFieldBits(fields, other.fields);
    }
  };
  void RequireComplete(const Initialized& initialized, SourceLocation location);
  enum class RequiredFields : unsigned char { All, ObservedByBase };
  void RequireFields(const Initialized& initialized,
                     SourceLocation location,
                     std::string_view operation,
                     RequiredFields required);
  void WriteField(const Expression& target, Initialized& initialized);
  void CheckRepeatedConstInitialization(const Initialized& before,
                                        const Initialized& after,
                                        SourceLocation location);
  void Error(SourceLocation location, std::string message);
  bool Walk(const Expression* expression, Initialized& initialized);
  bool WalkSuper(const Expression& expression, Initialized& initialized);
  bool WalkNullSafeCall(const Expression& expression, Initialized& initialized);
  bool WalkMatch(const Expression& expression, Initialized& initialized);
  bool WalkConditional(const Expression& expression, Initialized& initialized);
  bool WalkShortCircuit(const Expression& expression, Initialized& initialized);
  void MarkBaseComplete(Initialized& initialized) const;
  std::optional<bool> WalkSpecial(const Expression& expression, Initialized& initialized);
  Path Walk(const Statement& statement, Initialized initialized);
  Path Loop(const Statement& statement, Initialized initialized);
  Path Switch(const Statement& statement, Initialized initialized);
  Path Try(const Statement& statement, const Initialized& initialized);
  Path ApplyFinalizers(Initialized initialized, std::size_t depth);

  const Class& owner_;
  const ConstructorInitializationFacts& facts_;
  absl::flat_hash_map<std::string_view, const ClassDescriptor::Field*> visible_fields_;
  std::vector<std::pair<const Field*, std::size_t>> instance_fields_;
  Diagnostics diagnostics_;
  std::vector<Control> controls_;
  std::vector<Finally> finalizers_;
  std::vector<PossibleWrites> write_scopes_;
  absl::flat_hash_set<const Expression*> first_signal_writes_;
  absl::flat_hash_set<const Expression*> subsequent_signal_writes_;
};

void Initialization::Error(SourceLocation location, std::string message) {
  diagnostics_.push_back({.location = location, .message = std::move(message), .source_path = {}});
}

void Initialization::RequireComplete(const Initialized& initialized, SourceLocation location) {
  if (owner_.base_class && initialized.base != Initialized::Base::Complete) {
    Error(location, "derived constructor must call super(...) before this escapes or returns");
  }
  RequireFields(initialized, location, "this escapes or the constructor returns",
                RequiredFields::All);
}

void Initialization::RequireFields(const Initialized& initialized,
                                   SourceLocation location,
                                   std::string_view operation,
                                   RequiredFields required) {
  const auto* observation = facts_.base_observation;
  const bool all_fields =
      required == RequiredFields::All || (observation != nullptr && observation->escapes_receiver);
  for (const auto& [field, index] : instance_fields_) {
    if (initialized.Has(index)) {
      continue;
    }
    if (all_fields || field->visibility == Visibility::Public ||
        (observation != nullptr &&
         observation->fields.contains(static_cast<std::uint32_t>(index)))) {
      auto message = "field '" + field->name + "' must be initialized before ";
      message += operation;
      Error(location, std::move(message));
    }
  }
}

void Initialization::WriteField(const Expression& target, Initialized& initialized) {
  const auto found = visible_fields_.find(target.text);
  if (found == visible_fields_.end()) {
    return;
  }
  const auto& field = *found->second;
  const auto index = field.index;
  if (field.binding == BindingKind::Constant && initialized.WasWritten(index)) {
    Error(target.location, "const field '" + target.text + "' may only be initialized once");
  }
  if (field.declaration->reactivity == Reactivity::Signal) {
    const bool first = !initialized.WasWritten(index);
    if ((first && subsequent_signal_writes_.contains(&target)) ||
        (!first && first_signal_writes_.contains(&target))) {
      Error(target.location, "signal field '" + target.text +
                                 "' mixes initialization and mutation; separate the writes");
    }
    (first ? first_signal_writes_ : subsequent_signal_writes_).insert(&target);
    if (!initialized.Has(index) && initialized.WasWritten(index)) {
      Error(target.location, "signal field '" + target.text +
                                 "' mixes initialization and mutation; separate the writes");
    } else if (first && facts_.initializing_signal_fields != nullptr) {
      facts_.initializing_signal_fields->insert(&target);
    }
  }
  initialized.Insert(index);
  for (auto& scope : write_scopes_) {
    InsertFieldBit(scope.fields, index);
  }
}

void Initialization::CheckRepeatedConstInitialization(const Initialized& before,
                                                      const Initialized& after,
                                                      SourceLocation location) {
  if (before.base == Initialized::Base::Pending && after.base != Initialized::Base::Pending) {
    Error(location, "super(...) may be called repeatedly by the loop");
  }
  for (const auto& [field, index] : instance_fields_) {
    if (field->binding == BindingKind::Constant && !before.WasWritten(index) &&
        after.WasWritten(index)) {
      Error(location,
            "const field '" + field->name + "' may be initialized repeatedly by the loop");
    }
    if (field->reactivity == Reactivity::Signal && !before.WasWritten(index) &&
        after.WasWritten(index)) {
      Error(location, "signal field '" + field->name +
                          "' initialization may repeat; separate initialization from mutation");
    }
  }
}

bool Initialization::WalkSuper(const Expression& expression, Initialized& initialized) {
  for (const auto& argument : expression.arguments) {
    if (!Walk(argument.value.get(), initialized)) {
      return false;
    }
  }
  if (initialized.base != Initialized::Base::Pending) {
    Error(expression.location, "super(...) must be called exactly once on each constructor path");
  }
  RequireFields(initialized, expression.location, "super(...)", RequiredFields::ObservedByBase);
  for (auto& scope : write_scopes_) {
    scope.calls_base = true;
  }
  MarkBaseComplete(initialized);
  return true;
}

void Initialization::MarkBaseComplete(Initialized& initialized) const {
  initialized.base = Initialized::Base::Complete;
  const auto* base = facts_.base;
  if (base == nullptr) {
    return;
  }
  for (const auto& name : base->field_order) {
    initialized.Insert(base->fields.at(name).index);
  }
}

std::optional<bool> Initialization::WalkSpecial(const Expression& expression,
                                                Initialized& initialized) {
  if (expression.kind == Expression::Kind::Call &&
      expression.callee->kind == Expression::Kind::Name && expression.callee->text == kSuperName) {
    return WalkSuper(expression, initialized);
  }
  if (expression.kind == Expression::Kind::Lambda) {
    const auto& lambda = facts_.lambdas[facts_.lambda_indices->at(&expression)];
    if (std::ranges::any_of(lambda.captures, [](const Capture& capture) -> bool {
          return capture.name == kReceiverName;
        })) {
      RequireComplete(initialized, expression.location);
    }
    return true;
  }
  if (expression.kind == Expression::Kind::Call && expression.callee->null_safe) {
    return WalkNullSafeCall(expression, initialized);
  }
  if (expression.kind == Expression::Kind::Match) {
    return WalkMatch(expression, initialized);
  }
  if (expression.kind == Expression::Kind::Conditional) {
    return WalkConditional(expression, initialized);
  }
  if (expression.kind == Expression::Kind::Binary && expression.operation == TokenKind::Equal &&
      expression.left->kind == Expression::Kind::Member && IsThis(*expression.left->object)) {
    if (!Walk(expression.right.get(), initialized)) {
      return false;
    }
    WriteField(*expression.left, initialized);
    return true;
  }
  if (expression.kind == Expression::Kind::Member && IsThis(*expression.object)) {
    const auto field = visible_fields_.find(expression.text);
    const bool is_field = field != visible_fields_.end();
    if (!is_field || field->second->declaration->reactivity == Reactivity::Computed) {
      RequireComplete(initialized, expression.location);
    } else if (is_field && !initialized.Has(field->second->index)) {
      Error(expression.location, "field '" + expression.text + "' is read before initialization");
    }
    return true;
  }
  if (expression.kind == Expression::Kind::Binary &&
      (expression.operation == TokenKind::AndAnd || expression.operation == TokenKind::OrOr ||
       expression.operation == TokenKind::QuestionQuestion)) {
    return WalkShortCircuit(expression, initialized);
  }
  return std::nullopt;
}

bool Initialization::WalkNullSafeCall(const Expression& expression, Initialized& initialized) {
  if (!Walk(expression.callee.get(), initialized)) {
    return false;
  }
  auto called = initialized;
  // 接收者可能为 null，因此实参写入不能成为调用后的确定初始化事实。
  for (const auto& argument : expression.arguments) {
    if (!Walk(argument.value.get(), called)) {
      break;
    }
  }
  return true;
}

bool Initialization::WalkMatch(const Expression& expression, Initialized& initialized) {
  if (!Walk(expression.operand.get(), initialized)) {
    return false;
  }
  Path merged;
  for (const auto& arm : expression.arms) {
    auto branch = initialized;
    if (Walk(arm.value.get(), branch)) {
      merged = Merge(std::move(merged), branch);
    }
  }
  if (merged) {
    initialized = std::move(*merged);
  }
  return merged.has_value();
}

bool Initialization::WalkConditional(const Expression& expression, Initialized& initialized) {
  if (!Walk(expression.operand.get(), initialized)) {
    return false;
  }
  auto left = initialized;
  auto right = initialized;
  Path merged;
  if (Walk(expression.left.get(), left)) {
    merged = std::move(left);
  }
  if (Walk(expression.right.get(), right)) {
    merged = Merge(std::move(merged), right);
  }
  if (merged) {
    initialized = std::move(*merged);
  }
  return merged.has_value();
}

bool Initialization::WalkShortCircuit(const Expression& expression, Initialized& initialized) {
  if (!Walk(expression.left.get(), initialized)) {
    return false;
  }
  auto right = initialized;
  if (Walk(expression.right.get(), right)) {
    if (expression.operation == TokenKind::QuestionQuestion &&
        expression.left->kind == Expression::Kind::NullLiteral) {
      initialized = std::move(right);
    } else {
      Intersect(initialized, right);
    }
  }
  return true;
}

bool Initialization::Walk(const Expression* expression, Initialized& initialized) {
  if (expression == nullptr) {
    return true;
  }
  if (IsThis(*expression)) {
    RequireComplete(initialized, expression->location);
    return true;
  }
  if (const auto special = WalkSpecial(*expression, initialized)) {
    return *special && !facts_.non_completing_expressions->contains(expression);
  }
  bool completes = true;
  VisitExpressionChildren(*expression, [&](const Expression* child) {
    if (completes) {
      completes = Walk(child, initialized);
    }
  });
  return completes && !facts_.non_completing_expressions->contains(expression);
}

Path Initialization::Loop(const Statement& statement, Initialized initialized) {
  if (statement.initializer) {
    auto after = Walk(*statement.initializer, std::move(initialized));
    if (!after) {
      return std::nullopt;
    }
    initialized = std::move(*after);
  }
  if (!Walk(statement.condition.get(), initialized) ||
      !Walk(statement.iterable.get(), initialized)) {
    return std::nullopt;
  }
  const auto control = controls_.size();
  controls_.push_back({
      .kind = Control::Kind::Loop,
      .breaks = std::nullopt,
      .continues = std::nullopt,
      .finally_depth = finalizers_.size(),
  });
  auto body = Walk(*statement.then_branch, initialized);
  body = Merge(std::move(body), controls_.at(control).continues);
  if (body) {
    if (Walk(statement.increment.get(), *body)) {
      CheckRepeatedConstInitialization(initialized, *body, statement.location);
    }
  }
  auto exits = std::move(controls_.at(control).breaks);
  controls_.pop_back();
  const bool always = facts_.control_flow->at(&statement).condition == ConditionTruth::AlwaysTrue;
  return always ? exits : Merge(std::move(exits), initialized);
}

Path Initialization::Switch(const Statement& statement, Initialized initialized) {
  if (!Walk(statement.condition.get(), initialized)) {
    return std::nullopt;
  }
  const auto control = controls_.size();
  controls_.push_back({
      .kind = Control::Kind::Switch,
      .breaks = std::nullopt,
      .continues = std::nullopt,
      .finally_depth = finalizers_.size(),
  });
  Path previous;
  bool has_default = false;
  for (const auto& branch : statement.cases) {
    has_default = has_default || !branch.label;
    auto entry = initialized;
    if (previous) {
      Intersect(entry, *previous);
    }
    previous = Walk(*branch.body, std::move(entry));
  }
  auto exits = Merge(std::move(previous), controls_.at(control).breaks);
  controls_.pop_back();
  return has_default ? exits : Merge(std::move(exits), initialized);
}

Path Initialization::Walk(const Statement& statement, Initialized initialized) {
  switch (statement.kind) {
    case Statement::Kind::Block: {
      Path current = std::move(initialized);
      for (const auto& child : statement.statements) {
        if (!current) {
          break;
        }
        current = Walk(*child, std::move(*current));
      }
      return current;
    }
    case Statement::Kind::If: {
      if (!Walk(statement.condition.get(), initialized)) {
        return std::nullopt;
      }
      const auto condition = facts_.control_flow->at(&statement).condition;
      if (condition == ConditionTruth::AlwaysTrue) {
        return Walk(*statement.then_branch, std::move(initialized));
      }
      if (condition == ConditionTruth::AlwaysFalse) {
        return statement.else_branch ? Walk(*statement.else_branch, std::move(initialized))
                                     : Path(std::move(initialized));
      }
      auto left = Walk(*statement.then_branch, initialized);
      auto right =
          statement.else_branch ? Walk(*statement.else_branch, initialized) : Path(initialized);
      return Merge(std::move(left), right);
    }
    case Statement::Kind::While:
    case Statement::Kind::For:
    case Statement::Kind::ForEach:
      return Loop(statement, std::move(initialized));
    case Statement::Kind::Switch:
      return Switch(statement, std::move(initialized));
    case Statement::Kind::Try:
      return Try(statement, initialized);
    case Statement::Kind::Throw:
      Walk(statement.expression.get(), initialized);
      return std::nullopt;
    case Statement::Kind::Return:
      if (!Walk(statement.expression.get(), initialized)) {
        return std::nullopt;
      }
      if (const auto completed = ApplyFinalizers(std::move(initialized), 0)) {
        RequireComplete(*completed, statement.location);
      }
      return std::nullopt;
    case Statement::Kind::Break: {
      const auto target = controls_.size() - 1;
      const auto completed =
          ApplyFinalizers(std::move(initialized), controls_.back().finally_depth);
      auto& control = controls_.at(target);
      control.breaks = Merge(std::move(control.breaks), completed);
      return std::nullopt;
    }
    case Statement::Kind::Continue: {
      auto target = controls_.size() - 1;
      while (controls_.at(target).kind != Control::Kind::Loop) {
        --target;
      }
      const auto completed =
          ApplyFinalizers(std::move(initialized), controls_.at(target).finally_depth);
      auto& control = controls_.at(target);
      control.continues = Merge(std::move(control.continues), completed);
      return std::nullopt;
    }
    case Statement::Kind::VariableDeclaration:
    case Statement::Kind::Expression:
      Walk(statement.expression.get(), initialized);
      return facts_.control_flow->at(&statement).can_fall_through ? Path(std::move(initialized))
                                                                  : std::nullopt;
  }
  std::unreachable();
}

Path Initialization::ApplyFinalizers(Initialized initialized, std::size_t depth) {
  if (depth == finalizers_.size()) {
    return initialized;
  }
  auto saved = finalizers_;
  Path current(std::move(initialized));
  for (auto index = saved.size(); index > depth && current; --index) {
    const auto final = saved.at(index - 1);
    finalizers_.resize(index - 1);
    std::vector<Control> hidden(
        std::make_move_iterator(controls_.begin() +
                                static_cast<std::ptrdiff_t>(final.control_depth)),
        std::make_move_iterator(controls_.end()));
    controls_.resize(final.control_depth);
    current = Walk(*final.body, std::move(*current));
    controls_.insert(controls_.end(), std::make_move_iterator(hidden.begin()),
                     std::make_move_iterator(hidden.end()));
  }
  finalizers_ = std::move(saved);
  return current;
}

Path Initialization::Try(const Statement& statement, const Initialized& initialized) {
  if (statement.finally_branch) {
    finalizers_.push_back(
        {.body = statement.finally_branch.get(), .control_depth = controls_.size()});
  }
  const auto track = [&](const Statement& body, Initialized entry, PossibleWrites& writes) {
    write_scopes_.push_back({.fields = FieldBits(initialized.written.size(), 0)});
    auto result = Walk(body, std::move(entry));
    writes = std::move(write_scopes_.back());
    write_scopes_.pop_back();
    return result;
  };
  PossibleWrites try_writes;
  auto after = track(*statement.then_branch, initialized, try_writes);
  PossibleWrites possible_writes;
  if (statement.finally_branch) {
    possible_writes = try_writes;
  }
  for (const auto& clause : statement.catches) {
    PossibleWrites caught_writes;
    auto entry = try_writes.ExceptionEntry(initialized);
    auto caught = statement.finally_branch ? track(*clause.body, std::move(entry), caught_writes)
                                           : Walk(*clause.body, std::move(entry));
    after = Merge(std::move(after), caught);
    if (statement.finally_branch) {
      possible_writes.Include(caught_writes);
    }
  }
  if (statement.finally_branch) {
    finalizers_.pop_back();
    // 异常入口保留 try 前的确定初始化事实，仅合并可能写入，避免 finally 重复写 const。
    const bool same_input = after && *after == initialized;
    auto exceptional = Walk(*statement.finally_branch, possible_writes.ExceptionEntry(initialized));
    if (same_input) {
      after = std::move(exceptional);
    } else if (after) {
      after = Walk(*statement.finally_branch, std::move(*after));
    }
  }
  return after;
}

Diagnostics Initialization::Run() {
  Initialized initialized;
  const auto& info = *facts_.owner;
  const auto& fields = info.field_order;
  visible_fields_.reserve(fields.size());
  for (const auto& name : fields) {
    const auto& field = info.fields.at(name);
    if (field.visibility == Visibility::Public || field.owner == info.type.name) {
      visible_fields_.emplace(field.declaration->name, &field);
    }
  }
  initialized.fields.resize((fields.size() + kWordBits - 1) / kWordBits);
  initialized.written.resize(initialized.fields.size());
  for (const auto& binding : info.constructor_bindings) {
    if (binding.field != nullptr) {
      initialized.Insert(binding.field->index);
    }
  }
  for (const auto& field : owner_.fields) {
    if (field.storage == MemberStorage::Instance) {
      const auto& descriptor = *visible_fields_.at(field.name);
      const auto index = descriptor.index;
      instance_fields_.emplace_back(&field, index);
      if (field.initializer) {
        initialized.Insert(index);
      }
    }
  }
  if (facts_.base != nullptr && !facts_.has_explicit_super_call) {
    RequireFields(initialized, owner_.location, "implicit super()", RequiredFields::ObservedByBase);
    MarkBaseComplete(initialized);
  }
  if (owner_.constructor) {
    const auto exits = Walk(*owner_.constructor->body, std::move(initialized));
    if (exits) {
      RequireComplete(*exits, owner_.constructor->location);
    }
  } else if (owner_.base_class) {
    RequireComplete(initialized, owner_.location);
  }
  return std::move(diagnostics_);
}

}  // namespace

Diagnostics CheckConstructorInitialization(const Class& owner,
                                           const ConstructorInitializationFacts& facts) {
  return Initialization(owner, facts).Run();
}

}  // namespace vela::frontend
