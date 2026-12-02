#include "base/builtin.h"
#include "base/member.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "compiler/frontend/builtins/async_builtins.h"
#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/syntax/ast.h"

namespace vela::frontend {
namespace {

std::unique_ptr<Expression> Name(std::string text, SourceLocation location) {
  auto expression = std::make_unique<Expression>();
  expression->kind = Expression::Kind::Name;
  expression->text = std::move(text);
  expression->location = location;
  return expression;
}

TypeName NamedType(const TypeDescriptor& type, SourceLocation location) {
  return {
      .name = std::string(type.name),
      .location = location,
      .kind = TypeName::Kind::Named,
      .arguments = {},
      .parameter = {},
  };
}

}  // namespace

std::optional<TypeChecker::FunctionInfo> TypeChecker::InferBuiltinMethod(const Type& receiver,
                                                                         std::string_view name) {
  if (const auto builtin = FindBuiltin(receiver.kind, name)) {
    return BuiltinSignature(*builtin);
  }
  if (receiver.kind == Type::Kind::ReactiveList) {
    const auto method =
        ResolveReactiveListBuiltin(receiver, name, array_elements_.at(receiver.name));
    return method ? std::optional(method->signature) : std::nullopt;
  }
  if (receiver.kind == Type::Kind::Array) {
    if (name == kArrayJoinName) {
      return BuiltinSignature(Builtin::ArrayJoin);
    }
    if (const auto builtin = FindArrayMethod(name)) {
      return ArrayMethodSignature(*builtin, array_elements_.at(receiver.name));
    }
  }
  if (receiver.kind == Type::Kind::Set || receiver.kind == Type::Kind::Map) {
    const auto method = ResolveCollectionMethod(receiver, name);
    return method ? std::optional(method->signature) : std::nullopt;
  }
  return InferAsyncMethod(receiver, name);
}

std::optional<TypeChecker::FunctionInfo> TypeChecker::InferAsyncMethod(const Type& receiver,
                                                                       std::string_view name) {
  if (receiver.kind == Type::Kind::Future) {
    return std::nullopt;
  }
  const auto* member = FindAsyncMember(receiver.kind, MemberStorage::Instance, name);
  if (member != nullptr && member->kind == MemberKind::Method) {
    const auto element = receiver.kind == Type::Kind::Completer
                             ? generic_arguments_.at(receiver.name).front()
                             : Type{};
    return DescribeAsyncMember(*member, element);
  }
  return std::nullopt;
}

TypeChecker::Type TypeChecker::CheckBuiltinMethodValue(const Expression& expression,
                                                       const Type& receiver,
                                                       const Type* expected) {
  std::optional<FunctionInfo> signature;
  if (expected != nullptr && expected->kind == Type::Kind::Function) {
    signature = function_types_.at(NonNullable(*expected).name);
  } else {
    signature = InferBuiltinMethod(receiver, expression.text);
    const bool rest =
        signature && std::ranges::any_of(signature->parameters,
                                         [](const auto& parameter) { return parameter.rest; });
    const bool algorithm =
        (receiver.kind == Type::Kind::Array || receiver.kind == Type::Kind::ReactiveList) &&
        FindArrayAlgorithm(expression.text).has_value();
    if (rest || algorithm) {
      AddDiagnostic(expression.location,
                    "this builtin method value requires a function type context");
      return InvalidType();
    }
  }
  if (!signature) {
    AddDiagnostic(expression.location, "unknown builtin method '" + expression.text + "'");
    return InvalidType();
  }
  // 函数类型已有固定的位置参数契约；可选/可变实参在取值时特化为具体调用形状。
  signature->optional_parameters.clear();
  return GenerateBuiltinMethod(expression, receiver, *signature);
}

TypeChecker::Type TypeChecker::GenerateBuiltinMethod(const Expression& expression,
                                                     const Type& receiver,
                                                     const FunctionInfo& signature) {
  auto type = FunctionType(signature);
  const auto key = std::string("$builtin.") + std::string(receiver.name) + "." + expression.text +
                   "." + std::string(type.name);
  if (const auto found = function_value_ids_.find(key); found != function_value_ids_.end()) {
    facts_.builtin_method_values.insert_or_assign(&expression, found->second);
    const auto& generated = facts_.generated_functions.at(found->second);
    const auto* returned = generated.declaration->body->statements.front()->expression.get();
    DiagnoseDynamicConversion(expression, signature.return_type,
                              facts_.expression_types.at(returned));
    for (const auto& argument : returned->arguments) {
      const auto conversion = facts_.checked_conversions.find(argument.value.get());
      if (conversion != facts_.checked_conversions.end()) {
        DiagnoseDynamicConversion(expression, conversion->second,
                                  facts_.expression_types.at(argument.value.get()));
      }
    }
    return type;
  }

  auto function = std::make_unique<Function>();
  function->name = key;
  function->location = expression.location;
  function->return_type = NamedType(signature.return_type, expression.location);
  function->parameters.push_back({
      .type = NamedType(receiver, expression.location),
      .name = "$receiver",
      .location = expression.location,
      .initializer = {},
      .member_name = {},
  });
  FunctionInfo implementation;
  implementation.return_type = signature.return_type;
  implementation.AddParameter("$receiver", receiver);

  auto call = std::make_unique<Expression>();
  call->kind = Expression::Kind::Call;
  call->location = expression.location;
  call->callee = std::make_unique<Expression>();
  call->callee->kind = Expression::Kind::Member;
  call->callee->location = expression.location;
  call->callee->text = expression.text;
  call->callee->object = Name("$receiver", expression.location);
  for (std::size_t index = 0; index < signature.parameters.size(); ++index) {
    const auto name = "$argument" + std::to_string(index);
    const auto& parameter = signature.parameters.at(index).type;
    function->parameters.push_back({
        .type = NamedType(parameter, expression.location),
        .name = name,
        .location = expression.location,
        .initializer = {},
        .member_name = {},
    });
    implementation.AddParameter(name, parameter);
    call->arguments.push_back(
        {.name = {}, .location = expression.location, .value = Name(name, expression.location)});
  }
  const auto* invocation = call.get();
  function->body = std::make_unique<Statement>();
  function->body->kind = Statement::Kind::Block;
  function->body->location = expression.location;
  auto returned = std::make_unique<Statement>();
  returned->location = expression.location;
  returned->kind = signature.return_type.kind == Type::Kind::Void ? Statement::Kind::Expression
                                                                  : Statement::Kind::Return;
  returned->expression = std::move(call);
  function->body->statements.push_back(std::move(returned));
  if (signature.return_type.kind == Type::Kind::Void) {
    auto end = std::make_unique<Statement>();
    end->kind = Statement::Kind::Return;
    end->location = expression.location;
    function->body->statements.push_back(std::move(end));
  }

  const auto index = facts_.generated_functions.size();
  function_value_ids_.emplace(key, index);
  facts_.builtin_method_values.insert_or_assign(&expression, index);
  facts_.generated_functions.push_back(
      {.declaration = std::move(function), .signature = std::move(implementation)});
  const auto diagnostics = diagnostics_.size();
  CheckGeneratedFunction(index);
  const auto actual = facts_.expression_types.find(invocation);
  if (signature.return_type.kind == Type::Kind::Void && actual != facts_.expression_types.end() &&
      IsValid(actual->second) && actual->second.kind != Type::Kind::Void) {
    AddDiagnostic(expression.location, "builtin method result does not match the function type");
  }
  return HasErrors(std::span(diagnostics_).subspan(diagnostics)) ? InvalidType() : type;
}

}  // namespace vela::frontend
