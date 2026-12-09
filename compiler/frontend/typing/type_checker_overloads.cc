#include "compiler/frontend/typing/type_checker.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_inference.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {
namespace {

enum class InputComparison : std::uint8_t { Signature, Argument };

// 泛型约束、返回值和转换由选中声明的普通检查负责。
bool IsMatchingInput(const TypeName& left, const TypeName& right, InputComparison comparison) {
  if (comparison == InputComparison::Argument) {
    if (left.kind == TypeName::Kind::Parameter || right.name == kNeverTypeName ||
        right.name == kDynamicTypeName) {
      return true;
    }
  } else if (left.kind == TypeName::Kind::Parameter && right.kind == TypeName::Kind::Parameter) {
    return left.parameter.index == right.parameter.index;
  }
  return IsSameTypeConstructor(left, right) &&
         std::ranges::equal(left.arguments, right.arguments,
                            [comparison](const TypeName& pattern, const TypeName& actual) {
                              return IsMatchingInput(pattern, actual, comparison);
                            });
}

auto OverloadsWithTypeArguments(std::span<const Function* const> overloads, std::size_t count) {
  return overloads | std::views::filter([count](const Function* declaration) {
           return count == 0 ? !declaration->requires_explicit_type_arguments
                             : count == declaration->type_parameters.size();
         });
}

template <typename Parameter, typename IsOptional>
bool AcceptsCallbackArity(std::span<const Parameter> parameters,
                          std::size_t count,
                          const IsOptional& is_optional) {
  return count <= parameters.size() && std::ranges::all_of(parameters.subspan(count), is_optional);
}

}  // namespace

void TypeChecker::RegisterStaticOverload(const ClassInfo& owner, const Function& declaration) {
  if (!declaration.overload_name) {
    return;
  }
  const auto& name = *declaration.overload_name;
  auto& overloads = static_overloads_[{owner.type.name, name}];
  const auto& signature = FunctionInferenceSignature(declaration);
  if (std::ranges::any_of(overloads, [&](const auto* candidate) {
        const auto& previous = FunctionInferenceSignature(*candidate);
        return previous.type_parameters.size() == signature.type_parameters.size() &&
               std::ranges::equal(previous.parameters, signature.parameters,
                                  [](const auto& left, const auto& right) {
                                    return IsMatchingInput(left.type, right.type,
                                                           InputComparison::Signature);
                                  });
      })) {
    AddDiagnostic(declaration.location, "duplicate overload signature for '" + name + "'");
    return;
  }
  overloads.push_back(&declaration);
}

TypeChecker::OverloadSet TypeChecker::StaticOverloads(std::string_view owner,
                                                      std::string_view name) const {
  const auto found = static_overloads_.find({owner, name});
  return found == static_overloads_.end() ? OverloadSet{} : OverloadSet{found->second};
}

TypeChecker::OverloadSelection TypeChecker::SelectOverload(OverloadSet overloads,
                                                           std::size_t type_argument_count) {
  auto matching = OverloadsWithTypeArguments(overloads, type_argument_count);
  auto first = matching.begin();
  if (first == matching.end()) {
    return {};
  }
  const auto* declaration = *first;
  return ++first == matching.end() ? OverloadSelection{.declaration = declaration}
                                   : OverloadSelection{.ambiguous = true};
}

bool TypeChecker::CanCheckMemberValue(const Expression& member, const Type* expected) {
  if (expected != nullptr && expected->kind == Type::Kind::Function) {
    return true;
  }
  const auto source = InferenceMethod(member);
  if (source.overloads.empty()) {
    return !member.type_arguments.empty() || source.declaration == nullptr;
  }
  const auto selected = SelectOverload(source.overloads, member.type_arguments.size());
  return !selected.ambiguous &&
         (selected.declaration == nullptr || !member.type_arguments.empty() ||
          selected.declaration->type_parameters.empty());
}

