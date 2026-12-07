#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"
#include "compiler/frontend/typing/type_names.h"

#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include <absl/container/flat_hash_map.h>

#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/syntax/ast.h"

namespace vela::frontend {

TypeChecker::Refinements::Checkpoint TypeChecker::BeginGuardedAccess(const Expression& receiver,
                                                                     Type type,
                                                                     const Expression& access) {
  if (type.kind == Type::Kind::Null && receiver.kind == Expression::Kind::Name) {
    if (const auto* declared_type = LookupValueBinding(receiver.text).declared_type()) {
      type = *declared_type;
    }
  }
  const auto& guarded = *access.object;
  RecordExpressionType(guarded, NonNullable(type));
  if (facts_.mutable_struct_places.contains(&receiver)) {
    facts_.mutable_struct_places.insert(&guarded);
  }
  return refinements_.BeginBranch();
}

TypeChecker::Type TypeChecker::CheckAccessReceiver(const Expression& receiver,
                                                   const Expression& access) {
  if (receiver.kind == Expression::Kind::ArrayLiteral && receiver.elements.empty() &&
      access.text == kArrayJoinName) {
    const auto context = ArrayType({.kind = Type::Kind::String, .name = kStringTypeName});
    return CheckOperandCapability(receiver, &context);
  }
  return CheckOperandCapability(receiver);
}

TypeChecker::Type TypeChecker::CheckNullSafeChain(const Expression& expression,
                                                  const Type* expected) {
  const auto& receiver = *expression.left;
  const auto& access = expression.GuardedAccess();
  const auto branch = BeginGuardedAccess(receiver, CheckAccessReceiver(receiver, access), access);
  const auto& suffix = *expression.right;
  const auto result = CheckExpressionCore(suffix, expected);
  auto changes = refinements_.Capture(branch);
  refinements_.MergeAlternatives(changes, {},
                                 {.first = ExpressionCanComplete(suffix), .second = true});
  return IsValid(result) && result.kind != Type::Kind::Void ? NullableType(result) : result;
}

void TypeChecker::RefineAssignedLocal(const LocalBinding& binding, const Type& value) {
  if (predicate_scope_ && predicate_scope_->binding == binding.id) {
    predicate_scope_->assigned = true;
  }
  refinements_.Invalidate(binding.id);
  if (binding.type.kind != Type::Kind::Dynamic && IsPotentiallyNullable(binding.type) &&
      IsValid(value) && !IsPotentiallyNullable(value)) {
    refinements_.Set(binding.id, NonNullable(binding.type));
  }
}

void TypeChecker::DiagnoseOperandMismatch(const Expression& operand,
                                          const Type& type,
                                          std::string_view message) {
  if (type.nullable || type.kind == Type::Kind::Null) {
    const auto subject = operand.kind == Expression::Kind::Name
                             ? "'" + operand.text + "'"
                             : "operand of type '" + TypeNameFor(type) + "'";
    AddDiagnostic(operand.location, subject + " may be null; check for null before this operation");
    return;
  }
  AddDiagnostic(operand.location, std::string(message));
}

void TypeChecker::DiagnoseBinaryOperandMismatch(const Expression& expression,
                                                const Type& left,
                                                const Type& right,
                                                std::string_view message) {
  const bool nullable_left = left.nullable || left.kind == Type::Kind::Null;
  const bool nullable_right = right.nullable || right.kind == Type::Kind::Null;
  if (nullable_left) {
    DiagnoseOperandMismatch(*expression.left, left, message);
  }
  if (nullable_right) {
    DiagnoseOperandMismatch(*expression.right, right, message);
  }
  if (!nullable_left && !nullable_right) {
    AddDiagnostic(expression.location, std::string(message));
  }
}

void TypeChecker::RefineCondition(const Expression& condition, ConditionTruth outcome) {
  if (facts_.reactive_loads.contains(&condition)) {
    return;
  }
  using Kind = Expression::Kind;
  using Truth = ConditionTruth;
  if (condition.kind == Kind::Name) {
    const auto* binding = LookupLocal(condition.text);
    const auto alias = binding == nullptr ? nullptr : refinements_.FindCondition(binding->id);
    if (alias) {
      const auto& types = outcome == Truth::AlwaysTrue ? alias->when_true : alias->when_false;
      refinements_.Apply({.types = types, .conditions = {}, .invalidated = {}});
    }
    return;
  }
  if (condition.kind == Kind::Call) {
    RefinePredicateCall(condition, outcome);
    return;
  }
  if (condition.kind == Kind::Unary && condition.operation == TokenKind::Bang) {
    RefineCondition(*condition.operand, NegateConditionTruth(outcome));
    return;
  }
  if (condition.kind == Kind::TypeTest && condition.operand->kind == Kind::Name) {
    RefineTypeTest(condition, outcome);
    return;
  }
  if (condition.kind == Kind::Conditional) {
    RefineAlternatives(condition, outcome);
    return;
  }
  if (condition.kind != Kind::Binary) {
    return;
  }
  if ((condition.operation == TokenKind::OrOr && outcome == Truth::AlwaysTrue) ||
      (condition.operation == TokenKind::AndAnd && outcome == Truth::AlwaysFalse)) {
    RefineAlternatives(condition, outcome);
    return;
  }
  if ((condition.operation == TokenKind::AndAnd && outcome == Truth::AlwaysTrue) ||
      (condition.operation == TokenKind::OrOr && outcome == Truth::AlwaysFalse)) {
    RefineCondition(*condition.left, outcome);
    // 右侧可能重写左侧刚刚检查的局部变量，不能恢复已失效的事实。
    InvalidateAssignments(*condition.right);
    RefineCondition(*condition.right, outcome);
    return;
  }
  RefineNullComparison(condition, outcome);
}

TypeChecker::Refinements::Checkpoint TypeChecker::BeginRefinedBranch(const Expression& condition,
                                                                     ConditionTruth truth) {
  const auto checkpoint = refinements_.BeginBranch();
  RefineCondition(condition, truth);
  return checkpoint;
}

TypeChecker::ConditionFacts TypeChecker::CaptureCondition(const Expression& expression) {
  const auto capture = [&](ConditionTruth outcome) {
    const auto checkpoint = BeginRefinedBranch(expression, outcome);
    auto changes = refinements_.Capture(checkpoint);
    absl::erase_if(changes.types, [](const auto& entry) { return !entry.second; });
    return std::move(changes.types);
  };
  auto when_true = capture(ConditionTruth::AlwaysTrue);
  auto when_false = capture(ConditionTruth::AlwaysFalse);
  if (when_true.empty() && when_false.empty()) {
    return nullptr;
  }
  return std::make_shared<ConditionRefinements>(std::move(when_true), std::move(when_false));
}

void TypeChecker::RefineNullComparison(const Expression& condition, ConditionTruth outcome) {
  using Kind = Expression::Kind;
  using Truth = ConditionTruth;
  if (condition.operation != TokenKind::EqualEqual && condition.operation != TokenKind::BangEqual) {
    return;
  }
  const Expression* name = nullptr;
  if (condition.left->kind == Kind::Name && condition.right->kind == Kind::NullLiteral) {
    name = condition.left.get();
  } else if (condition.right->kind == Kind::Name && condition.left->kind == Kind::NullLiteral) {
    name = condition.right.get();
  }
  if (name == nullptr || facts_.reactive_loads.contains(name)) {
    return;
  }
  const auto* binding = LookupLocal(name->text);
  if (binding == nullptr || !IsPotentiallyNullable(binding->type)) {
    return;
  }
  if ((condition.operation == TokenKind::BangEqual) == (outcome == Truth::AlwaysTrue)) {
    refinements_.Set(binding->id, NonNullable(binding->type));
  } else {
    refinements_.Set(binding->id, {.kind = Type::Kind::Null, .name = kNullTypeName});
  }
}

void TypeChecker::RefineTypeTest(const Expression& condition, ConditionTruth outcome) {
  if (facts_.reactive_loads.contains(condition.operand.get())) {
    return;
  }
  const auto* binding = LookupLocal(condition.operand->text);
  const auto target = facts_.type_operands.find(&condition);
  if (binding == nullptr || target == facts_.type_operands.end()) {
    return;
  }
  if (outcome == ConditionTruth::AlwaysFalse) {
    if (target->second.kind == Type::Kind::Null) {
      refinements_.Set(binding->id, NonNullable(binding->type));
    } else if (binding->type.nullable && !target->second.nullable &&
               IsSubtype(NonNullable(binding->type), target->second)) {
      refinements_.Set(binding->id, {.kind = Type::Kind::Null, .name = kNullTypeName});
    }
    return;
  }
  const auto type =
      binding->type.kind == Type::Kind::Parameter && IsSubtype(binding->type, target->second)
          ? NonNullable(binding->type)
          : target->second;
  refinements_.Set(binding->id, type);
}

bool TypeChecker::AssignmentEffects::MayReadReactive(const Expression& expression) const {
  const auto& facts = checker->facts_;
  if (facts.reactive_loads.contains(&expression)) {
    return true;
  }
  if (expression.kind != Expression::Kind::Name || facts.expression_types.contains(&expression)) {
    return false;
  }
  // 循环回边预检查发生在循环体定型前。可见的 reader 可能在循环中被消费。
  const auto* type = checker->LookupValueBinding(expression.text).declared_type();
  return type != nullptr && type->kind == Type::Kind::ReactiveRead;
}

void TypeChecker::CollectAssignments(const Expression& expression, AssignmentEffects& effects) {
  if (expression.kind == Expression::Kind::Call || expression.kind == Expression::Kind::Await ||
      expression.kind == Expression::Kind::Member || effects.MayReadReactive(expression)) {
    effects.may_call = true;
  }
  const auto& captures = effects.checker->captured_declarations_;
  effects.may_compute = effects.may_compute || captures.computed_reads.contains(&expression);
  effects.changes_reactive =
      effects.changes_reactive || captures.reactive_writes.contains(&expression);
  if (expression.kind == Expression::Kind::Binary && expression.operation == TokenKind::Equal &&
      expression.left->kind == Expression::Kind::Name) {
    effects.names.insert(expression.left->text);
  }
  for (const auto* child : ExpressionOperands(expression)) {
    if (child != nullptr) {
      CollectAssignments(*child, effects);
    }
  }
  for (const auto& child : expression.elements) {
    CollectAssignments(*child, effects);
  }
  for (const auto& entry : expression.entries) {
    if (entry.key) {
      CollectAssignments(*entry.key, effects);
    }
    if (entry.value) {
      CollectAssignments(*entry.value, effects);
    }
  }
  for (const auto& argument : expression.arguments) {
    CollectAssignments(*argument.value, effects);
  }
  for (const auto& arm : expression.arms) {
    CollectAssignments(*arm.value, effects);
  }
}

void TypeChecker::CollectAssignments(const Statement& statement, AssignmentEffects& effects) {
  for (const auto* expression : {
           statement.expression.get(),
           statement.condition.get(),
           statement.increment.get(),
           statement.iterable.get(),
       }) {
    if (expression != nullptr) {
      CollectAssignments(*expression, effects);
    }
  }
  for (const auto* child : {
           statement.then_branch.get(),
           statement.else_branch.get(),
           statement.initializer.get(),
           statement.finally_branch.get(),
       }) {
    if (child != nullptr) {
      CollectAssignments(*child, effects);
    }
  }
  for (const auto& child : statement.statements) {
    CollectAssignments(*child, effects);
  }
  for (const auto& branch : statement.cases) {
    CollectAssignments(*branch.body, effects);
  }
  for (const auto& clause : statement.catches) {
    CollectAssignments(*clause.body, effects);
  }
}

void TypeChecker::InvalidateAssignments(const Expression& expression) {
  if (!refinements_.IsEmpty()) {
    AssignmentEffects effects(*this);
    CollectAssignments(expression, effects);
    InvalidateAssignments(effects);
  }
}

void TypeChecker::InvalidateAssignments(const Statement& statement) {
  if (!refinements_.IsEmpty()) {
    AssignmentEffects effects(*this);
    CollectAssignments(statement, effects);
    InvalidateAssignments(effects);
  }
}

void TypeChecker::InvalidateAssignments(const AssignmentEffects& effects) {
  if (effects.may_call) {
    InvalidateCapturedRefinements();
  } else {
    if (effects.may_compute) {
      refinements_.Erase(unstable_captures_);
    }
    if (effects.changes_reactive) {
      refinements_.Erase(computed_bindings_);
    }
  }
  for (const auto name : effects.names) {
    if (const auto* binding = LookupLocal(name)) {
      refinements_.Invalidate(binding->id);
    }
  }
}

void TypeChecker::InvalidateCapturedRefinements() {
  refinements_.Erase(unstable_captures_);
  refinements_.Erase(signal_bindings_);
  refinements_.Erase(computed_bindings_);
}

bool TypeChecker::CanInvalidateComputed(const Expression& target) const {
  if (target.kind == Expression::Kind::Name) {
    const auto* local = LookupLocal(target.text);
    return local != nullptr && local->reactivity == Reactivity::Signal;
  }
  if (target.kind != Expression::Kind::Member && target.kind != Expression::Kind::Index) {
    return false;
  }
  const auto* type = facts_.FindValueType(*target.object);
  if (type == nullptr) {
    return false;
  }
  if (type->kind == Type::Kind::Dynamic || type->kind == Type::Kind::Interface) {
    return true;
  }
  if (target.kind == Expression::Kind::Index) {
    return false;
  }
  const auto member = FindStructMemberField(target);
  if (!member) {
    return true;
  }
  return member->field->declaration->reactivity == Reactivity::Signal ||
         (member->receiver != nullptr && member->receiver->value_layout != nullptr &&
          CanInvalidateComputed(*target.object));
}

void TypeChecker::InvalidateReactiveWrite(const Expression& target) {
  if (CanInvalidateComputed(target)) {
    refinements_.Erase(computed_bindings_);
  }
}

const TypeChecker::AssignmentEffects& TypeChecker::LoopAssignments::Body() {
  if (!body_) {
    body_.emplace(*checker_);
    CollectAssignments(*statement_->then_branch, *body_);
  }
  return *body_;
}

const TypeChecker::AssignmentEffects& TypeChecker::LoopAssignments::Whole() {
  if (!whole_) {
    whole_ = Body();
    for (const auto* expression :
         {statement_->condition.get(), statement_->increment.get(), statement_->iterable.get()}) {
      if (expression != nullptr) {
        CollectAssignments(*expression, *whole_);
      }
    }
    if (statement_->initializer) {
      CollectAssignments(*statement_->initializer, *whole_);
    }
  }
  return *whole_;
}

}  // namespace vela::frontend
