#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/type_checker.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_inference.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {
namespace {

const TypeName& UnwrapNullablePattern(const TypeName& pattern [[clang::lifetimebound]]) {
  return pattern.kind == TypeName::Kind::Nullable ? pattern.arguments.front() : pattern;
}

}  // namespace

TypeName TypeChecker::DescribeType(const Type& type) const {
  if (type.kind == Type::Kind::Invalid) {
    return {};
  }
  if (type.nullable) {
    return {
        .name = {},
        .location = {},
        .kind = TypeName::Kind::Nullable,
        .arguments = {DescribeType(NonNullable(type))},
        .parameter = {},
    };
  }
  if (const auto* parameter = FindTypeParameter(type)) {
    return ParameterTypeName(*parameter->declaration, parameter->declaration->location);
  }
  if (type.kind == Type::Kind::Array || type.kind == Type::Kind::ReactiveList) {
    return {
        .name = type.kind == Type::Kind::ReactiveList ? std::string(kReactiveListTypeName) : "",
        .location = {},
        .kind = type.kind == Type::Kind::ReactiveList ? TypeName::Kind::ReactiveList
                                                      : TypeName::Kind::Array,
        .arguments = {DescribeType(array_elements_.at(type.name))},
        .parameter = {},
    };
  }
  if (type.kind == Type::Kind::ReactiveRead) {
    return {
        .name = std::string(kReactiveReadTypeName),
        .location = {},
        .kind = TypeName::Kind::Generic,
        .arguments = {DescribeType(ReactiveReadPayload(type))},
        .parameter = {},
    };
  }
  if (type.kind == Type::Kind::Function) {
    TypeName result{
        .name = {},
        .location = {},
        .kind = TypeName::Kind::Function,
        .arguments = {},
        .parameter = {},
    };
    const auto& signature = function_types_.at(type.name);
    for (const auto& parameter : signature.parameters) {
      result.arguments.push_back(DescribeType(parameter.type));
    }
    result.arguments.push_back(DescribeType(signature.return_type));
    return result;
  }
  if (const auto found = generic_arguments_.find(type.name); found != generic_arguments_.end()) {
    TypeName result{
        .name = {},
        .location = {},
        .kind = TypeName::Kind::Generic,
        .arguments = {},
        .parameter = {},
    };
    switch (type.kind) {
      case Type::Kind::Map:
        result.name = std::string(kMapTypeName);
        break;
      case Type::Kind::Set:
        result.name = std::string(kSetTypeName);
        break;
      case Type::Kind::Future:
        result.name = std::string(kFutureTypeName);
        break;
      case Type::Kind::Completer:
        result.name = std::string(kCompleterTypeName);
        break;
      default:
        break;
    }
    for (const auto& argument : found->second) {
      result.arguments.push_back(DescribeType(argument));
    }
    return result;
  }
  return specializer_->DescribeType({
      .name = std::string(type.name),
      .location = {},
      .kind = TypeName::Kind::Named,
      .arguments = {},
      .parameter = {},
  });
}

TypeChecker::Type TypeChecker::ResolveInferenceContext(const TypeName& pattern,
                                                       const TypeInference& inference) {
  if (const auto resolved = inference.Substitute(pattern)) {
    return ResolveType(*resolved, VoidTypePolicy::Allowed);
  }
  if (pattern.kind != TypeName::Kind::Function) {
    return InvalidType();
  }
  FunctionInfo context;
  for (std::size_t index = 0; index + 1 < pattern.arguments.size(); ++index) {
    const auto parameter = ResolveInferenceContext(pattern.arguments.at(index), inference);
    if (!IsValid(parameter)) {
      return InvalidType();
    }
    const auto name = std::to_string(index);
    context.AddParameter(name, parameter);
  }
  context.return_type = ResolveInferenceContext(pattern.arguments.back(), inference);
  return FunctionType(context);
}

void TypeChecker::ConstrainInferenceContext(TypeInference& inference,
                                            const TypeName& result,
                                            const Type* expected) {
  if (expected != nullptr && IsValid(*expected) && expected->kind != Type::Kind::Dynamic) {
    const auto& produced =
        expected->kind != Type::Kind::ReactiveRead && result.name == kReactiveReadTypeName
            ? result.arguments.front()
            : result;
    inference.Constrain(produced, DescribeType(*expected), TypeInference::Evidence::Context);
  }
}

bool TypeChecker::CanInferInvocation(const Expression& expression, const Type* expected) {
  const auto& callee = *expression.callee;
  if (!callee.type_arguments.empty()) {
    return true;
  }
  if (callee.kind == Expression::Kind::Name &&
      (callee.text == kMapTypeName || callee.text == kSetTypeName ||
       callee.text == kCompleterTypeName)) {
    return expected != nullptr;
  }
  const auto* source = GenericSignature(callee);
  return source == nullptr || CanInferGenericInvocation(expression, expected, *source);
}