std::optional<std::size_t> TypeChecker::OverloadArity(OverloadSet overloads,
                                                      std::size_t type_argument_count) {
  std::optional<std::size_t> count;
  for (const auto* candidate : OverloadsWithTypeArguments(overloads, type_argument_count)) {
    const auto arity = candidate->parameters.size();
    if (count && *count != arity) {
      return std::nullopt;
    }
    count = arity;
  }
  return count;
}

bool TypeChecker::AcceptsLambdaArity(const Function& lambda, std::size_t count) {
  return lambda.omits_parameters ||
         AcceptsCallbackArity(std::span(lambda.parameters), count, [](const auto& parameter) {
           return parameter.initializer != nullptr;
         });
}

bool TypeChecker::AcceptsDeclaredCallbackArity(const FunctionInfo& declaration, std::size_t count) {
  return AcceptsCallbackArity(std::span(declaration.parameters), count, [&](const auto& parameter) {
    return declaration.optional_parameters.contains(parameter.name);
  });
}

const TypeChecker::FunctionInfo* TypeChecker::DeclaredCallback(const Expression& expression) const {
  return expression.kind == Expression::Kind::Name && LookupLocal(expression.text) == nullptr
             ? FindFunction(expression.text)
             : nullptr;
}

TypeChecker::Type TypeChecker::CallbackTypeForArity(const FunctionInfo& declaration,
                                                    std::size_t count) {
  return FunctionType(std::span(declaration.parameters).first(count), declaration.return_type,
                      declaration.narrowed_parameter, declaration.false_narrowed_parameter);
}

bool TypeChecker::AcceptsOverloadCallback(const Expression& expression, std::size_t count) {
  using Kind = Expression::Kind;
  switch (expression.kind) {
    case Kind::Lambda:
      return AcceptsLambdaArity(*expression.function, count);
    case Kind::Name:
      if (const auto* local = LookupLocal(expression.text)) {
        const auto& type = local->type;
        return type.kind != Type::Kind::Function ||
               function_types_.at(NonNullableTypeName(type)).parameters.size() == count;
      }
      if (const auto* declared = FindFunction(expression.text)) {
        return AcceptsDeclaredCallbackArity(*declared, count);
      }
      break;
    case Kind::Conditional:
    case Kind::Binary:
      if (expression.kind == Kind::Conditional ||
          expression.operation == TokenKind::QuestionQuestion) {
        return AcceptsOverloadCallback(*expression.left, count) &&
               AcceptsOverloadCallback(*expression.right, count);
      }
      break;
    case Kind::Match:
      return std::ranges::all_of(expression.arms, [&](const auto& arm) {
        return AcceptsOverloadCallback(*arm.value, count);
      });
    default:
      break;
  }
  const auto* signature = GenericSignature(expression);
  return signature == nullptr ||
         AcceptsCallbackArity(std::span(signature->parameters), count, [&](const auto& parameter) {
           return signature->optional_parameters.contains(parameter.name);
         });
}

std::optional<TypeChecker::BoundOverload> TypeChecker::BindOverloadCall(const Function& declaration,
                                                                        const Expression& call) {
  // 标准重载声明使用固定的必填形参。只有具名实参需要记录与形参顺序的映射。
  const auto& signature = FunctionInferenceSignature(declaration);
  const auto& parameters = signature.parameters;
  if (call.arguments.size() != parameters.size()) {
    return std::nullopt;
  }
  BoundOverload candidate{.declaration = &declaration, .signature = &signature, .named_slots = {}};
  std::vector<bool> assigned;
  for (std::size_t index = 0; index < call.arguments.size(); ++index) {
    const auto& argument = call.arguments[index];
    auto slot = index;
    if (!argument.name.empty()) {
      if (assigned.empty()) {
        assigned.resize(parameters.size());
        std::fill_n(assigned.begin(), index, true);
        candidate.named_slots.reserve(parameters.size() - index);
      }
      const auto parameter =
          std::ranges::find(parameters, argument.name, &InferenceSignature::Parameter::name);
      if (parameter == parameters.end()) {
        return std::nullopt;
      }
      slot = static_cast<std::size_t>(parameter - parameters.begin());
      if (assigned[slot]) {
        return std::nullopt;
      }
      assigned[slot] = true;
      candidate.named_slots.push_back(slot);
    } else if (!assigned.empty()) {
      return std::nullopt;
    }
    const auto& type = parameters[slot].type;
    if (type.kind == TypeName::Kind::Function &&
        !AcceptsOverloadCallback(*argument.value, type.arguments.size() - 1)) {
      return std::nullopt;
    }
  }
  return candidate;
}

