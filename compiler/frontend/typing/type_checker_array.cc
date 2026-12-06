#include "base/array_algorithm.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/builtin.h"
#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/type_inference.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {

TypeChecker::Type TypeChecker::CheckArrayAlgorithmResult(ArrayAlgorithm algorithm,
                                                         const Type& method_result,
                                                         SourceLocation location,
                                                         const Type& callback_result) {
  if (algorithm == ArrayAlgorithm::Map) {
    if (!IsValid(callback_result) || callback_result.kind == Type::Kind::Void) {
      AddDiagnostic(location, "map callback must return a value with a concrete type");
      return InvalidType();
    }
    return ArrayType(callback_result);
  }
  if (algorithm == ArrayAlgorithm::Sort) {
    if (callback_result.kind != Type::Kind::Never &&
        (callback_result.nullable ||
         (callback_result.kind != Type::Kind::Int && callback_result.kind != Type::Kind::Double))) {
      AddDiagnostic(location, "sort comparator must return int or double");
    }
    return method_result;
  }
  if (algorithm == ArrayAlgorithm::ForEach) {
    return method_result;
  }
  const Type boolean{.kind = Type::Kind::Bool, .name = kBoolTypeName};
  const auto& expected = algorithm == ArrayAlgorithm::Reduce ? method_result : boolean;
  if (!CanAssign(expected, callback_result)) {
    AddDiagnostic(location, "array callback return type does not match");
  }
  return method_result;
}

TypeChecker::Type TypeChecker::CheckArrayAlgorithmCallback(const Expression& expression,
                                                           const Type& actual,
                                                           const FunctionInfo& context,
                                                           const Type& element,
                                                           ArrayAlgorithm algorithm,
                                                           const Type& result) {
  if (actual.kind != Type::Kind::Function) {
    return InvalidType();
  }
  CheckCallbackContract(expression, actual, context, CallbackArity::Prefix,
                        CallbackParameters::Assignable);
  const auto& signature = function_types_.at(actual.name);
  const auto& callback_result = signature.return_type;
  if (algorithm == ArrayAlgorithm::Reduce) {
    DiagnoseDynamicConversion(expression, result, callback_result);
  }
  auto checked = CheckArrayAlgorithmResult(algorithm, result, expression.location, callback_result);
  const bool selects = algorithm == ArrayAlgorithm::Filter || algorithm == ArrayAlgorithm::Find;
  const auto& narrowed = signature.narrowed_parameter;
  if (selects && narrowed &&
      (element.kind == Type::Kind::Dynamic || IsSubtype(*narrowed, element))) {
    checked = algorithm == ArrayAlgorithm::Filter ? ArrayType(*narrowed) : NullableType(*narrowed);
  }
  return checked;
}