bool TypeChecker::CanInferGenericInvocation(const Expression& expression,
                                            const Type* expected,
                                            const InferenceSignature& source) {
  if (!expression.callee->type_arguments.empty()) {
    return true;
  }
  auto inference = MakeInference(source.type_parameters);
  ConstrainInferenceContext(inference, source.return_type, expected);
  std::vector<TypeName> inputs;
  std::size_t positional = 0;
  for (const auto& argument : expression.arguments) {
    auto parameter = source.parameters.end();
    if (argument.name.empty()) {
      if (positional < source.parameters.size()) {
        parameter = source.parameters.begin() + static_cast<std::ptrdiff_t>(positional++);
      }
    } else {
      parameter =
          std::ranges::find(source.parameters, argument.name, &InferenceSignature::Parameter::name);
    }
    if (parameter == source.parameters.end()) {
      continue;
    }
    const auto& callback = UnwrapNullablePattern(parameter->type);
    if (callback.kind == TypeName::Kind::Function && argument.value->IsOmittedParameterLambda()) {
      inputs.push_back(callback.arguments.back());
    } else if (CanCheckExpression(*argument.value, nullptr)) {
      inputs.push_back(parameter->type);
    }
  }
  return inference.CanResolveFrom(inputs);
}

bool TypeChecker::CanCheckExpression(const Expression& expression, const Type* expected) {
  if (prepared_expressions_.contains(&expression)) {
    return true;
  }
  if (expected != nullptr && expected->kind == Type::Kind::ReactiveRead &&
      expression.kind != Expression::Kind::Conditional &&
      expression.kind != Expression::Kind::Match) {
    const auto read = MakeReactiveReadExpectation(*expected);
    const auto* source =
        expression.kind == Expression::Kind::Call ? GenericSignature(*expression.callee) : nullptr;
    expected = ProjectReactiveReadContext(read, source);
    if (source != nullptr) {
      return CanInferGenericInvocation(expression, expected, *source);
    }
  }
  const bool function_context = expected != nullptr && expected->kind == Type::Kind::Function;
  switch (expression.kind) {
    case Expression::Kind::NullSafeChain:
      return CanCheckExpression(*expression.right, expected);
    case Expression::Kind::Conditional:
      return CanCheckExpression(*expression.left, expected) ||
             CanCheckExpression(*expression.right, expected);
    case Expression::Kind::Binary:
      return expression.operation != TokenKind::QuestionQuestion ||
             (CanCheckExpression(*expression.left, expected) &&
              CanCheckExpression(*expression.right, expected));
    case Expression::Kind::Match:
      return std::ranges::any_of(expression.arms, [&](const auto& arm) {
        return CanCheckExpression(*arm.value, expected);
      });
    case Expression::Kind::Await: {
      const auto context =
          expected != nullptr ? MakeFutureType(expression, *expected) : InvalidType();
      return CanCheckExpression(*expression.operand, IsValid(context) ? &context : nullptr);
    }
    case Expression::Kind::Lambda:
      return function_context ||
             std::ranges::all_of(expression.function->parameters, [](const Parameter& parameter) {
               return parameter.type.kind != TypeName::Kind::Inferred || parameter.initializer;
             });
    case Expression::Kind::ArrayLiteral:
      return expected != nullptr ||
             (!expression.elements.empty() &&
              std::ranges::all_of(expression.elements, [&](const auto& element) {
                return CanCheckExpression(*element, nullptr);
              }));
    case Expression::Kind::MapLiteral:
      return (expected != nullptr && expected->kind == Type::Kind::Map) ||
             (!expression.entries.empty() &&
              std::ranges::all_of(expression.entries, [&](const auto& entry) {
                return entry.key && entry.value && CanCheckExpression(*entry.key, nullptr) &&
                       CanCheckExpression(*entry.value, nullptr);
              }));
    case Expression::Kind::Name:
      return LookupLocal(expression.text) != nullptr ||
             specializer_->FunctionTemplate(expression.text) == nullptr ||
             !expression.type_arguments.empty() || function_context;
    case Expression::Kind::Member:
      return CanCheckMemberValue(expression, expected);
    case Expression::Kind::Call:
      return CanInferInvocation(expression, expected);
    default:
      return true;
  }
}

TypeChecker::Type TypeChecker::CheckCallback(const Expression& expression,
                                             FunctionInfo context,
                                             CallbackArity arity,
                                             CallbackPresence presence,
                                             CallbackParameters parameters) {
  // 函数体检查可能重排或移除临时签名；接管上下文，跨检查持有独立契约。
  const auto contract = std::move(context);
  auto signature = contract;
  PrepareInferenceReceiver(expression);
  if (arity == CallbackArity::Prefix) {
    if (const auto count = CallbackParameterCount(expression);
        count && *count <= signature.parameters.size()) {
      signature.parameters.resize(*count);
    }
  }
  Type actual;
  if (expression.kind == Expression::Kind::Lambda) {
    actual = CompleteExpressionCheck(expression, CheckLambdaWithSignature(expression, &signature));
  } else if (arity == CallbackArity::Prefix && CanCheckExpression(expression, nullptr)) {
    actual = CheckValueExpression(expression);
  } else {
    const auto shape =
        MakeFunctionType(signature.parameters, signature.return_type, signature.narrowed_parameter,
                         signature.false_narrowed_parameter);
    const bool temporary = !IsValid(signature.return_type) && !function_types_.contains(shape.name);
    auto expected =
        RegisterFunctionType(shape, signature.parameters, signature.return_type,
                             signature.narrowed_parameter, signature.false_narrowed_parameter);
    if (presence == CallbackPresence::Optional) {
      expected = temporary ? MakeNullableType(expected) : NullableType(expected);
    }
    actual = CheckValueExpression(expression, &expected);
    if (temporary && NonNullableTypeName(actual) != shape.name) {
      function_types_.erase(shape.name);
      types_.erase(shape.name);
    }
  }
  if (presence == CallbackPresence::Optional && actual.kind == Type::Kind::Null) {
    return actual;
  }
  if (actual.kind != Type::Kind::Function ||
      (actual.nullable && presence == CallbackPresence::Required)) {
    AddDiagnostic(expression.location, "callback must be a non-null function");
    return InvalidType();
  }
  CheckCallbackContract(expression, actual, contract, arity, parameters);
  return actual;
}