TypeName TypeChecker::DescribeCallbackInput(const Expression& expression,
                                            const FunctionInfo* declared,
                                            std::size_t count) {
  if (declared != nullptr) {
    return DescribeType(CallbackTypeForArity(*declared, count));
  }
  const auto& signature = FunctionInferenceSignature(*expression.function);
  TypeName type{
      .name = {},
      .location = expression.location,
      .kind = TypeName::Kind::Function,
      .arguments = {},
      .parameter = {},
  };
  for (const auto& parameter : std::span(signature.parameters).first(count)) {
    type.arguments.push_back(parameter.type);
  }
  type.arguments.push_back(signature.return_type);
  return type;
}

TypeChecker::OverloadContext TypeChecker::ClassifyOverloadInput(const TypeName& pattern,
                                                                const Expression& expression,
                                                                const FunctionInfo* declared) {
  if (IsReactiveReadPattern(pattern)) {
    return OverloadContext::Reader;
  }
  if (pattern.kind == TypeName::Kind::Function &&
      (declared != nullptr || expression.kind == Expression::Kind::Lambda)) {
    return OverloadContext::Callback;
  }
  return OverloadContext::Independent;
}

bool TypeChecker::MatchesOverloadEvidence(const BoundOverload& candidate, const Expression& call) {
  auto inference = MakeInference(candidate.signature->type_parameters);
  for (std::size_t index = 0; index < call.arguments.size(); ++index) {
    const auto& expression = *call.arguments[index].value;
    const auto& pattern = candidate.InputAt(index);
    const auto* declared =
        pattern.kind == TypeName::Kind::Function ? DeclaredCallback(expression) : nullptr;
    const auto context = ClassifyOverloadInput(pattern, expression, declared);
    if (context == OverloadContext::Callback) {
      if (expression.IsOmittedParameterLambda()) {
        continue;
      }
      const auto actual = DescribeCallbackInput(expression, declared, pattern.arguments.size() - 1);
      inference.Constrain(pattern, actual, TypeInference::Evidence::Argument);
    } else if (context == OverloadContext::Reader && expression.kind == Expression::Kind::Name) {
      const auto* type = LookupValueBinding(expression.text).declared_type();
      if (type != nullptr && IsValid(*type) && !type->nullable &&
          type->kind != Type::Kind::Dynamic) {
        const auto reader = ReactiveReadCapability(*type);
        const auto actual = reader ? *reader : ReactiveReadType(*type);
        inference.Constrain(pattern, DescribeType(actual), TypeInference::Evidence::Argument);
      }
    }
  }
  const auto solution = inference.Solve();
  return solution || solution.error().kind == TypeInference::Failure::Kind::Unresolved;
}

TypeChecker::CheckStatus TypeChecker::FilterOverloadArguments(
    std::vector<BoundOverload>& candidates,
    const Expression& call) {
  if (candidates.size() < 2) {
    return CheckStatus::Succeeded;
  }
  const auto branch = refinements_.BeginBranch();
  auto status = CheckStatus::Succeeded;
  for (std::size_t index = 0; index < call.arguments.size() && !candidates.empty(); ++index) {
    const auto& expression = *call.arguments[index].value;
    const auto* declared = DeclaredCallback(expression);
    const bool reader_input = std::ranges::all_of(candidates, [&](const auto& candidate) {
      return IsReactiveReadPattern(candidate.InputAt(index));
    });
    const auto deferred =
        !reader_input &&
        (expression.kind == Expression::Kind::Lambda ||
         std::ranges::any_of(candidates, [&](const auto& candidate) {
           return ClassifyOverloadInput(candidate.InputAt(index), expression, declared) !=
                  OverloadContext::Independent;
         }));
    // Reader 和 lambda 保留所选签名的上下文，延迟检查仍发布源码中的赋值效果。
    if (deferred || !CanCheckExpression(expression, nullptr)) {
      InvalidateAssignments(expression);
      continue;
    }
    // 共同 reader 边界先建立捕获；普通实参用其参数能力参与消歧。
    const auto actual = PrepareInferenceExpression(
        expression, reader_input ? InferenceInput::Reader : InferenceInput::Value);
    if (!IsValid(actual)) {
      status = CheckStatus::Failed;
      break;
    }
    const auto described =
        DescribeType(reader_input ? actual : ParameterCapability(actual, expression.location));
    std::erase_if(candidates, [&](const auto& candidate) {
      return !IsMatchingInput(candidate.InputAt(index), described, InputComparison::Argument);
    });
  }
  refinements_.Discard(branch);
  return status;
}