TypeChecker::Type TypeChecker::CheckArrayAlgorithm(const Expression& expression,
                                                   const Type& receiver,
                                                   ArrayAlgorithm algorithm,
                                                   const Type* expected) {
  const auto element = array_elements_.at(receiver.name);
  auto callback = ArrayCallbackSignature(algorithm, element, element);
  if (receiver.kind == Type::Kind::ReactiveList && algorithm != ArrayAlgorithm::Sort) {
    callback.parameters.back().type = receiver;
  }
  auto method = ArrayAlgorithmSignature(algorithm, callback);
  if (receiver.kind == Type::Kind::ReactiveList && algorithm == ArrayAlgorithm::Sort) {
    method.return_type = receiver;
  }
  if (algorithm == ArrayAlgorithm::Find) {
    method.return_type = NullableType(element);
  }
  facts_.call_targets.insert_or_assign(&expression, CallDescriptor{.signature = method});
  const auto& callback_parameter = method.parameters.front();
  if (expression.arguments.empty() &&
      !method.optional_parameters.contains(callback_parameter.name)) {
    return CheckFunctionCall(method, expression);
  }
  InferenceSignature source;
  source.optional_parameters = method.optional_parameters;
  auto callback_type = DescribeType(FunctionType(callback));
  const bool generic_result =
      algorithm == ArrayAlgorithm::Map || algorithm == ArrayAlgorithm::Reduce ||
      algorithm == ArrayAlgorithm::ForEach || algorithm == ArrayAlgorithm::Sort;
  const auto result_parameter = IntrinsicTypeParameter("$Result");
  const auto variable = ParameterTypeName(result_parameter, expression.location);
  if (generic_result && !expression.arguments.empty()) {
    source.type_parameters.push_back(result_parameter);
    callback_type.arguments.back() = variable;
    if (algorithm == ArrayAlgorithm::Reduce) {
      callback_type.arguments.front() = variable;
    }
  }
  source.return_type = DescribeType(method.return_type);
  if (algorithm == ArrayAlgorithm::Map) {
    source.return_type = {
        .name = {},
        .location = expression.location,
        .kind = TypeName::Kind::Array,
        .arguments = {variable},
        .parameter = {},
    };
  } else if (algorithm == ArrayAlgorithm::Reduce) {
    source.return_type = variable;
  }
  source.parameters.push_back({
      .type = std::move(callback_type),
      .name = callback_parameter.name,
      .location = expression.location,
  });
  if (algorithm == ArrayAlgorithm::Reduce) {
    source.parameters.push_back(
        {.type = variable, .name = "initialValue", .location = expression.location});
  }
  const bool selects = algorithm == ArrayAlgorithm::Filter || algorithm == ArrayAlgorithm::Find;
  auto inferred = InferInvocation(source, expression, selects ? nullptr : expected, {},
                                  InferenceCallbacks::Prefix);
  if (!inferred) {
    return InvalidType();
  }
  method.return_type = inferred->signature.return_type;
  for (std::size_t index = 0; index < inferred->arguments.size(); ++index) {
    const auto& argument = expression.arguments.at(index);
    const bool is_callback =
        (argument.name.empty() && index == 0) || argument.name == source.parameters.front().name;
    if (!is_callback) {
      continue;
    }
    const auto& actual_type = inferred->arguments.at(index);
    if (!actual_type) {
      std::unreachable();
    }
    const auto& actual = *actual_type;
    method.return_type = CheckArrayAlgorithmCallback(
        *argument.value, actual,
        function_types_.at(inferred->signature.parameters.front().type.name), element, algorithm,
        method.return_type);
    inferred->signature.parameters.front().type = actual;
  }
  inferred->signature.return_type = method.return_type;
  facts_.array_algorithms.insert_or_assign(&expression, algorithm);
  return CheckFunctionCall(inferred->signature, expression, inferred->arguments);
}

TypeChecker::Type TypeChecker::CheckArrayMethod(const Expression& expression,
                                                const Type& receiver,
                                                const Type* expected) {
  const auto& name = expression.callee->text;
  const auto element = array_elements_.at(receiver.name);
  if (name == "sort" && expression.arguments.empty() &&
      !CanFormatString(ParameterCapability(element, expression.location))) {
    AddDiagnostic(expression.location, "sort requires a comparator for this element type");
  }
  if (receiver.kind == Type::Kind::ReactiveList) {
    if (const auto algorithm = FindArrayAlgorithm(name);
        algorithm && (name == "map" || name == "filter" || name == "sort")) {
      return CheckArrayAlgorithm(expression, receiver, *algorithm, expected);
    }
    if (const auto method = ResolveReactiveListBuiltin(receiver, name, element)) {
      facts_.builtin_calls.emplace(&expression, method->operation);
      return CheckFunctionCall(method->signature, expression);
    }
    AddDiagnostic(expression.location, "unknown Reactive.list method '" + name + "'");
    return InvalidType();
  }
  if (name == kArrayJoinName) {
    const auto formatted = ParameterCapability(element, expression.location);
    if (!CanFormatString(formatted)) {
      AddDiagnostic(expression.location,
                    "join requires string, int, double, or bool elements (possibly nullable)");
      return InvalidType();
    }
    return CheckBuiltinCall(expression, Builtin::ArrayJoin);
  }
  if (const auto algorithm = FindArrayAlgorithm(name)) {
    return CheckArrayAlgorithm(expression, receiver, *algorithm, expected);
  }
  if (const auto builtin = FindArrayMethod(name)) {
    auto signature = ArrayMethodSignature(*builtin, element);
    if (signature.return_type.nullable) {
      signature.return_type = NullableType(signature.return_type);
    }
    facts_.builtin_calls.emplace(&expression, *builtin);
    return CheckFunctionCall(signature, expression);
  }
  AddDiagnostic(expression.location, "unknown array method '" + name + "'");
  return InvalidType();
}

}  // namespace vela::frontend