void TypeChecker::CheckCallbackContract(const Expression& expression,
                                        const Type& actual,
                                        const FunctionInfo& context,
                                        CallbackArity arity,
                                        CallbackParameters parameters) {
  const auto& checked = function_types_.at(NonNullable(actual).name);
  if ((arity == CallbackArity::Exact && checked.parameters.size() != context.parameters.size()) ||
      checked.parameters.size() > context.parameters.size()) {
    AddDiagnostic(expression.location, "callback parameter count does not match");
    return;
  }
  for (std::size_t index = 0;
       parameters == CallbackParameters::Assignable && index < checked.parameters.size(); ++index) {
    const auto& parameter = checked.parameters.at(index).type;
    const auto& argument = context.parameters.at(index).type;
    if (!CanAssign(parameter, argument)) {
      AddDiagnostic(expression.location, "callback parameter type does not match");
    }
    DiagnoseDynamicConversion(expression, parameter, argument);
  }
}

std::optional<TypeInference> TypeChecker::CreateInference(
    const InferenceSignature& source,
    SourceLocation location,
    const Type* expected,
    std::span<const TypeName> explicit_arguments) {
  auto inference = MakeInference(source.type_parameters);
  if (!explicit_arguments.empty() && explicit_arguments.size() != source.type_parameters.size()) {
    AddDiagnostic(location, "generic argument count does not match type parameter count");
    return std::nullopt;
  }
  for (std::size_t index = 0; index < explicit_arguments.size(); ++index) {
    const auto type = ResolveType(explicit_arguments[index], VoidTypePolicy::Allowed);
    if (!IsValid(type)) {
      return std::nullopt;
    }
    inference.Constrain(ParameterTypeName(source.type_parameters.at(index), location),
                        DescribeType(type), TypeInference::Evidence::Explicit);
  }
  ConstrainInferenceContext(inference, source.return_type, expected);
  return inference;
}

std::optional<TypeInference> TypeChecker::CreateFutureInference(const Expression& expression,
                                                                const Type* expected) {
  InferenceSignature source;
  source.type_parameters = {IntrinsicTypeParameter("$Value")};
  source.return_type = {
      .name = std::string(kFutureTypeName),
      .location = expression.location,
      .kind = TypeName::Kind::Generic,
      .arguments = {IntrinsicTypeVariable("$Value", expression.location)},
      .parameter = {},
  };
  const auto projected = expected != nullptr && expected->kind != Type::Kind::Dynamic &&
                                 expected->kind != Type::Kind::Future
                             ? MakeFutureType(expression, *expected)
                             : InvalidType();
  auto inference =
      CreateInference(source, expression.location, IsValid(projected) ? &projected : expected,
                      expression.callee->type_arguments);
  if (inference) {
    const auto payload = ResolveInferenceContext(source.return_type.arguments.front(), *inference);
    if (payload.kind == Type::Kind::Future) {
      AddDiagnostic(expression.location, "Future payload types must be flattened");
      return std::nullopt;
    }
  }
  return inference;
}

TypeChecker::Type TypeChecker::InferFutureResult(const Expression& expression,
                                                 TypeInference& inference,
                                                 const Type* actual) {
  const auto variable = IntrinsicTypeVariable("$Value", expression.location);
  const auto context = ResolveInferenceContext(variable, inference);
  Type produced;
  const bool dynamic_value = actual != nullptr && actual->kind == Type::Kind::Dynamic &&
                             expression.callee->text == "value";
  if (actual != nullptr && actual->kind == Type::Kind::Null && IsValid(context)) {
    if (!CanAssign(context, *actual)) {
      AddDiagnostic(expression.location, "null Future value requires a nullable payload type");
      return InvalidType();
    }
    return MakeFutureType(expression, context);
  }
  if (actual != nullptr) {
    produced = MakeFutureType(expression, *actual);
    if (!IsValid(produced)) {
      return InvalidType();
    }
    if (dynamic_value && IsValid(context)) {
      DiagnoseDynamicConversion(*expression.arguments.front().value, context, *actual);
    } else {
      inference.Constrain(variable, DescribeType(generic_arguments_.at(produced.name).front()),
                          TypeInference::Evidence::Argument);
    }
  } else if (!IsValid(context)) {
    // Future.error 没有成功值，缺少目标类型时按公开契约产生 Future<void>。
    inference.Constrain(variable, DescribeType(types_.at(kVoidTypeName)),
                        TypeInference::Evidence::Context);
  }
  const auto solution = inference.Solve();
  if (!solution) {
    DiagnoseInferenceFailure(solution.error(), expression.location);
    return InvalidType();
  }
  const auto payload = ResolveType(solution->Substitute(variable), VoidTypePolicy::Allowed);
  const auto result = MakeFutureType(expression, payload);
  if (IsValid(produced) && IsValid(result) && !dynamic_value && !CanAssign(result, produced)) {
    AddDiagnostic(expression.location, "Future result does not match its type argument");
  }
  return result;
}