TypeChecker::CheckStatus TypeChecker::FilterOverloadCall(std::vector<const Function*>& candidates,
                                                         const Expression& call) {
  std::vector<BoundOverload> bound;
  for (const auto* declaration : candidates) {
    if (auto candidate = BindOverloadCall(*declaration, call);
        candidate &&
        (declaration->type_parameters.empty() || MatchesOverloadEvidence(*candidate, call))) {
      bound.push_back(std::move(*candidate));
    }
  }
  const auto status = FilterOverloadArguments(bound, call);
  candidates.clear();
  std::ranges::transform(bound, std::back_inserter(candidates), &BoundOverload::declaration);
  return status;
}

void TypeChecker::FilterOverloadValue(std::vector<const Function*>& candidates,
                                      const Type& expected) {
  const auto& function = function_types_.at(NonNullableTypeName(expected));
  std::vector<TypeName> inputs;
  inputs.reserve(function.parameters.size());
  for (const auto& parameter : function.parameters) {
    inputs.push_back(DescribeType(parameter.type));
  }
  std::erase_if(candidates, [&](const auto* candidate) {
    const auto& parameters = FunctionInferenceSignature(*candidate).parameters;
    return !std::ranges::equal(parameters, inputs, [](const auto& pattern, const auto& actual) {
      return IsMatchingInput(pattern.type, actual, InputComparison::Argument);
    });
  });
}

TypeChecker::Type TypeChecker::CheckStaticOverload(const ClassInfo& owner,
                                                   OverloadSet overloads,
                                                   const Expression& member,
                                                   const Expression* call,
                                                   const Type* expected) {
  std::vector<const Function*> candidates;
  std::ranges::copy(OverloadsWithTypeArguments(overloads, member.type_arguments.size()),
                    std::back_inserter(candidates));
  if (candidates.size() > 1) {
    if (call != nullptr) {
      if (FilterOverloadCall(candidates, *call) == CheckStatus::Failed) {
        return InvalidType();
      }
    } else if (expected != nullptr && expected->kind == Type::Kind::Function) {
      FilterOverloadValue(candidates, *expected);
    }
  }
  if (candidates.size() != 1) {
    const auto qualified = std::string(owner.type.name) + '.' + member.text;
    if (call == nullptr && !candidates.empty()) {
      AddDiagnostic(member.location, "overloaded method '" + qualified +
                                         "' requires a matching function type context");
    } else {
      const auto* description =
          candidates.empty() ? "no matching overload for '" : "ambiguous overload for '";
      AddDiagnostic(member.location, description + qualified + "'");
    }
    return InvalidType();
  }
  const auto& declaration = *candidates.front();
  if (!declaration.type_parameters.empty()) {
    return CheckGenericMethod(owner.method_templates.at(declaration.name), member, call, expected,
                              MethodAccess::Static);
  }
  const auto& signature = owner.methods.at(declaration.name);
  RecordMethodReference(member, call, MethodAccess::Static,
                        {.owner = signature.member_owner, .member = declaration.name});
  return call == nullptr ? FunctionValueType(signature, expected)
                         : CheckFunctionCall(signature, *call);
}

}  // namespace vela::frontend