TypeChecker::Type TypeChecker::CheckInferenceArgument(const Expression& expression,
                                                      const TypeName& pattern,
                                                      const Type& context,
                                                      TypeInference& inference,
                                                      InferenceCallbacks callbacks) {
  const auto arity =
      callbacks == InferenceCallbacks::Prefix ? CallbackArity::Prefix : CallbackArity::Exact;
  const auto parameter_type =
      !IsValid(context) && callbacks == InferenceCallbacks::AdaptDeclaredArity
          ? InferContextualCallback(expression, pattern, inference)
          : context;
  const auto* expected = IsValid(parameter_type) ? &parameter_type : nullptr;
  Type actual;
  if (expected == nullptr && IsReactiveReadPattern(pattern)) {
    actual = CheckReactiveRead(expression, {});
  } else if (expected != nullptr && expected->kind == Type::Kind::Function) {
    actual =
        CheckCallback(expression, function_types_.at(NonNullableTypeName(*expected)), arity,
                      expected->nullable ? CallbackPresence::Optional : CallbackPresence::Required);
  } else {
    actual = expected == nullptr && pattern.kind != TypeName::Kind::Parameter
                 ? CheckValueExpression(expression)
                 : CheckExpression(expression, expected);
  }
  if (!IsValid(actual)) {
    return actual;
  }
  auto matched = pattern;
  const auto described = DescribeType(actual);
  if (arity == CallbackArity::Prefix && matched.kind == TypeName::Kind::Function &&
      described.kind == TypeName::Kind::Function &&
      described.arguments.size() < matched.arguments.size()) {
    auto returned = matched.arguments.back();
    matched.arguments.resize(described.arguments.size());
    matched.arguments.back() = std::move(returned);
  }
  inference.Constrain(matched, described,
                      arity == CallbackArity::Prefix && pattern.kind == TypeName::Kind::Function
                          ? TypeInference::Evidence::Callback
                          : TypeInference::Evidence::Argument);
  return actual;
}

TypeChecker::Type TypeChecker::InferContextualCallback(const Expression& expression,
                                                       const TypeName& pattern,
                                                       TypeInference& inference) {
  if (pattern.kind != TypeName::Kind::Function) {
    return InvalidType();
  }
  const auto count = pattern.arguments.size() - 1;
  const auto* declared = DeclaredCallback(expression);
  if (declared == nullptr || count >= declared->parameters.size() ||
      !AcceptsDeclaredCallbackArity(*declared, count)) {
    return InvalidType();
  }
  // 具名实参可能先于载荷出现。已声明回调的可见签名可先约束载荷类型。
  const auto callback = CallbackTypeForArity(*declared, count);
  inference.Constrain(pattern, DescribeType(callback), TypeInference::Evidence::Argument);
  return ResolveInferenceContext(pattern, inference);
}

bool TypeChecker::IsReactiveReadPattern(const TypeName& pattern) {
  const auto& value = UnwrapNullablePattern(pattern);
  return value.name == kReactiveReadTypeName;
}

bool TypeChecker::HasReactiveReadPattern(const TypeName& pattern, const TypeInference* inference) {
  if (IsReactiveReadPattern(pattern)) {
    return true;
  }
  if (pattern.kind == TypeName::Kind::Parameter) {
    const auto* inferred =
        inference != nullptr ? inference->InferredType(pattern.parameter) : nullptr;
    return inferred != nullptr && HasReactiveReadPattern(*inferred, nullptr);
  }
  if (pattern.kind == TypeName::Kind::Nullable || pattern.kind == TypeName::Kind::Array ||
      pattern.kind == TypeName::Kind::ReactiveList || pattern.name == kMapTypeName) {
    return std::ranges::any_of(pattern.arguments, [&](const auto& argument) {
      return HasReactiveReadPattern(argument, inference);
    });
  }
  return false;
}

void TypeChecker::ConstrainOmittedLambdaReturn(const Expression& expression,
                                               const TypeName& returned,
                                               TypeInference& inference) {
  // 被忽略的入参不提供类型证据；只借用返回上下文，求解后再补齐可调用签名。
  FunctionInfo partial;
  partial.return_type = ResolveInferenceContext(returned, inference);
  const auto& signature = CheckLambdaBody(expression, &partial).signature;
  inference.Constrain(returned, DescribeType(signature.return_type),
                      TypeInference::Evidence::Argument);
}

TypeChecker::OmittedLambdaContext TypeChecker::VisitOmittedLambdaContexts(
    const Expression& expression,
    const TypeName& pattern,
    TypeInference* inference) {
  using Context = OmittedLambdaContext;
  const auto& value = UnwrapNullablePattern(pattern);
  if (value.kind != TypeName::Kind::Function && value.kind != TypeName::Kind::Array &&
      value.name != kMapTypeName) {
    return Context::Absent;
  }
  switch (expression.kind) {
    case Expression::Kind::Lambda:
      if (!expression.IsOmittedParameterLambda() || value.kind != TypeName::Kind::Function) {
        return Context::Absent;
      }
      if (inference != nullptr) {
        ConstrainOmittedLambdaReturn(expression, value.arguments.back(), *inference);
      }
      return Context::Present;
    case Expression::Kind::ArrayLiteral:
      return VisitOmittedLambdaArray(expression, value, inference);
    case Expression::Kind::MapLiteral:
      return VisitOmittedLambdaMap(expression, value, inference);
    case Expression::Kind::Conditional:
    case Expression::Kind::Match:
      return VisitOmittedLambdaBranches(expression, value, inference);
    case Expression::Kind::NullSafeChain:
      return VisitOmittedLambdaContexts(*expression.right, value, inference);
    case Expression::Kind::Binary: {
      if (expression.operation != TokenKind::QuestionQuestion) {
        return Context::Absent;
      }
      auto outcome = Context::Absent;
      VisitOmittedLambdaChild(expression.left.get(), value, inference, outcome);
      if (outcome != Context::Present || inference != nullptr) {
        VisitOmittedLambdaChild(expression.right.get(), value, inference, outcome);
      }
      return outcome;
    }
    default:
      return Context::Absent;
  }
}

TypeChecker::OmittedLambdaContext TypeChecker::VisitOmittedLambdaArray(const Expression& expression,
                                                                       const TypeName& pattern,
                                                                       TypeInference* inference) {
  using Context = OmittedLambdaContext;
  if (pattern.kind != TypeName::Kind::Array) {
    return Context::Absent;
  }
  auto outcome = Context::Absent;
  for (const auto& element : expression.elements) {
    VisitOmittedLambdaChild(element.get(), pattern.arguments.front(), inference, outcome);
    if (outcome == Context::Present && inference == nullptr) {
      break;
    }
  }
  return outcome;
}

TypeChecker::OmittedLambdaContext TypeChecker::VisitOmittedLambdaMap(const Expression& expression,
                                                                     const TypeName& pattern,
                                                                     TypeInference* inference) {
  using Context = OmittedLambdaContext;
  if (pattern.name != kMapTypeName) {
    return Context::Absent;
  }
  auto outcome = Context::Absent;
  for (const auto& entry : expression.entries) {
    VisitOmittedLambdaChild(entry.key.get(), pattern.arguments.front(), inference, outcome);
    if (outcome == Context::Present && inference == nullptr) {
      break;
    }
    VisitOmittedLambdaChild(entry.value.get(), pattern.arguments.back(), inference, outcome);
    if (outcome == Context::Present && inference == nullptr) {
      break;
    }
  }
  return outcome;
}

void TypeChecker::VisitOmittedLambdaChild(const Expression* child,
                                          const TypeName& pattern,
                                          TypeInference* inference,
                                          OmittedLambdaContext& outcome) {
  if (child != nullptr &&
      VisitOmittedLambdaContexts(*child, pattern, inference) == OmittedLambdaContext::Present) {
    outcome = OmittedLambdaContext::Present;
  }
}

TypeChecker::OmittedLambdaContext TypeChecker::VisitOmittedLambdaBranches(
    const Expression& expression,
    const TypeName& pattern,
    TypeInference* inference) {
  using Context = OmittedLambdaContext;
  auto outcome = Context::Absent;
  const auto visit = [&](const Expression& branch) {
    if (VisitOmittedLambdaContexts(branch, pattern, inference) == Context::Present) {
      outcome = Context::Present;
    }
  };
  const auto& selector = *expression.operand;
  if (expression.kind == Expression::Kind::Conditional) {
    const auto branch = [&](const Expression& value, ConditionTruth truth) {
      if (inference == nullptr) {
        visit(value);
      } else {
        const auto checkpoint = BeginRefinedBranch(selector, truth);
        visit(value);
        refinements_.Discard(checkpoint);
      }
    };
    branch(*expression.left, ConditionTruth::AlwaysTrue);
    if (outcome == Context::Absent || inference != nullptr) {
      branch(*expression.right, ConditionTruth::AlwaysFalse);
    }
    return outcome;
  }
  if (inference != nullptr) {
    EnsurePreparedMatch(expression);
  }
  for (std::size_t index = 0; index < expression.arms.size(); ++index) {
    const auto& arm = expression.arms[index];
    if (inference == nullptr) {
      visit(*arm.value);
      if (outcome == Context::Present) {
        break;
      }
    } else {
      const auto checkpoint = refinements_.BeginBranch();
      BeginScope();
      const auto& prepared = prepared_matches_.at(&expression)[index];
      EnterPreparedMatchArm(selector, prepared);
      visit(*arm.value);
      EndScope();
      refinements_.Discard(checkpoint);
    }
  }
  return outcome;
}

std::optional<TypeChecker::Type> TypeChecker::CheckDeferredInferenceArgument(
    const Expression& expression,
    const TypeName& pattern,
    TypeInference& inference,
    InferenceCallbacks callbacks,
    DeferredInferenceArgument& deferred) {
  auto current = std::move(refinements_);
  refinements_ = std::move(deferred.snapshot);
  auto context = ResolveInferenceContext(pattern, inference);
  const bool contextual = deferred.omitted != OmittedLambdaContext::Absent;
  if (deferred.omitted == OmittedLambdaContext::Present && !IsValid(context)) {
    VisitOmittedLambdaContexts(expression, pattern, &inference);
    deferred.omitted = OmittedLambdaContext::Inferred;
    context = ResolveInferenceContext(pattern, inference);
  }
  std::optional<Type> result;
  if ((!contextual || IsValid(context)) &&
      CanCheckExpression(expression, IsValid(context) ? &context : nullptr)) {
    result = CheckInferenceArgument(expression, pattern, context, inference, callbacks);
  } else {
    deferred.snapshot = std::move(refinements_);
  }
  refinements_ = std::move(current);
  return result;
}

std::vector<std::optional<TypeChecker::Type>> TypeChecker::CheckInferenceArguments(
    std::span<const Expression* const> expressions,
    std::span<const TypeName> patterns,
    TypeInference& inference,
    InferenceCallbacks callbacks) {
  std::vector<std::optional<Type>> result(expressions.size());
  std::vector<DeferredInferenceArgument> deferred(expressions.size());
  for (std::size_t index = 0; index < expressions.size(); ++index) {
    const auto& expression = *expressions[index];
    const auto& pattern = patterns[index];
    const auto preparation = refinements_.BeginBranch();
    // 预先检查 receiver 会让稍后生成的读取闭包丢失该 receiver 的词法捕获。
    if (!HasReactiveReadPattern(pattern, &inference)) {
      PrepareInferenceReceiver(expression);
    }
    auto& argument = deferred[index];
    argument.omitted = VisitOmittedLambdaContexts(expression, pattern, nullptr);
    const bool ready =
        argument.omitted == OmittedLambdaContext::Absent && CanCheckExpression(expression, nullptr);
    const auto effects = refinements_.Capture(preparation);
    if (!ready) {
      argument.snapshot = refinements_.Snapshot();
    }
    refinements_.Apply(effects);
    if (ready) {
      const auto context = ResolveInferenceContext(pattern, inference);
      result.at(index) = CheckInferenceArgument(expression, pattern, context, inference, callbacks);
    } else {
      // 延迟的是静态类型求解，不是源码中的效果；后续实参不能沿用已失效的收窄。
      InvalidateAssignments(expression);
    }
  }
  bool progress = true;
  while (progress) {
    progress = false;
    for (std::size_t index = 0; index < expressions.size(); ++index) {
      if (result.at(index)) {
        continue;
      }
      const auto& expression = *expressions[index];
      const auto& pattern = patterns[index];
      auto& argument = result.at(index);
      auto& pending = deferred[index];
      const auto previous_context = pending.omitted;
      argument = CheckDeferredInferenceArgument(expression, pattern, inference, callbacks, pending);
      progress |= argument.has_value() || previous_context != pending.omitted;
    }
  }
  return result;
}

std::optional<TypeChecker::InferredCall> TypeChecker::InferInvocation(
    const InferenceSignature& source,
    const Expression& expression,
    const Type* expected,
    std::span<const TypeName> explicit_arguments,
    InferenceCallbacks callbacks) {
  auto created = CreateInference(source, expression.location, expected, explicit_arguments);
  if (!created) {
    return std::nullopt;
  }
  auto& inference = *created;
  InferredCall result;
  result.arguments.resize(expression.arguments.size());
  result.signature.optional_parameters = source.optional_parameters;
  for (const auto& parameter : source.parameters) {
    result.signature.AddParameter(parameter.name, {});
    result.signature.parameters.back().has_default = parameter.has_default;
  }
  std::vector<const Expression*> arguments;
  std::vector<TypeName> patterns;
  std::size_t positional = 0;
  for (const auto& argument : expression.arguments) {
    const auto parameter = CallParameterIndex(result.signature, argument, positional);
    if (!parameter) {
      return std::nullopt;
    }
    arguments.push_back(argument.value.get());
    patterns.push_back(source.parameters.at(*parameter).type);
    if (argument.name.empty()) {
      ++positional;
    }
  }
  result.arguments = CheckInferenceArguments(arguments, patterns, inference, callbacks);
  const auto remaining =
      std::ranges::count_if(result.arguments, [](const auto& type) { return !type; });
  const auto solution = inference.Solve();
  if (!solution) {
    DiagnoseInferenceFailure(solution.error(), expression.location);
    return std::nullopt;
  }
  if (remaining != 0) {
    AddDiagnostic(expression.location, "cannot infer argument types from this call context");
    return std::nullopt;
  }
  for (const auto& parameter : source.type_parameters) {
    result.type_arguments.push_back(
        solution->Substitute(ParameterTypeName(parameter, expression.location)));
  }
  result.signature.return_type =
      ResolveType(solution->Substitute(source.return_type), VoidTypePolicy::Allowed);
  for (std::size_t index = 0; index < source.parameters.size(); ++index) {
    result.signature.parameters.at(index).type = ResolveType(
        solution->Substitute(source.parameters.at(index).type), VoidTypePolicy::Forbidden);
  }
  return result;
}

TypeChecker::Type TypeChecker::InferConstruction(const Expression& expression,
                                                 const Type* expected,
                                                 std::string_view name,
                                                 std::span<const TypeParameter> parameters) {
  InferenceSignature source;
  source.type_parameters.assign(parameters.begin(), parameters.end());
  source.return_type = {
      .name = std::string(name),
      .location = expression.location,
      .kind = TypeName::Kind::Generic,
      .arguments = {},
      .parameter = {},
  };
  for (const auto& parameter : parameters) {
    source.return_type.arguments.push_back(ParameterTypeName(parameter, expression.location));
  }
  const auto inferred =
      InferInvocation(source, expression, expected, expression.callee->type_arguments);
  return inferred ? CheckFunctionCall(inferred->signature, expression, inferred->arguments)
                  : InvalidType();
}

const TypeChecker::InferenceSignature* TypeChecker::GenericSignature(const Expression& callee) {
  if (callee.kind == Expression::Kind::Member) {
    const auto source = InferenceMethod(callee);
    // 上下文探测只读声明。需根据实参消歧的调用由静态调用检查完成绑定。
    const auto* method =
        source.overloads.empty()
            ? source.declaration
            : SelectOverload(source.overloads, callee.type_arguments.size()).declaration;
    return method == nullptr || method->type_parameters.empty()
               ? nullptr
               : &FunctionInferenceSignature(*method);
  }
  if (callee.kind != Expression::Kind::Name || LookupLocal(callee.text) != nullptr) {
    return nullptr;
  }
  const auto* function = specializer_->FunctionTemplate(callee.text);
  if (function != nullptr) {
    return &FunctionInferenceSignature(*function);
  }
  const auto found = constructor_inference_signatures_.find(&callee);
  if (found != constructor_inference_signatures_.end()) {
    return &found->second;
  }
  const auto* owner = specializer_->ClassTemplate(callee.text);
  const auto* alias = specializer_->AliasTemplate(callee.text);
  if (owner == nullptr && alias == nullptr) {
    return nullptr;
  }
  InferenceSignature source;
  source.type_parameters = alias != nullptr ? alias->type_parameters : owner->type_parameters;
  source.return_type = {
      .name = callee.text,
      .location = callee.location,
      .kind = TypeName::Kind::Generic,
      .arguments = {},
      .parameter = {},
  };
  for (const auto& parameter : source.type_parameters) {
    source.return_type.arguments.push_back(ParameterTypeName(parameter, callee.location));
  }
  source.return_type = specializer_->ExpandAlias(std::move(source.return_type));
  if (alias != nullptr) {
    owner = specializer_->ClassTemplate(source.return_type.name);
  }
  if (owner == nullptr) {
    if (source.return_type.kind == TypeName::Kind::Generic &&
        (source.return_type.name == kMapTypeName || source.return_type.name == kSetTypeName)) {
      return &constructor_inference_signatures_.emplace(&callee, std::move(source)).first->second;
    }
    AddDiagnostic(callee.location, "type alias does not name a constructible type");
    return nullptr;
  }
  if (source.return_type.kind != TypeName::Kind::Generic ||
      source.return_type.arguments.size() != owner->type_parameters.size()) {
    AddDiagnostic(callee.location, "generic argument count does not match type parameter count");
    return nullptr;
  }
  SetConstructorParameters(*owner, source);
  TypeSubstitutions substitution;
  for (std::size_t index = 0; index < owner->type_parameters.size(); ++index) {
    substitution.emplace(owner->type_parameters.at(index).identity,
                         source.return_type.arguments.at(index));
  }
  for (auto& parameter : source.parameters) {
    parameter.type = SubstituteTypeName(std::move(parameter.type), substitution);
  }
  NormalizeInferenceSignature(source);
  return &constructor_inference_signatures_.emplace(&callee, std::move(source)).first->second;
}

std::optional<std::vector<TypeName>> TypeChecker::InferFunctionValue(
    const InferenceSignature& source,
    const Expression& callee,
    const Type* expected) {
  const bool context = expected != nullptr && expected->kind == Type::Kind::Function;
  if (!context && callee.type_arguments.empty()) {
    AddDiagnostic(callee.location, "generic function value requires a function type context");
    return std::nullopt;
  }
  TypeName signature{
      .name = {},
      .location = callee.location,
      .kind = TypeName::Kind::Function,
      .arguments = {},
      .parameter = {},
  };
  const auto count = context ? function_types_.at(NonNullable(*expected).name).parameters.size()
                             : source.parameters.size();
  signature.arguments.reserve(count + 1);
  for (std::size_t index = 0; index < std::min(count, source.parameters.size()); ++index) {
    signature.arguments.push_back(source.parameters[index].type);
  }
  signature.arguments.push_back(source.return_type);
  auto created = CreateInference(source, callee.location, nullptr, callee.type_arguments);
  if (!created) {
    return std::nullopt;
  }
  auto& inference = *created;
  if (context) {
    inference.Constrain(signature, DescribeType(NonNullable(*expected)),
                        TypeInference::Evidence::Context);
  }
  const auto solution = inference.Solve();
  if (!solution) {
    DiagnoseInferenceFailure(solution.error(), callee.location);
    return std::nullopt;
  }
  std::vector<TypeName> arguments;
  arguments.reserve(source.type_parameters.size());
  for (const auto& parameter : source.type_parameters) {
    arguments.push_back(solution->Substitute(ParameterTypeName(parameter, callee.location)));
  }
  return arguments;
}

TypeChecker::FunctionInfo TypeChecker::ResolveAppliedSignature(const InferenceSignature& source,
                                                               std::span<const TypeName> arguments,
                                                               const Expression& callee) {
  TypeSubstitutions substitutions;
  std::vector<Type> types;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const auto& argument = arguments[index];
    substitutions.emplace(source.type_parameters.at(index).identity, argument);
    types.push_back(ResolveType(argument, VoidTypePolicy::Allowed));
  }
  QueueBoundCheck(callee.text, source.type_parameters, std::move(types), callee.location);
  FunctionInfo signature;
  signature.return_type =
      ResolveType(SubstituteTypeName(source.return_type, substitutions), VoidTypePolicy::Allowed);
  for (const auto& parameter : source.parameters) {
    signature.AddParameter(
        parameter.name,
        ResolveType(SubstituteTypeName(parameter.type, substitutions), VoidTypePolicy::Forbidden));
  }
  signature.optional_parameters = source.optional_parameters;
  for (std::size_t index = 0; index < source.parameters.size(); ++index) {
    signature.parameters[index].has_default = source.parameters[index].has_default;
  }
  return signature;
}

TypeChecker::Type TypeChecker::InstantiateGeneric(const Expression& callee,
                                                  const Expression* call,
                                                  const Type* expected) {
  const auto* source_signature = GenericSignature(callee);
  if (source_signature == nullptr) {
    return InvalidType();
  }
  const auto& source = *source_signature;
  std::vector<TypeName> arguments;
  std::vector<std::optional<Type>> checked_arguments;
  if (call != nullptr) {
    auto inferred = InferInvocation(source, *call, expected, callee.type_arguments);
    if (!inferred) {
      return InvalidType();
    }
    arguments = inferred->type_arguments;
    const auto result = inferred->signature.return_type;
    if (specializer_->FunctionTemplate(callee.text) == nullptr) {
      facts_.generic_applications.insert_or_assign(&callee, result.name);
      if (result.kind == Type::Kind::Map || result.kind == Type::Kind::Set) {
        facts_.collection_constructions.insert(call);
        return CheckFunctionCall(inferred->signature, *call, inferred->arguments);
      }
      return result.kind == Type::Kind::Class
                 ? CheckClassConstruction(classes_.at(result.name), *call, inferred->arguments)
                 : InvalidType();
    }
    checked_arguments = std::move(inferred->arguments);
  } else {
    auto inferred = InferFunctionValue(source, callee, expected);
    if (!inferred) {
      return InvalidType();
    }
    arguments = std::move(*inferred);
  }
  return CheckGenericApplication(callee, call, expected, source, std::move(arguments),
                                 checked_arguments);
}

TypeChecker::Type TypeChecker::CheckGenericApplication(
    const Expression& callee,
    const Expression* call,
    const Type* expected,
    const InferenceSignature& source,
    std::vector<TypeName> arguments,
    std::span<const std::optional<Type>> checked_arguments) {
  for (auto& argument : arguments) {
    const auto type = ResolveType(argument, VoidTypePolicy::Allowed);
    if (!IsValid(type)) {
      return InvalidType();
    }
    argument = DescribeType(type);
    argument.location = callee.location;
  }
  const auto application_kind =
      checking_definitions_ || std::ranges::any_of(arguments, HasTypeParameters)
          ? Specializer::ApplicationKind::Abstract
          : Specializer::ApplicationKind::Concrete;
  if (application_kind == Specializer::ApplicationKind::Abstract) {
    const auto signature = ResolveAppliedSignature(source, arguments, callee);
    if (call == nullptr && specializer_->FunctionTemplate(callee.text) == nullptr) {
      if (const auto constructor = classes_.find(signature.return_type.name);
          constructor != classes_.end()) {
        return CheckConstructorValue(callee, constructor->second, expected);
      }
    }
    return call != nullptr ? CheckFunctionCall(signature, *call, checked_arguments)
                           : FunctionValueType(signature, expected);
  }
  const auto name =
      specializer_->Specialize(callee.text, arguments, callee.location, application_kind);
  RegisterSpecializations();
  facts_.generic_applications.insert_or_assign(&callee, name);
  if (call == nullptr) {
    if (const auto constructor = classes_.find(name); constructor != classes_.end()) {
      return CheckConstructorValue(callee, constructor->second, expected);
    }
  }
  const auto found = functions_.find(name);
  if (found == functions_.end()) {
    return InvalidType();
  }
  return call != nullptr ? CheckFunctionCall(found->second, *call, checked_arguments)
                         : FunctionValueType(found->second, expected);
}

}  // namespace vela::frontend
