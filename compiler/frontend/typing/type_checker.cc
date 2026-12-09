#include "compiler/frontend/typing/type_checker.h"
#include "compiler/frontend/syntax/names.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include "base/builtin.h"
#include "base/byte_access.h"
#include "base/type_kind.h"
#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/builtins/standard_environment.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/capture_analysis.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/generics/specialization.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_inference.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/frontend/typing/unused_imports.h"
#include "compiler/frontend/typing/unused_parameters.h"

namespace vela::frontend {

TypeChecker::Type TypeChecker::InvalidType() {
  return {};
}

TypeCheckResult TypeChecker::Check(Program& program) && {
  Specializer specializer(program);
  auto specialization_errors = specializer.Initialize();
  if (!specialization_errors.empty()) {
    return {.diagnostics = std::move(specialization_errors), .model = {}};
  }
  return std::move(*this).CheckPrepared(program, specializer, {});
}

TypeCheckResult TypeChecker::CheckPrepared(Program& program,
                                           Specializer& specializer,
                                           std::span<const GenericSpecialization> retained) && {
  auto specialization_errors = specializer.Retain(retained);
  if (!specialization_errors.empty()) {
    return {.diagnostics = std::move(specialization_errors), .model = {}};
  }
  specializer_ = &specializer;
  CollectCapturedDeclarations(program, captured_declarations_);
  sources_ = program.sources;

  CollectTypes(program);
  RegisterTemplateParameters(program);
  ResolveInterfaces(program);
  ResolveDeclarations(program);
  DeclareGlobals(program);
  // 全局初始化可能调用继承构造或方法；先完成类契约，再检查初始化表达式。
  CheckImplementations(program);
  while (!pending_parameters_.empty()) {
    CompleteParameterInference(*pending_parameters_.begin()->first);
  }
  ResolveGlobals(program);
  for (const auto& alias : program.aliases) {
    static_cast<void>(ResolveType(alias.name, alias.location, VoidTypePolicy::Allowed));
  }
  // 泛型定义先在抽象参数环境下检查，具体特化之后只验证具体布局与执行契约。
  CheckDefinitions(program);
  RestoreMethodSpecializations(retained);
  CheckReflectionSelections(program);
  // 普通声明先注册；检查函数体时按需注册特化，描述对象保持稳定地址。
  for (const Function& function : program.functions) {
    specializer.SetExpansionOwner(function.name);
    CheckFunction(function, nullptr);
  }
  for (const auto& interface : program.interfaces) {
    const auto& descriptor = interfaces_.at(interface.name);
    for (const auto& method : interface.methods) {
      CheckFunctionBody(method, descriptor.methods.at(method.name), nullptr);
    }
  }
  for (const Class& class_declaration : program.classes) {
    specializer.SetExpansionOwner(class_declaration.name);
    CheckClassBody(class_declaration, classes_.at(class_declaration.name));
  }
  while (true) {
    CheckPendingSpecializations();
    DrainMethodBindings();
    if (!DrainBoundChecks() && checked_functions_ == specializer.function_count() &&
        checked_classes_ == specializer.class_count() &&
        checked_methods_ == specializer.method_count()) {
      break;
    }
  }
  CheckInheritedConstructorInitialization();
  ResolveStructLayouts();
  specializer.Publish();
  ResolveNominalArguments(program);
  for (const auto& source : program.classes) {
    if (const auto found = classes_.find(source.name); found != classes_.end()) {
      found->second.declaration = &source;
    }
  }
  CheckAttributes(program);
  for (auto& closure : facts_.closures) {
    for (auto& capture : closure.captures) {
      capture.kind = captured_mutables_.contains(capture.binding) ? BindingKind::Mutable
                                                                  : BindingKind::Constant;
    }
  }
  SemanticModel model;
  model.inferred_declaration_types = std::move(inferred_declaration_types_);
  specializer.CompleteSignatures(model);
  for (const auto& [identity, parameter] : type_parameters_) {
    if (parameter.bound) {
      model.parameter_bounds.emplace(identity, *parameter.bound);
    }
  }
  model.globals = std::move(globals_);
  model.types = std::move(types_);
  model.array_elements = std::move(array_elements_);
  model.function_types = std::move(function_types_);
  model.captured_mutables = std::move(captured_mutables_);
  model.enum_values = std::move(enum_values_);
  model.classes = std::move(classes_);
  model.functions = std::move(functions_);
  model.interfaces = std::move(interfaces_);
  model.generic_arguments = std::move(generic_arguments_);
  static_cast<NodeFacts&>(model) = std::exchange(facts_, {});
  model.type_applications = specializer.TakeTypeApplications();
  model.definitions = std::move(definitions_);
  model.json_decode_requests = std::move(json_decode_requests_);
  model.reflection = std::move(reflection_);
  model.attributes = std::move(attributes_);
  for (auto& diagnostic : BuildJSONDecodePlans(model)) {
    AddDiagnostic(diagnostic.location, std::move(diagnostic.message));
  }
  ReportUnused(program);
  // 模板与其特化的声明解析可能在同一源码位置给出相同诊断，只保留首次出现。
  absl::flat_hash_set<std::tuple<std::string, std::uint32_t, std::uint32_t, std::string>> reported;
  std::erase_if(diagnostics_, [&](const Diagnostic& diagnostic) {
    return !reported
                .emplace(diagnostic.source_path, diagnostic.location.line,
                         diagnostic.location.column, diagnostic.message)
                .second;
  });
  return {
      .diagnostics = std::move(diagnostics_),
      .function_count = program.functions.size(),
      .model = std::move(model),
  };
}

void TypeChecker::ReportUnused(const Program& program) {
  if (!HasErrors(diagnostics_)) {
    auto unused = parameter_usage_.DiagnosticsFor(program);
    for (auto& diagnostic : UnusedImportDiagnostics(program)) {
      unused.push_back(std::move(diagnostic));
    }
    for (auto& diagnostic : unused) {
      if (IsFileModule(diagnostic.source_path)) {
        diagnostics_.push_back(std::move(diagnostic));
      }
    }
  }
}

void TypeChecker::AddDiagnostic(SourceLocation location, std::string message, std::size_t length) {
  diagnostics_.push_back({
      .location = location,
      .message = std::move(message),
      .source_path =
          location.source_id < sources_.size() ? sources_[location.source_id].path : std::string(),
      .length = length,
  });
}

void TypeChecker::ApplyIntrinsicDefaults(const Function& function, FunctionInfo& info) {
  if (function.intrinsic == Builtin::IntParse || function.intrinsic == Builtin::IntTryParse) {
    info.optional_parameters.insert("radix");
  } else if (function.intrinsic == Builtin::DateFromUTC) {
    info.optional_parameters = {"hour", "minute", "second", "millisecond"};
  } else if (function.intrinsic && IsByteBuiltin(*function.intrinsic)) {
    info.optional_parameters = BuiltinSignature(*function.intrinsic).optional_parameters;
  }
}

TypeChecker::Type TypeChecker::ResolveParameterType(const Parameter& parameter,
                                                    std::size_t index,
                                                    const FunctionInfo* context) {
  if (parameter.type.kind != TypeName::Kind::Inferred) {
    return ResolveType(parameter.type, VoidTypePolicy::Forbidden);
  }
  if (context != nullptr) {
    if (parameter.binding != Parameter::Binding::Local) {
      return context->parameters.at(context->parameter_indices.at(parameter.name)).type;
    }
    if (index < context->parameters.size()) {
      return context->parameters[index].type;
    }
  }
  if (const auto inferred = inferred_parameters_.find(&parameter);
      inferred != inferred_parameters_.end()) {
    return inferred->second;
  }
  if (!parameter.initializer) {
    AddDiagnostic(parameter.location, "cannot infer lambda parameter '" + parameter.name +
                                          "'; add a type annotation or function type context");
  }
  return InvalidType();
}

TypeChecker::FunctionInfo TypeChecker::ResolveSignature(const Function& function,
                                                        const FunctionInfo* context) {
  FunctionInfo info;
  info.declaration_body = function.body.get();
  info.intrinsic = function.intrinsic;
  info.intrinsic_operation = function.intrinsic_operation;
  info.optional_parameters.insert(function.optional_parameters.begin(),
                                  function.optional_parameters.end());
  ApplyIntrinsicDefaults(function, info);
  info.visibility = function.visibility;
  info.storage = function.storage;
  info.is_getter = function.is_getter;
  info.is_setter = function.is_setter;
  if (function.application) {
    for (const auto& argument : function.application->arguments) {
      info.type_arguments.push_back(ResolveType(argument, VoidTypePolicy::Allowed));
    }
  }
  if (function.return_type.kind != TypeName::Kind::Inferred) {
    info.return_type = ResolveType(function.return_type, VoidTypePolicy::Allowed);
  } else if (context != nullptr) {
    info.return_type = context->return_type;
  }
  info.parameters.reserve(function.parameters.size());
  info.parameter_indices.reserve(function.parameters.size());
  for (std::size_t index = 0; index < function.parameters.size(); ++index) {
    const auto& parameter = function.parameters.at(index);
    const auto type = ResolveParameterType(parameter, index, context);
    const auto* initializer = parameter.initializer.get();
    const auto default_kind = function.DefaultFor(parameter);
    const auto has_default = default_kind == Function::ParameterDefault::Expression;
    if (initializer != nullptr && !has_default &&
        (initializer->kind != Expression::Kind::NullLiteral || !type.nullable)) {
      AddDiagnostic(parameter.location, "default parameters require an ordinary script function");
    }
    if (!info.parameter_indices
             .emplace(parameter.name, static_cast<std::uint32_t>(info.parameters.size()))
             .second) {
      AddDiagnostic(parameter.location, "duplicate parameter '" + parameter.name + "'");
    } else {
      info.parameters.push_back({.name = parameter.name, .type = type, .has_default = has_default});
      if (default_kind != Function::ParameterDefault::Required) {
        info.optional_parameters.insert(parameter.name);
      }
    }
  }
  if (info.declaration_body != nullptr && CanInferPredicate(function, info)) {
    predicate_declarations_.insert_or_assign(info.declaration_body, &function);
  }
  return info;
}

void TypeChecker::CheckFunction(const Function& function, const ClassInfo* owner) {
  if (owner == nullptr) {
    const auto found = functions_.find(function.name);
    if (found != functions_.end()) {
      CheckFunctionBody(function, found->second, owner);
    }
    return;
  }
  const auto found = owner->methods.find(function.name);
  if (found == owner->methods.end()) {
    return;
  }
  if (function.is_getter || function.is_setter) {
    const auto signature = ResolveSignature(function);
    CheckFunctionBody(function, signature, owner);
  } else {
    CheckFunctionBody(function, found->second, owner);
  }
}

void TypeChecker::CheckFunctionBody(const Function& function,
                                    const FunctionInfo& function_info,
                                    const ClassInfo* owner) {
  const auto* body = function.body.get();
  if (body != nullptr &&
      (facts_.control_flow.contains(body) || !checking_function_bodies_.insert(body).second)) {
    return;
  }
  owner_ = owner;
  in_async_function_ = function.is_async;
  refinements_.Clear();
  constant_bindings_.clear();
  const auto& return_type = function_info.return_type;
  in_constructor_ = owner != nullptr && function.name == kConstructorName;
  if (function.is_async && return_type.kind != Type::Kind::Future) {
    AddDiagnostic(function.return_type.location, "async function return type must be Future<T>");
  }

  BeginScope();
  if (in_constructor_) {
    DeclareFunctionParameters(function, function_info, BindingKind::Mutable);
  }
  if (owner != nullptr && function.storage == MemberStorage::Instance) {
    DeclareReceiver(function, *owner);
  }
  if (!in_constructor_) {
    DeclareFunctionParameters(function, function_info, BindingKind::Mutable);
  }
  if (body != nullptr) {
    BeginPredicate(function, function_info);
    const auto flow = CheckSequence(*body, return_type);
    facts_.control_flow.insert_or_assign(body, flow);
    if (!CanFallThrough(function, return_type) && flow.can_fall_through) {
      AddDiagnostic(function.location, "non-void function may fall through without returning");
    }
    function_predicates_.insert_or_assign(body, FinishPredicate());
    checking_function_bodies_.erase(body);
  }
  EndScope();
  owner_ = nullptr;
  in_constructor_ = false;
  in_async_function_ = false;
}

bool TypeChecker::CanFallThrough(const Function& function, const Type& return_type) const {
  if (return_type.kind == Type::Kind::Void || return_type.kind == Type::Kind::Invalid) {
    return true;
  }
  if (!function.is_async || return_type.kind != Type::Kind::Future) {
    return false;
  }
  return IsVoidCallbackResult(return_type);
}

TypeChecker::Type TypeChecker::CheckExpression(const Expression& expression, const Type* expected) {
  if (expected != nullptr && expected->kind == Type::Kind::ReactiveRead) {
    return CheckReactiveRead(expression, MakeReactiveReadExpectation(*expected));
  }
  auto type = CheckExpressionCore(expression, expected);
  if (expected != nullptr && IsValid(*expected) && !ReactiveReadCapability(*expected)) {
    return ReadReactiveValue(expression, type);
  }
  return type;
}

TypeChecker::Type TypeChecker::CheckValueExpression(const Expression& expression,
                                                    const Type* expected) {
  return ReadReactiveValue(expression, CheckExpressionCore(expression, expected));
}

TypeChecker::Type TypeChecker::CheckOperandCapability(const Expression& operand,
                                                      const Type* expected) {
  const auto type = CheckExpressionCore(operand, expected);
  return ReadReactiveValue(operand, ParameterCapability(type, operand.location));
}

std::optional<TypeChecker::Type> TypeChecker::ReactiveReadCapability(const Type& type) {
  if (type.kind == Type::Kind::ReactiveRead) {
    return type;
  }
  if (type.kind == Type::Kind::Parameter) {
    auto capability = ParameterCapability(type);
    if (capability && capability->kind == Type::Kind::ReactiveRead) {
      return capability;
    }
  }
  return std::nullopt;
}

TypeChecker::Type TypeChecker::ReadReactiveValue(const Expression& expression, const Type& type) {
  const auto capability = ReactiveReadCapability(type);
  if (!capability || capability->nullable) {
    return type;
  }
  InvalidateCapturedRefinements();
  return RecordReactiveLoad(expression, *capability);
}

TypeChecker::Type TypeChecker::RecordReactiveLoad(const Expression& expression,
                                                  const Type& reader) {
  const auto& payload =
      facts_.reactive_loads.try_emplace(&expression, ReactiveReadPayload(reader)).first->second;
  if (payload.kind == Type::Kind::Never) {
    expression_flows_.at(&expression).can_complete = false;
    facts_.non_completing_expressions.insert(&expression);
  }
  return payload;
}

TypeChecker::Type TypeChecker::CheckExpressionCore(const Expression& expression,
                                                   const Type* expected,
                                                   ReactiveReadExpectation read) {
  if (const auto prepared = prepared_expressions_.find(&expression);
      prepared != prepared_expressions_.end()) {
    auto result = std::move(prepared->second);
    prepared_expressions_.erase(prepared);
    refinements_.Apply(result.refinements);
    return result.type;
  }
  return CompleteExpressionCheck(expression, CheckExpressionType(expression, expected, read));
}

TypeChecker::Type TypeChecker::CompleteExpressionCheck(const Expression& expression, Type type) {
  if (expression.kind == Expression::Kind::Call || expression.kind == Expression::Kind::Await) {
    InvalidateCapturedRefinements();
  }
  RecordExpressionType(expression, type);
  const bool completes = ExpressionCanComplete(expression);
  const auto source_condition = EvaluateCondition(expression);
  expression_flows_.insert_or_assign(
      &expression, ExpressionFlow{.can_complete = completes, .condition = source_condition});
  if (type.kind == Type::Kind::Bool && !type.nullable) {
    const auto truth = source_condition == ConditionTruth::Unknown
                           ? EvaluateCondition(expression, ConditionEvaluation::Specialized)
                           : source_condition;
    if (truth != ConditionTruth::Unknown) {
      facts_.lowering_conditions.insert_or_assign(&expression, truth);
    }
  }
  if (!completes) {
    facts_.non_completing_expressions.insert(&expression);
  } else {
    facts_.non_completing_expressions.erase(&expression);
  }
  if (type.value_layout != nullptr && IsMutableStructPlace(expression)) {
    facts_.mutable_struct_places.insert(&expression);
  }
  return type;
}

void TypeChecker::RecordExpressionType(const Expression& expression, const Type& type) {
  expression_flows_.erase(&expression);
  if (expression.kind != Expression::Kind::TypeTest) {
    facts_.lowering_conditions.erase(&expression);
  }
  facts_.expression_types.insert_or_assign(&expression, type);
}

TypeChecker::Type TypeChecker::CheckExpressionType(const Expression& expression,
                                                   const Type* expected,
                                                   ReactiveReadExpectation read) {
  if (read.type != nullptr) {
    const InferenceSignature* source = nullptr;
    if (expression.kind == Expression::Kind::Call) {
      PrepareInferenceReceiver(expression);
      source = GenericSignature(*expression.callee);
    }
    expected = ProjectReactiveReadContext(read, source);
    if (source != nullptr && expected == read.payload &&
        CanInferGenericInvocation(expression, nullptr, *source)) {
      expected = nullptr;
    }
  }
  switch (expression.kind) {
    case Expression::Kind::Match:
      return CheckMatch(expression, expected, MatchPhase::Complete, read);
    case Expression::Kind::Await:
      return CheckAwait(expression, expected);
    case Expression::Kind::Conditional:
      return CheckConditional(expression, expected, read);
    case Expression::Kind::TypeTest:
    case Expression::Kind::TypeCast:
      return CheckTypeOperation(expression);
    case Expression::Kind::Lambda:
      return CheckLambda(expression, expected);
    case Expression::Kind::NullLiteral:
      return {.kind = Type::Kind::Null, .name = kNullTypeName};
    case Expression::Kind::IntegerLiteral:
      return CheckIntegerLiteral(expression);
    case Expression::Kind::DoubleLiteral:
      return {.kind = Type::Kind::Double, .name = kDoubleTypeName};
    case Expression::Kind::StringLiteral:
      return {.kind = Type::Kind::String, .name = kStringTypeName};
    case Expression::Kind::StringInterpolation:
      for (const auto& part : expression.elements) {
        auto type = CheckValueExpression(*part);
        type = ParameterCapability(type, part->location);
        if (!CanFormatString(type) && IsValid(type)) {
          AddDiagnostic(part->location,
                        "interpolation requires string, int, double, bool, or null");
        }
      }
      return {.kind = Type::Kind::String, .name = kStringTypeName};
    case Expression::Kind::ArrayLiteral:
      return CheckArrayLiteral(expression, expected);
    case Expression::Kind::MapLiteral:
      return CheckMapLiteral(expression, expected);
    case Expression::Kind::Index:
      return CheckIndex(expression);
    case Expression::Kind::BooleanLiteral:
      return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
    case Expression::Kind::Name:
      return LookupName(expression, expected);
    case Expression::Kind::NullSafeChain:
      return CheckNullSafeChain(expression, expected);
    case Expression::Kind::GuardedReceiver:
      return facts_.expression_types.at(&expression);
    case Expression::Kind::Unary:
      return CheckUnary(expression);
    case Expression::Kind::Binary:
      return CheckBinary(expression, expected);
    case Expression::Kind::CompoundAssignment:
      return CheckCompoundAssignment(expression);
    case Expression::Kind::Call:
      return CheckCall(expression, expected);
    case Expression::Kind::Member:
      return CheckMemberAccess(expression, expected);
  }
  return InvalidType();
}

TypeChecker::Type TypeChecker::CheckAwait(const Expression& expression, const Type* expected) {
  if (!in_async_function_) {
    AddDiagnostic(expression.location, "await is only valid inside an async function");
    return InvalidType();
  }
  RecordDeferredAwait(expression.location);
  const auto context = expected != nullptr ? MakeFutureType(expression, *expected) : InvalidType();
  auto operand = CheckOperandCapability(*expression.operand, IsValid(context) ? &context : nullptr);
  if (operand.kind != Type::Kind::Future) {
    return operand;
  }
  const auto& element = generic_arguments_.at(NonNullableTypeName(operand)).front();
  return operand.nullable && element.kind != Type::Kind::Void ? NullableType(element) : element;
}

void TypeChecker::RecordDeferredAwait(SourceLocation location) {
  if (!lambda_scopes_.empty() && lambda_scopes_.back().kind == LambdaScope::Kind::ReactiveRead) {
    lambda_scopes_.back().await_location = location;
  }
}

TypeChecker::Type TypeChecker::CheckCall(const Expression& expression, const Type* expected) {
  const auto& callee = *expression.callee;
  const auto* local = callee.kind == Expression::Kind::Name ? LookupLocal(callee.text) : nullptr;
  if (callee.kind == Expression::Kind::Name && local == nullptr &&
      (callee.text == kCompleterTypeName || callee.text == kCancellationTokenTypeName)) {
    return CheckAsyncConstruction(expression, expected);
  }
  if (callee.kind == Expression::Kind::Member && callee.object->kind == Expression::Kind::Name &&
      callee.object->text == kTimerTypeName && LookupLocal(callee.object->text) == nullptr) {
    return CheckTimerFactory(expression);
  }
  if (callee.kind == Expression::Kind::Name && callee.text == kSuperName) {
    if (owner_ == nullptr || !owner_->base_class || !in_constructor_ || !lambda_scopes_.empty()) {
      AddDiagnostic(expression.location, "super() requires a derived constructor context");
      return InvalidType();
    }
    const auto base = classes_.find(*owner_->base_class);
    if (base == classes_.end()) {
      return InvalidType();
    }
    return CheckClassConstruction(base->second, expression);
  }
  if (callee.kind == Expression::Kind::Member && callee.object->kind == Expression::Kind::Name &&
      callee.object->text == kFutureTypeName && LookupLocal(callee.object->text) == nullptr) {
    return CheckFutureCall(expression, expected);
  }
  if (callee.kind == Expression::Kind::Name && local == nullptr &&
      (callee.text == kSetTypeName || callee.text == kMapTypeName)) {
    return CheckCollectionConstruction(expression, expected);
  }
  if (callee.kind == Expression::Kind::Member) {
    return CheckMethodCall(expression, expected);
  }
  if (callee.kind != Expression::Kind::Name || local != nullptr) {
    return CheckIndirectCall(expression, CheckExpression(callee, nullptr));
  }
  if (globals_.contains(callee.text)) {
    return CheckIndirectCall(expression, CheckExpression(callee, nullptr));
  }
  if (callee.text == kSleepFunctionName) {
    return CheckSleepCall(expression);
  }
  return CheckNamedCall(expression, expected);
}

TypeChecker::Type TypeChecker::CheckIndirectCall(const Expression& expression, const Type& type) {
  if (type.kind == Type::Kind::Parameter) {
    return CheckIndirectCall(expression, ParameterCapability(type, expression.callee->location));
  }
  if (type.kind == Type::Kind::Dynamic) {
    return CheckDynamicCall(expression);
  }
  const auto& callee = *expression.callee;
  if (type.kind == Type::Kind::ReactiveRead) {
    AddDiagnostic(callee.location,
                  "Reactive.read is not callable; use it in a value context to read its payload");
    return InvalidType();
  }
  if (type.kind != Type::Kind::Function || type.nullable) {
    AddDiagnostic(callee.location,
                  "expression is not callable; nullable functions require a non-null check");
    return InvalidType();
  }
  for (const auto& argument : expression.arguments) {
    if (!argument.name.empty()) {
      AddDiagnostic(argument.location, "function values accept positional arguments only");
    }
  }
  const auto& signature = function_types_.at(type.name);
  return CheckFunctionCall(signature, expression, {}, CallArgumentNames::Positional);
}

TypeChecker::Type TypeChecker::CheckDynamicCall(const Expression& expression) {
  const Type dynamic{.kind = Type::Kind::Dynamic, .name = kDynamicTypeName};
  if (!expression.callee->type_arguments.empty()) {
    AddDiagnostic(expression.callee->location,
                  "dynamic calls require generic callables to be instantiated before erasure");
  }
  for (const auto& argument : expression.arguments) {
    const auto actual = CheckExpression(*argument.value, &dynamic);
    RecordConversion(*argument.value, dynamic, actual);
    if (actual.kind == Type::Kind::Void) {
      AddDiagnostic(argument.location, "call argument requires a value");
    }
  }
  return dynamic;
}

TypeChecker::Type TypeChecker::CheckNamedCall(const Expression& expression, const Type* expected) {
  const auto& callee = *expression.callee;
  if (specializer_->FunctionTemplate(callee.text) != nullptr ||
      specializer_->ClassTemplate(callee.text) != nullptr ||
      specializer_->AliasTemplate(callee.text) != nullptr) {
    return InstantiateGeneric(callee, &expression, expected);
  }
  if (const auto builtin = FindBuiltin(Type::Kind::Invalid, callee.text)) {
    return CheckBuiltinCall(expression, *builtin);
  }
  if (callee.text == "print") {
    if (expression.arguments.size() != 1) {
      AddDiagnostic(expression.location, "print expects one argument");
    } else {
      const auto& argument = *expression.arguments.front().value;
      if (CheckValueExpression(argument).kind == Type::Kind::Void) {
        AddDiagnostic(argument.location, "print requires a value");
      }
    }
    return {.kind = Type::Kind::Void, .name = kVoidTypeName};
  }
  std::string constructor_name = callee.text;
  if (const auto alias_type = ResolveConstructibleAlias(callee.text, callee.location)) {
    if (!IsValid(*alias_type)) {
      return InvalidType();
    }
    if (alias_type->kind == Type::Kind::Set || alias_type->kind == Type::Kind::Map) {
      return CheckCollectionConstruction(expression, &*alias_type);
    }
    constructor_name = alias_type->name;
  }
  if (constructor_name != callee.text) {
    if (const auto builtin = FindBuiltin(Type::Kind::Invalid, constructor_name)) {
      return CheckBuiltinCall(expression, *builtin);
    }
  }
  const auto class_info = classes_.find(constructor_name);
  if (class_info != classes_.end()) {
    return CheckClassConstruction(class_info->second, expression);
  }
  if (const auto* function = FindFunction(callee.text)) {
    return CheckFunctionCall(*function, expression);
  }

  AddDiagnostic(expression.location, "expression is not callable");
  return InvalidType();
}

TypeChecker::Type TypeChecker::CheckMethodCall(const Expression& expression, const Type* expected) {
  if (const auto* owner = StaticOwner(*expression.callee)) {
    return CheckStaticCall(expression, *owner, expected);
  }
  const auto& receiver = *expression.callee->object;
  if (receiver.kind == Expression::Kind::Name && receiver.text == kSuperName) {
    return CheckSuperMethodCall(expression, expected);
  }
  const auto object = CheckMemberReceiver(*expression.callee);
  if (!IsValid(object)) {
    return InvalidType();
  }
  if (object.kind == Type::Kind::Dynamic) {
    if (!expression.callee->type_arguments.empty()) {
      AddDiagnostic(expression.callee->location,
                    "generic methods require a statically known class or interface receiver");
      return InvalidType();
    }
    RecordExpressionType(*expression.callee, object);
    InvalidateCapturedRefinements();
    return CheckDynamicCall(expression);
  }
  if (CheckReceiverNullability(*expression.callee, object) == CheckStatus::Failed) {
    return InvalidType();
  }
  return CheckMethodReceiver(expression, object, expected);
}

TypeChecker::Type TypeChecker::CheckSuperMethodCall(const Expression& expression,
                                                    const Type* expected) {
  if (IsPrivateName(expression.callee->text)) {
    AddDiagnostic(expression.location, "private members cannot be accessed through super");
    return InvalidType();
  }
  const auto* base = CheckSuperClass(expression.location);
  if (base == nullptr) {
    return InvalidType();
  }
  if (const auto method =
          CheckDeclaredMethod(base->method_templates, base->methods, *expression.callee,
                              &expression, expected, MethodAccess::Super)) {
    return *method;
  }
  AddDiagnostic(expression.location, "unknown super method '" + expression.callee->text + "'");
  return InvalidType();
}

TypeChecker::Type TypeChecker::CheckMethodReceiver(const Expression& expression,
                                                   const Type& receiver,
                                                   const Type* expected) {
  if (receiver.kind == Type::Kind::Future || receiver.kind == Type::Kind::Completer ||
      receiver.kind == Type::Kind::Timer || receiver.kind == Type::Kind::CancellationToken) {
    return CheckAsyncMethod(expression, receiver);
  }
  if (receiver.kind == Type::Kind::Array || receiver.kind == Type::Kind::ReactiveList) {
    return CheckArrayMethod(expression, receiver, expected);
  }
  if (receiver.kind == Type::Kind::Set || receiver.kind == Type::Kind::Map) {
    return CheckCollectionMethod(expression, receiver);
  }
  if (const auto builtin = FindBuiltin(receiver.kind, expression.callee->text)) {
    return CheckBuiltinCall(expression, *builtin);
  }
  if (receiver.kind == Type::Kind::Interface) {
    const auto& owner = interfaces_.at(receiver.name);
    if (const auto method =
            CheckDeclaredMethod(owner.method_templates, owner.methods, *expression.callee,
                                &expression, expected, MethodAccess::Interface)) {
      return *method;
    }
    AddDiagnostic(expression.location, "expression is not callable");
    return InvalidType();
  }
  if (receiver.kind == Type::Kind::Class) {
    return CheckInstanceCall(expression, receiver, expected);
  }
  AddDiagnostic(expression.location, "expression is not callable");
  return InvalidType();
}

TypeChecker::Type TypeChecker::CheckStaticCall(const Expression& expression,
                                               const ClassInfo& owner,
                                               const Type* expected) {
  if (const auto method = CheckStaticMethod(owner, *expression.callee, &expression, expected)) {
    return *method;
  }
  return CheckIndirectCall(expression, CheckExpression(*expression.callee, nullptr));
}

TypeChecker::Type TypeChecker::CheckInstanceCall(const Expression& expression,
                                                 const Type& object,
                                                 const Type* expected) {
  const auto class_info = classes_.find(object.name);
  if (class_info != classes_.end()) {
    const auto& owner = class_info->second;
    if (const auto method =
            CheckDeclaredMethod(owner.method_templates, owner.methods, *expression.callee,
                                &expression, expected, MethodAccess::Instance)) {
      return *method;
    }
    const auto* field = owner.FindField(expression.callee->text);
    if (field != nullptr) {
      const auto type = FieldValueType(*field);
      if (type.kind == Type::Kind::Dynamic ||
          (type.kind == Type::Kind::Function && !type.nullable)) {
        CheckAccess(field->visibility, object.name, expression.location);
        RecordExpressionType(*expression.callee, type);
        return CheckIndirectCall(expression, type);
      }
    }
  }
  AddDiagnostic(expression.location, "expression is not callable");
  return InvalidType();
}

TypeChecker::Type TypeChecker::CheckBuiltinCall(const Expression& expression, Builtin builtin) {
  facts_.builtin_calls.insert_or_assign(&expression, builtin);
  return CheckFunctionCall(BuiltinSignature(builtin), expression);
}

std::optional<std::size_t> TypeChecker::CallParameterIndex(const FunctionInfo& function,
                                                           const CallArgument& argument,
                                                           std::size_t positional) {
  const auto& parameters = function.parameters;
  if (!argument.name.empty()) {
    const auto found = function.parameter_indices.find(argument.name);
    if (found == function.parameter_indices.end()) {
      AddDiagnostic(argument.location, "unknown named argument '" + argument.name + "'");
      return std::nullopt;
    }
    const auto index = found->second;
    if (parameters.at(index).rest) {
      AddDiagnostic(argument.location, "rest arguments must be positional");
      return std::nullopt;
    }
    return index;
  }
  if (positional < parameters.size()) {
    return positional;
  }
  if (!parameters.empty() && parameters.back().rest) {
    return parameters.size() - 1;
  }
  AddDiagnostic(argument.location, "too many call arguments");
  return std::nullopt;
}

TypeChecker::Type TypeChecker::CheckCallArgument(const CallArgument& argument,
                                                 const FunctionInfo::Parameter& parameter,
                                                 std::optional<Type> checked) {
  const auto& expected = parameter.type;
  const auto& value = *argument.value;
  auto actual = checked ? *checked : CheckExpression(value, &expected);
  RecordConversion(value, expected, actual);
  if (IsValid(actual) && !CanAssign(expected, actual)) {
    AddDiagnostic(value.location,
                  "cannot pass argument of type '" + TypeNameFor(actual) + "' to parameter '" +
                      parameter.name + "' of type '" + TypeNameFor(expected) + "'",
                  value.kind == Expression::Kind::Name ? value.text.size() : 0);
    return InvalidType();
  }
  return actual;
}

TypeChecker::Type TypeChecker::CheckFunctionCall(
    const FunctionInfo& function,
    const Expression& expression,
    std::span<const std::optional<Type>> checked_arguments,
    CallArgumentNames argument_names) {
  CompleteParameterInference(function);
  ClassInfo* constructing = nullptr;
  if (const auto pending = incomplete_constructors_.find(&function);
      pending != incomplete_constructors_.end()) {
    constructing = pending->second.owner;
    pending->second.calls.push_back(&expression);
  }
  facts_.call_targets.insert_or_assign(
      &expression, CallDescriptor{.signature = function, .argument_names = argument_names});
  const auto& arguments = expression.arguments;
  const auto location = expression.location;
  const auto diagnostics_begin = diagnostics_.size();
  bool valid_arguments = true;
  std::vector<bool> assigned(function.parameters.size(), false);
  std::vector<std::uint32_t> order;
  order.reserve(arguments.size());
  std::size_t positional = 0;
  bool named = false;
  for (std::size_t source_index = 0; source_index < arguments.size(); ++source_index) {
    const auto& argument = arguments.at(source_index);
    const auto parameter_index = CallParameterIndex(function, argument, positional);
    if (!argument.name.empty()) {
      named = true;
    } else {
      if (named) {
        AddDiagnostic(argument.location, "positional argument cannot follow a named argument");
      }
      ++positional;
    }
    if (!parameter_index) {
      continue;
    }
    const auto index = *parameter_index;
    const auto& parameter = function.parameters.at(index);
    if (constructing != nullptr && !IsValid(parameter.type)) {
      ResolveConstructorArgumentType(*constructing, index);
    }
    if (assigned.at(index) && !parameter.rest) {
      AddDiagnostic(argument.location, "call argument is specified more than once");
      continue;
    }
    assigned.at(index) = true;
    order.push_back(static_cast<std::uint32_t>(index));
    const auto checked = checked_arguments.empty() ? std::nullopt : checked_arguments[source_index];
    valid_arguments &= IsValid(CheckCallArgument(argument, parameter, checked));
  }
  for (std::size_t index = 0; index < assigned.size(); ++index) {
    const auto& parameter = function.parameters.at(index);
    if (!assigned.at(index) && !parameter.rest &&
        !function.optional_parameters.contains(parameter.name)) {
      AddDiagnostic(location, "missing argument '" + parameter.name + "'");
    }
  }
  facts_.argument_order.insert_or_assign(&expression, std::move(order));
  return valid_arguments && !HasErrors(std::span(diagnostics_).subspan(diagnostics_begin))
             ? function.return_type
             : InvalidType();
}

TypeChecker::Type TypeChecker::LookupName(const Expression& expression, const Type* expected) {
  const auto binding = LookupValueBinding(expression.text);
  if (const auto* local = binding.local) {
    CaptureLocal(expression, *local);
    const auto* refined = refinements_.Find(local->id);
    const auto type = refined == nullptr ? local->type : *refined;
    if (local->reactivity == Reactivity::Computed) {
      // 计算体不能改响应式源，但可经同步回调修改普通可变捕获。
      refinements_.Erase(unstable_captures_);
    }
    return type;
  }
  if (binding.global != nullptr) {
    return ResolveGlobal(expression.text);
  }
  if (specializer_->FunctionTemplate(expression.text) != nullptr ||
      specializer_->ClassTemplate(expression.text) != nullptr ||
      specializer_->AliasTemplate(expression.text) != nullptr) {
    return InstantiateGeneric(expression, nullptr, expected);
  }
  if (const auto* function = FindFunction(expression.text)) {
    return FunctionValueType(*function, expected);
  }
  auto name = std::string_view(expression.text);
  if (const auto alias_type = ResolveConstructibleAlias(name, expression.location)) {
    if (!IsValid(*alias_type)) {
      return InvalidType();
    }
    name = alias_type->name;
  }
  if (const auto constructor = classes_.find(name); constructor != classes_.end()) {
    return CheckConstructorValue(expression, constructor->second, expected);
  }
  AddDiagnostic(expression.location, "unknown name '" + expression.text + "'");
  return InvalidType();
}

std::optional<TypeChecker::Type> TypeChecker::ResolveConstructibleAlias(std::string_view name,
                                                                        SourceLocation location) {
  if (!aliases_.contains(name)) {
    return std::nullopt;
  }
  auto type = ResolveType(name, location, VoidTypePolicy::Forbidden);
  if (type.nullable) {
    AddDiagnostic(location, "nullable type aliases are not constructible");
    return InvalidType();
  }
  return type;
}

const TypeChecker::LocalBinding* TypeChecker::LookupLocal(std::string_view name) const {
  for (const auto& scope : std::views::reverse(scopes_)) {
    const auto value = scope.find(name);
    if (value != scope.end()) {
      return &value->second;
    }
  }
  return nullptr;
}

TypeChecker::ValueBinding TypeChecker::LookupValueBinding(std::string_view name) const {
  if (const auto* local = LookupLocal(name)) {
    return {.local = local};
  }
  const auto global = globals_.find(name);
  return {.global = global == globals_.end() ? nullptr : &global->second};
}

const TypeChecker::FunctionInfo* TypeChecker::FindFunction(std::string_view name) const {
  const auto found = functions_.find(name);
  return found == functions_.end() ? nullptr : &found->second;
}

void TypeChecker::BeginScope() {
  scopes_.emplace_back();
}

void TypeChecker::EndScope() {
  for (const auto& [name, binding] : scopes_.back()) {
    refinements_.Invalidate(binding.id);
    if (binding.reactivity == Reactivity::Signal) {
      signal_bindings_.erase(binding.id);
    } else if (binding.reactivity == Reactivity::Computed) {
      computed_bindings_.erase(binding.id);
    }
  }
  scopes_.pop_back();
}

std::uint32_t TypeChecker::BindingIdentity(const void* declaration) {
  const auto [entry, inserted] = facts_.bindings.try_emplace(declaration, next_binding_id_);
  if (inserted) {
    ++next_binding_id_;
  }
  return entry->second;
}

const TypeChecker::LocalBinding* TypeChecker::DeclareLocal(std::string_view name,
                                                           const Type& type,
                                                           SourceLocation location,
                                                           BindingKind kind,
                                                           const void* declaration,
                                                           Reactivity reactivity) {
  auto& scope = scopes_.back();
  if (name == kReceiverName) {
    AddDiagnostic(location, "'this' is reserved for the method receiver");
    return nullptr;
  }
  const auto binding_id =
      declaration == nullptr ? next_binding_id_++ : BindingIdentity(declaration);
  const bool assigned = captured_declarations_.assigned.contains(declaration);
  const auto [binding, inserted] = scope.try_emplace(name, LocalBinding{
                                                               .type = type,
                                                               .kind = kind,
                                                               .id = binding_id,
                                                               .scope = scopes_.size() - 1,
                                                               .reactivity = reactivity,
                                                           });
  if (!inserted) {
    AddDiagnostic(location, "duplicate local name '" + std::string(name) + "'");
    return nullptr;
  }
  if (assigned) {
    assigned_bindings_.insert(binding_id);
  }
  if (captured_declarations_.mutables.contains(declaration)) {
    TrackMutableCapture(binding_id, type, reactivity);
  }
  if (reactivity != Reactivity::None) {
    facts_.reactive_bindings.emplace(binding_id, reactivity);
    (reactivity == Reactivity::Signal ? signal_bindings_ : computed_bindings_).insert(binding_id);
  }
  return &binding->second;
}

bool TypeChecker::IsAssignable(const Expression& expression) {
  return expression.kind == Expression::Kind::Name || expression.kind == Expression::Kind::Member ||
         expression.kind == Expression::Kind::Index;
}

TypeChecker::Type TypeChecker::CheckBindingInitializer(const Expression& expression,
                                                       Reactivity reactivity,
                                                       const Type* expected) {
  if (reactivity == Reactivity::Signal) {
    PreferReactiveListLiterals(expression);
  }
  const bool computed = reactivity == Reactivity::Computed;
  auto initializer = CheckExpression(expression, computed ? nullptr : expected);
  if (computed && initializer.kind == Type::Kind::Function) {
    return function_types_.at(initializer.name).return_type;
  }
  if (expected != nullptr && !computed) {
    RecordConversion(expression, *expected, initializer);
  }
  return initializer;
}

void TypeChecker::CheckVariableDeclaration(const Statement& statement) {
  const bool inferred = statement.type.kind == TypeName::Kind::Inferred;
  Type type = inferred ? InvalidType() : ResolveType(statement.type, VoidTypePolicy::Forbidden);
  const bool computed = statement.reactivity == Reactivity::Computed;
  const auto payload = CheckBindingInitializer(*statement.expression, statement.reactivity,
                                               inferred ? nullptr : &type);
  if (inferred) {
    type = payload;
  }
  type = CheckDeclarationValueType(*statement.expression, type);
  const bool valid = IsValid(type) && IsValid(payload);
  const bool assignable = valid && CanAssign(type, payload);
  if (valid && !assignable) {
    AddDiagnostic(statement.location, "cannot initialize '" + TypeNameFor(type) + "' with '" +
                                          TypeNameFor(payload) + "'");
  }
  const auto constant = statement.binding == BindingKind::Constant && !computed
                            ? EvaluateConstant(*statement.expression)
                            : std::nullopt;
  const auto condition = assignable && type.kind == Type::Kind::Bool && !type.nullable &&
                                 statement.binding == BindingKind::Constant && !computed
                             ? CaptureCondition(*statement.expression)
                             : nullptr;
  facts_.local_types.insert_or_assign(&statement, type);
  const auto* local = DeclareLocal(statement.name, type, statement.location, statement.binding,
                                   &statement, statement.reactivity);
  if (local == nullptr) {
    return;
  }
  if (assignable) {
    RefineAssignedLocal(*local, payload);
  }
  if (condition) {
    refinements_.SetCondition(local->id, condition);
  }
  if (constant) {
    constant_bindings_.insert_or_assign(local->id, *constant);
  }
}

void TypeChecker::CheckReturn(const Statement& statement, const Type& return_type) {
  if (!IsValid(return_type) && !lambda_scopes_.empty()) {
    InferLambdaReturn(statement);
    return;
  }
  Type expected_type = return_type;
  if (in_async_function_ && return_type.kind == Type::Kind::Future) {
    const auto arguments = generic_arguments_.find(return_type.name);
    if (arguments != generic_arguments_.end() && arguments->second.size() == 1) {
      expected_type = arguments->second.front();
    }
  }
  if (expected_type.kind == Type::Kind::Void) {
    CheckVoidReturn(statement, return_type);
    return;
  }
  if (!statement.expression) {
    AddDiagnostic(statement.location, "non-void function must return a value");
  } else {
    const Type value = CheckExpression(*statement.expression, &expected_type);
    if (expected_type.kind == Type::Kind::Bool && !expected_type.nullable && IsValid(value)) {
      RecordPredicateReturn(*statement.expression);
    }
    if (!in_async_function_ || value.kind != Type::Kind::Dynamic) {
      RecordConversion(*statement.expression, expected_type, value);
    } else {
      DiagnoseDynamicConversion(*statement.expression, expected_type, value);
    }
    const bool adopts_future = in_async_function_ && return_type.kind == Type::Kind::Future &&
                               CanAssign(return_type, value);
    if (IsValid(value) && !CanAssign(expected_type, value) && !adopts_future) {
      AddDiagnostic(statement.location, "cannot return '" + TypeNameFor(value) +
                                            "' from function returning '" +
                                            TypeNameFor(expected_type) + "'");
    }
  }
}

void TypeChecker::CheckVoidReturn(const Statement& statement, const Type& return_type) {
  if (!statement.expression) {
    return;
  }
  const Type expected{.kind = Type::Kind::Void, .name = kVoidTypeName};
  const auto value = CheckExpression(*statement.expression, &expected);
  const bool async_payload =
      in_async_function_ && (value.kind == Type::Kind::Dynamic || CanAssign(return_type, value));
  if (IsValid(value) && value.kind != Type::Kind::Void && value.kind != Type::Kind::Never &&
      !async_payload) {
    AddDiagnostic(statement.location, "void function cannot return a value");
  }
}

TypeChecker::Type TypeChecker::CheckIntegerLiteral(const Expression& expression) {
  if (!expression.IntegerValue()) {
    AddDiagnostic(expression.location, "integer literal is out of range");
    return InvalidType();
  }
  return {.kind = Type::Kind::Int, .name = kIntTypeName};
}

TypeChecker::Type TypeChecker::CheckIndex(const Expression& expression) {
  auto object = CheckOperandCapability(*expression.object);
  const Type index = CheckValueExpression(*expression.index);
  const Type integer{.kind = Type::Kind::Int, .name = kIntTypeName};
  RecordConversion(*expression.index, integer, index);
  if (!CanAssign(integer, index)) {
    AddDiagnostic(expression.index->location, "index must be int");
  }
  if (object.kind == Type::Kind::Dynamic) {
    return object;
  }
  if (CheckReceiverNullability(expression, object) == CheckStatus::Failed) {
    return InvalidType();
  }
  if (object.kind != Type::Kind::Array && object.kind != Type::Kind::ReactiveList &&
      object.kind != Type::Kind::String && object.kind != Type::Kind::ByteArray &&
      object.kind != Type::Kind::RegExpMatch) {
    AddDiagnostic(expression.location,
                  "indexing requires an array, ByteArray, string, or RegExpMatch");
  }
  if (object.kind == Type::Kind::String) {
    facts_.builtin_calls.insert_or_assign(&expression, Builtin::StringIndex);
    return object;
  }
  if (object.kind == Type::Kind::RegExpMatch) {
    facts_.builtin_calls.insert_or_assign(&expression, Builtin::RegExpMatchGroup);
    return NullableType(Type{.kind = Type::Kind::String, .name = kStringTypeName});
  }
  if (object.kind == Type::Kind::ByteArray) {
    return {.kind = Type::Kind::Int, .name = kIntTypeName};
  }
  if (object.kind != Type::Kind::Array && object.kind != Type::Kind::ReactiveList) {
    return InvalidType();
  }
  return array_elements_.at(object.name);
}

void TypeChecker::PreferReactiveListLiterals(const Expression& expression) {
  if (expression.kind == Expression::Kind::ArrayLiteral) {
    reactive_list_literals_.insert(&expression);
  } else if (expression.kind == Expression::Kind::Conditional) {
    PreferReactiveListLiterals(*expression.left);
    PreferReactiveListLiterals(*expression.right);
  } else if (expression.kind == Expression::Kind::Match) {
    for (const auto& arm : expression.arms) {
      PreferReactiveListLiterals(*arm.value);
    }
  }
}

TypeChecker::Type TypeChecker::CheckArrayElements(const Expression& expression, Type element_type) {
  const auto context = IsValid(element_type) ? LiteralContext::Expected : LiteralContext::Inferred;
  for (const auto& element : expression.elements) {
    CheckLiteralElement(
        *element, element_type, context,
        {.subject = "array element", .void_error = "array elements must be values"});
  }
  return element_type;
}

TypeChecker::Type TypeChecker::CheckArrayLiteral(const Expression& expression,
                                                 const Type* expected) {
  Type element_type;
  const bool reactive = expected != nullptr && (expected->kind == Type::Kind::Array ||
                                                expected->kind == Type::Kind::ReactiveList)
                            ? expected->kind == Type::Kind::ReactiveList
                            : reactive_list_literals_.contains(&expression);
  if (!reactive && expected != nullptr && expected->kind == Type::Kind::Dynamic) {
    element_type = *expected;
  }
  if (expected != nullptr &&
      (expected->kind == Type::Kind::Array || expected->kind == Type::Kind::ReactiveList)) {
    const auto array = NonNullable(*expected);
    element_type = array_elements_.at(array.name);
  }
  element_type = CheckArrayElements(expression, element_type);
  if (!IsValid(element_type)) {
    if (expression.elements.empty()) {
      AddDiagnostic(expression.location, reactive ? "empty Reactive.list requires an element type"
                                                  : "empty array requires an expected array type");
    }
    return InvalidType();
  }
  return reactive ? ReactiveListType(element_type) : ArrayType(element_type);
}

TypeChecker::Type TypeChecker::CheckUnary(const Expression& expression) {
  const bool increment =
      expression.operation == TokenKind::PlusPlus || expression.operation == TokenKind::MinusMinus;
  Type operand = increment ? CheckExpression(*expression.operand, nullptr)
                           : CheckValueExpression(*expression.operand);
  operand = ParameterCapability(operand, expression.operand->location);
  if (increment) {
    static_cast<void>(CheckAssignedBinding(*expression.operand));
    CheckBuiltinAssignment(*expression.operand);
    if (!IsAssignable(*expression.operand)) {
      AddDiagnostic(expression.operand->location, "increment operand is not assignable");
    }
    if (expression.operand->kind == Expression::Kind::Member) {
      CheckMemberAssignment(*expression.operand);
    }
    InvalidateReactiveWrite(*expression.operand);
  }
  if (expression.operation == TokenKind::Bang) {
    CheckBooleanOperand(*expression.operand, operand, "'!' requires a bool operand");
    return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
  }
  if (operand.kind == Type::Kind::Dynamic) {
    if (expression.operation == TokenKind::Minus) {
      return operand;
    }
    const Type integer{.kind = Type::Kind::Int, .name = kIntTypeName};
    RecordConversion(*expression.operand, integer, operand);
    return integer;
  }
  if ((expression.operation == TokenKind::Tilde || expression.operation == TokenKind::PlusPlus ||
       expression.operation == TokenKind::MinusMinus) &&
      (operand.kind != Type::Kind::Int || operand.nullable)) {
    DiagnoseOperandMismatch(*expression.operand, operand, "integer unary operator requires int");
    return InvalidType();
  }
  if (expression.operation == TokenKind::Minus && !IsNumeric(operand)) {
    DiagnoseOperandMismatch(*expression.operand, operand, "unary '-' requires a numeric operand");
    return InvalidType();
  }
  return operand;
}

TypeChecker::Type TypeChecker::RecordDynamicOperands(const Expression& expression,
                                                     const Type& left,
                                                     const Type& right) {
  const Type dynamic{.kind = Type::Kind::Dynamic, .name = kDynamicTypeName};
  RecordConversion(*expression.left, dynamic, left);
  RecordConversion(*expression.right, dynamic, right);
  return dynamic;
}

TypeChecker::Type TypeChecker::CheckConditional(const Expression& expression,
                                                const Type* expected,
                                                ReactiveReadExpectation read) {
  const auto condition = CheckValueExpression(*expression.operand);
  CheckBooleanOperand(*expression.operand, condition, "conditional condition must be bool");
  const auto check_branch = [&](const Expression& branch, ConditionTruth truth,
                                const Type* context) {
    return CaptureRefinedBranch(*expression.operand, truth, [&] {
      return read.type != nullptr ? CheckExpressionCore(branch, nullptr, read)
                                  : CheckExpression(branch, context);
    });
  };
  // 先取得无需上下文的分支证据，再检查空字面量或未定型回调；两条分支的流事实仍独立。
  const bool defer_true = expected == nullptr && !CanCheckExpression(*expression.left, nullptr) &&
                          CanCheckExpression(*expression.right, nullptr);
  const std::array branches{expression.left.get(), expression.right.get()};
  constexpr std::array outcomes{ConditionTruth::AlwaysTrue, ConditionTruth::AlwaysFalse};
  const std::size_t first = defer_true ? 1 : 0;
  const auto second = 1 - first;
  std::array<std::pair<Type, RefinementDelta>, 2> checked;
  auto& first_result = checked[first];
  first_result = check_branch(*branches[first], outcomes[first], expected);
  const auto* context = expected;
  if (context == nullptr && IsValid(first_result.first) &&
      !CanCheckExpression(*branches[second], nullptr)) {
    context = &first_result.first;
  }
  checked[second] = check_branch(*branches[second], outcomes[second], context);
  auto& [when_true, true_facts] = checked[0];
  auto& [when_false, false_facts] = checked[1];
  if (read.type != nullptr) {
    const bool true_reader = IsForwardedReader(when_true, read.type);
    const bool false_reader = IsForwardedReader(when_false, read.type);
    if (true_reader != false_reader) {
      ReadMixedConditionalBranch(branches, checked, true_reader ? 0U : 1U);
    } else if (true_reader) {
      expected = read.type;
    }
  }
  const bool true_completes = ExpressionCanComplete(*expression.left);
  const bool false_completes = ExpressionCanComplete(*expression.right);
  refinements_.MergeAlternatives(true_facts, false_facts,
                                 {.first = true_completes, .second = false_completes});
  if (!ExpressionCanComplete(*expression.operand) || (!true_completes && !false_completes)) {
    return {.kind = Type::Kind::Never, .name = kNeverTypeName};
  }
  if (!true_completes) {
    return when_false;
  }
  if (!false_completes) {
    return when_true;
  }
  return MergeConditionalTypes(expression, when_true, when_false, expected);
}

void TypeChecker::ReadMixedConditionalBranch(std::span<const Expression* const, 2> branches,
                                             std::span<std::pair<Type, RefinementDelta>, 2> checked,
                                             std::size_t branch) {
  if (!ExpressionCanComplete(*branches[1U - branch])) {
    return;
  }
  auto& [type, changes] = checked[branch];
  const auto checkpoint = refinements_.BeginBranch();
  refinements_.Apply(changes);
  type = ReadReactiveValue(*branches[branch], type);
  changes = refinements_.Capture(checkpoint);
}

TypeChecker::Type TypeChecker::MergeConditionalTypes(const Expression& expression,
                                                     const Type& when_true,
                                                     const Type& when_false,
                                                     const Type* expected) {
  if ((when_true.kind == Type::Kind::Dynamic || when_false.kind == Type::Kind::Dynamic) &&
      when_true.kind != Type::Kind::Void && when_false.kind != Type::Kind::Void) {
    return RecordDynamicOperands(expression, when_true, when_false);
  }
  if (CanAssign(when_true, when_false)) {
    return when_true;
  }
  if (CanAssign(when_false, when_true)) {
    return when_false;
  }
  if (const auto common =
          TypeInference::CommonType(DescribeType(when_true), DescribeType(when_false))) {
    return ResolveType(*common, VoidTypePolicy::Allowed);
  }
  if (expected != nullptr && CanAssign(*expected, when_true) && CanAssign(*expected, when_false)) {
    return *expected;
  }
  AddDiagnostic(expression.location, "conditional branches must have a common type");
  return InvalidType();
}

TypeChecker::Type TypeChecker::CheckCompoundAssignment(const Expression& expression) {
  if (CheckAssignmentTarget(*expression.left) == CheckStatus::Failed) {
    return InvalidType();
  }
  const auto binding = CheckAssignedBinding(*expression.left);
  const auto left = CheckExpression(*expression.left, nullptr);
  const auto right = CheckExpression(*expression.right, &left);
  if (expression.left->kind == Expression::Kind::Member) {
    CheckMemberAssignment(*expression.left);
  }
  InvalidateReactiveWrite(*expression.left);
  if (left.kind == Type::Kind::Dynamic || right.kind == Type::Kind::Dynamic) {
    RecordConversion(*expression.right, left, right);
    if (binding) {
      refinements_.Invalidate(binding->id);
    }
    return left.kind == Type::Kind::Dynamic ? left
                                            : CheckCompoundAssignmentTypes(expression, left, left);
  }
  CheckBuiltinAssignment(*expression.left);
  if (!IsValid(left) || !IsValid(right)) {
    return InvalidType();
  }
  return CheckCompoundAssignmentTypes(expression, left, right);
}

TypeChecker::Type TypeChecker::CheckCompoundAssignmentTypes(const Expression& expression,
                                                            const Type& left,
                                                            const Type& right) {
  const auto operation = expression.operation;
  if (!IsSameType(left, right)) {
    DiagnoseBinaryOperandMismatch(expression, left, right,
                                  "compound assignment operands must have the same type");
    return InvalidType();
  }
  const bool bitwise = operation == TokenKind::Ampersand || operation == TokenKind::Pipe ||
                       operation == TokenKind::Caret || operation == TokenKind::ShiftLeft ||
                       operation == TokenKind::ShiftRight ||
                       operation == TokenKind::ShiftUnsignedRight;
  if (bitwise && (left.kind != Type::Kind::Int || left.nullable)) {
    DiagnoseBinaryOperandMismatch(expression, left, right,
                                  "bitwise assignment requires int operands");
    return InvalidType();
  }
  if (operation == TokenKind::Percent && (left.kind != Type::Kind::Int || left.nullable)) {
    DiagnoseBinaryOperandMismatch(expression, left, right,
                                  "remainder assignment requires int operands");
    return InvalidType();
  }
  if (left.kind == Type::Kind::String && operation == TokenKind::Plus) {
    return left;
  }
  if (!IsNumeric(left) && !bitwise) {
    DiagnoseBinaryOperandMismatch(expression, left, right,
                                  "compound assignment requires numeric operands");
    return InvalidType();
  }
  return left;
}

TypeChecker::Type TypeChecker::CheckBinary(const Expression& expression, const Type* expected) {
  if (expression.operation == TokenKind::Equal) {
    return CheckAssignment(expression);
  }
  if (expression.operation == TokenKind::EqualEqual ||
      expression.operation == TokenKind::BangEqual) {
    return CheckEqualityOperands(expression);
  }
  if (expression.operation == TokenKind::QuestionQuestion) {
    return CheckCoalesce(expression, expected);
  }
  const auto& lhs = *expression.left;
  const auto& rhs = *expression.right;
  const auto left = CheckValueExpression(lhs);
  const bool logical =
      expression.operation == TokenKind::AndAnd || expression.operation == TokenKind::OrOr;
  const auto right_branch = expression.operation == TokenKind::AndAnd ? ConditionTruth::AlwaysTrue
                                                                      : ConditionTruth::AlwaysFalse;
  std::optional<Refinements::Checkpoint> checkpoint;
  if (logical) {
    checkpoint = BeginRefinedBranch(lhs, right_branch);
  }
  const auto right = CheckValueExpression(rhs);
  if (checkpoint) {
    auto changes = refinements_.Capture(*checkpoint);
    if (ExpressionCanComplete(rhs)) {
      refinements_.MergeAlternatives(changes, {}, {.first = true, .second = true});
    } else {
      RefineCondition(lhs, NegateConditionTruth(right_branch));
    }
  }
  return CheckBinaryTypes(expression, left, right);
}

TypeChecker::Type TypeChecker::CheckCoalesce(const Expression& expression, const Type* expected) {
  const Type left_context = expected != nullptr ? NullableType(*expected) : InvalidType();
  const auto& left_operand = *expression.left;
  const auto& right_operand = *expression.right;
  auto left = CheckExpressionCore(left_operand, IsValid(left_context) ? &left_context : nullptr);
  auto coalesce_type = NullableReaderType(
      left_operand.kind == Expression::Kind::Name ? LookupLocal(left_operand.text) : nullptr);
  if (const auto reader = ReactiveReadCapability(left); reader && reader->nullable) {
    coalesce_type = *reader;
  }
  Type right;
  if (coalesce_type) {
    right = CheckExpression(right_operand, &*coalesce_type);
  } else {
    left = ReadReactiveValue(left_operand, left);
    right = CheckValueExpression(right_operand, expected);
  }
  return CheckBinaryTypes(expression, left, right);
}

std::optional<TypeChecker::Type> TypeChecker::NullableReaderType(const LocalBinding* binding) {
  if (binding != nullptr) {
    if (auto reader = ReactiveReadCapability(binding->type); reader && reader->nullable) {
      return reader;
    }
  }
  return std::nullopt;
}

TypeChecker::Type TypeChecker::CheckEqualityOperands(const Expression& expression) {
  const auto& lhs = *expression.left;
  const auto& rhs = *expression.right;
  const auto reader_for = [this](const Expression& operand, const Expression& other,
                                 const Type& type) -> std::optional<Type> {
    if (other.kind == Expression::Kind::NullLiteral && operand.kind == Expression::Kind::Name &&
        NullableReaderType(LookupLocal(operand.text))) {
      return std::nullopt;
    }
    return ReactiveReadCapability(type);
  };
  auto left = CheckExpressionCore(lhs, nullptr);
  const auto left_reader = reader_for(lhs, rhs, left);
  const bool read_left = left_reader && !left_reader->nullable;
  if (read_left) {
    // 左操作数的 getter 可以改写捕获变量，右操作数只能依赖跨调用稳定的事实。
    InvalidateCapturedRefinements();
  }
  auto right = CheckExpressionCore(rhs, nullptr);
  const auto right_reader = reader_for(rhs, lhs, right);
  if (left_reader && right_reader && (left_reader->nullable || right_reader->nullable) &&
      NonNullableTypeName(*left_reader) == NonNullableTypeName(*right_reader)) {
    return CheckBinaryTypes(expression, left, right);
  }
  if (read_left) {
    left = RecordReactiveLoad(lhs, *left_reader);
  }
  if (right_reader && !right_reader->nullable) {
    InvalidateCapturedRefinements();
    right = RecordReactiveLoad(rhs, *right_reader);
  }
  return CheckBinaryTypes(expression, left, right);
}

TypeChecker::Type TypeChecker::CheckEqualityTypes(const Expression& expression,
                                                  const Type& left,
                                                  const Type& right) {
  if (left.kind == Type::Kind::Void || right.kind == Type::Kind::Void) {
    AddDiagnostic(expression.location, "equality requires value operands");
    return InvalidType();
  }
  const bool null_comparison = left.kind == Type::Kind::Null || right.kind == Type::Kind::Null;
  if (null_comparison) {
    return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
  }
  const auto lhs = NonNullable(left);
  const auto rhs = NonNullable(right);
  if (IsSameType(lhs, rhs)) {
    return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
  }
  if (left.kind == Type::Kind::Parameter || right.kind == Type::Kind::Parameter) {
    return CheckBoundBinaryTypes(expression, left, right);
  }
  if (left.kind == Type::Kind::Dynamic || right.kind == Type::Kind::Dynamic) {
    static_cast<void>(RecordDynamicOperands(expression, left, right));
    return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
  }
  if (!IsNominalType(lhs.kind) || !IsNominalType(rhs.kind) ||
      (!IsSubtype(lhs, rhs) && !IsSubtype(rhs, lhs))) {
    AddDiagnostic(expression.location, "comparison requires the same type or related object types");
    return InvalidType();
  }
  return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
}

TypeChecker::Type TypeChecker::CheckBinaryTypes(const Expression& expression,
                                                const Type& left,
                                                const Type& right) {
  if (!IsValid(left) || !IsValid(right)) {
    return InvalidType();
  }
  if (left.kind == Type::Kind::Never) {
    return left;
  }
  switch (expression.operation) {
    case TokenKind::AndAnd:
    case TokenKind::OrOr:
      return CheckLogicalTypes(expression, left, right);
    case TokenKind::QuestionQuestion:
      return CheckCoalesceTypes(expression, left, right);
    default:
      break;
  }
  if (right.kind == Type::Kind::Never) {
    return right;
  }
  if (expression.operation == TokenKind::EqualEqual ||
      expression.operation == TokenKind::BangEqual) {
    return CheckEqualityTypes(expression, left, right);
  }
  if (left.kind == Type::Kind::Parameter || right.kind == Type::Kind::Parameter) {
    return CheckBoundBinaryTypes(expression, left, right);
  }
  if ((left.kind == Type::Kind::Dynamic || right.kind == Type::Kind::Dynamic) &&
      left.kind != Type::Kind::Void && right.kind != Type::Kind::Void) {
    const auto dynamic = RecordDynamicOperands(expression, left, right);
    const bool comparison = expression.operation == TokenKind::Less ||
                            expression.operation == TokenKind::LessEqual ||
                            expression.operation == TokenKind::Greater ||
                            expression.operation == TokenKind::GreaterEqual;
    return comparison ? Type{.kind = Type::Kind::Bool, .name = kBoolTypeName} : dynamic;
  }
  if (expression.operation == TokenKind::Ampersand || expression.operation == TokenKind::Pipe ||
      expression.operation == TokenKind::Caret || expression.operation == TokenKind::ShiftLeft ||
      expression.operation == TokenKind::ShiftRight ||
      expression.operation == TokenKind::ShiftUnsignedRight ||
      expression.operation == TokenKind::Percent) {
    return CheckIntegerTypes(expression, left, right);
  }
  if (expression.operation == TokenKind::Less || expression.operation == TokenKind::LessEqual ||
      expression.operation == TokenKind::Greater ||
      expression.operation == TokenKind::GreaterEqual) {
    return CheckRelationalTypes(expression, left, right);
  }
  if (expression.operation == TokenKind::Plus &&
      (left.kind == Type::Kind::String || right.kind == Type::Kind::String) &&
      CanFormatString(left) && CanFormatString(right)) {
    return {.kind = Type::Kind::String, .name = kStringTypeName};
  }
  if (!IsNumeric(left) || !IsSameType(left, right)) {
    DiagnoseBinaryOperandMismatch(expression, left, right,
                                  "arithmetic operands must have the same numeric type");
    return InvalidType();
  }
  return left;
}

TypeChecker::Type TypeChecker::CheckBoundBinaryTypes(const Expression& expression,
                                                     const Type& left,
                                                     const Type& right) {
  const auto left_capability = ParameterCapability(left, expression.left->location);
  const auto right_capability = ParameterCapability(right, expression.right->location);
  return CheckBinaryTypes(expression, left_capability, right_capability);
}

TypeChecker::Type TypeChecker::CheckLogicalTypes(const Expression& expression,
                                                 const Type& left,
                                                 const Type& right) {
  CheckBooleanOperand(*expression.left, left, "logical operands must be bool");
  CheckBooleanOperand(*expression.right, right, "logical operands must be bool");
  return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
}

TypeChecker::Type TypeChecker::CheckCoalesceTypes(const Expression& expression,
                                                  const Type& left,
                                                  const Type& right) {
  const auto* local = expression.left->kind == Expression::Kind::Name
                          ? LookupLocal(expression.left->text)
                          : nullptr;
  // 非空事实只描述当前读取；?? 的可空契约仍由局部变量的声明类型决定。
  auto source = local != nullptr && local->type.nullable &&
                        !facts_.reactive_loads.contains(expression.left.get())
                    ? local->type
                    : left;
  if (!source.nullable && source.kind != Type::Kind::Null && source.kind != Type::Kind::Dynamic) {
    AddDiagnostic(expression.left->location, "left operand of coalesce must be nullable");
  }
  if (right.kind == Type::Kind::Never) {
    return source.kind == Type::Kind::Null ? right : NonNullable(source);
  }
  if (source.kind == Type::Kind::Null) {
    return right;
  }
  if (left.kind == Type::Kind::Dynamic || right.kind == Type::Kind::Dynamic) {
    return RecordDynamicOperands(expression, left, right);
  }
  if (CanAssign(source, right)) {
    return right;
  }
  if (CanAssign(right, source)) {
    return source;
  }
  AddDiagnostic(expression.location, "coalesce operands must have a common type");
  return InvalidType();
}

TypeChecker::Type TypeChecker::CheckIntegerTypes(const Expression& expression,
                                                 const Type& left,
                                                 const Type& right) {
  if (left.kind != Type::Kind::Int || right.kind != Type::Kind::Int || left.nullable ||
      right.nullable) {
    const std::string_view message = expression.operation == TokenKind::Percent
                                         ? "remainder operands must be int"
                                         : "bitwise operands must be int";
    DiagnoseBinaryOperandMismatch(expression, left, right, message);
    return InvalidType();
  }
  return left;
}

TypeChecker::Type TypeChecker::CheckRelationalTypes(const Expression& expression,
                                                    const Type& left,
                                                    const Type& right) {
  if (!IsNumeric(left) || !IsSameType(left, right)) {
    DiagnoseBinaryOperandMismatch(expression, left, right,
                                  "relational operands must have the same numeric type");
    return InvalidType();
  }
  return {.kind = Type::Kind::Bool, .name = kBoolTypeName};
}

TypeChecker::Type TypeChecker::CheckAssignment(const Expression& expression) {
  const auto& target = *expression.left;
  const auto& value = *expression.right;
  if (CheckAssignmentTarget(target) == CheckStatus::Failed) {
    return InvalidType();
  }
  const auto binding = CheckAssignedBinding(target);
  Type left = CheckExpression(target, nullptr);
  if (binding) {
    parameter_usage_.Write(target, binding->id);
    left = binding->type;
  }
  if (target.kind == Expression::Kind::Member) {
    CheckMemberAssignment(target, MemberWrite::Assignment);
  }
  CheckBuiltinAssignment(target);
  const Type right = CheckExpression(value, &left);
  RecordConversion(value, left, right);
  const bool valid = IsValid(left) && IsValid(right);
  const bool assignable = valid && CanAssign(left, right);
  InvalidateReactiveWrite(target);
  if (binding) {
    RefineAssignedLocal(*binding, assignable ? right : InvalidType());
  }
  if (valid && !assignable) {
    AddDiagnostic(expression.location, "assignment types do not match");
    return InvalidType();
  }
  return left;
}

std::optional<TypeChecker::LocalBinding> TypeChecker::CheckAssignedBinding(
    const Expression& target) {
  if (target.kind != Expression::Kind::Name) {
    return std::nullopt;
  }
  const auto binding = LookupValueBinding(target.text);
  const auto* local = binding.local;
  if (local == nullptr) {
    const auto* global = binding.global;
    if (global == nullptr) {
      AddDiagnostic(target.location, "cannot assign to an immutable global binding");
    } else if (global->declaration->binding == BindingKind::Constant) {
      AddDiagnostic(target.location, "cannot assign to const binding '" + target.text + "'");
    }
    return std::nullopt;
  }
  if (local->kind == BindingKind::Constant) {
    AddDiagnostic(target.location, "cannot assign to const binding '" + target.text + "'");
  }
  // 后续表达式检查可扩展 lambda 作用域表，调用方跨检查持有绑定值。
  return *local;
}

TypeChecker::CheckStatus TypeChecker::CheckReceiverNullability(const Expression& access,
                                                               const Type& receiver) {
  if (receiver.nullable) {
    AddDiagnostic(access.object->location, "nullable receiver requires a non-null check");
    return CheckStatus::Failed;
  }
  return CheckStatus::Succeeded;
}

void TypeChecker::CheckBuiltinAssignment(const Expression& target) {
  if (facts_.builtin_calls.contains(&target)) {
    AddDiagnostic(target.location, "builtin properties and indexed values are immutable");
  }
}

TypeChecker::CheckStatus TypeChecker::CheckAssignmentTarget(const Expression& target) {
  if (!IsAssignable(target)) {
    AddDiagnostic(target.location, "left side of assignment is not assignable");
    return CheckStatus::Failed;
  }
  return CheckStatus::Succeeded;
}

TypeChecker::CheckStatus TypeChecker::CheckConstFieldAssignment(const Expression& member,
                                                                const ClassInfo::Field& field,
                                                                MemberWrite mode) {
  if (field.declaration->reactivity == Reactivity::Computed) {
    AddDiagnostic(member.location, "cannot assign to computed field '" + member.text + "'");
    return CheckStatus::Failed;
  }
  if (field.binding != BindingKind::Constant) {
    return CheckStatus::Succeeded;
  }
  if (mode == MemberWrite::Assignment && in_constructor_ && lambda_scopes_.empty() &&
      owner_->type.name == field.owner && member.object->kind == Expression::Kind::Name &&
      member.object->text == kReceiverName) {
    return CheckStatus::Succeeded;
  }
  AddDiagnostic(member.location, "cannot assign to const field '" + member.text + "'");
  return CheckStatus::Failed;
}

void TypeChecker::CheckInstanceMemberAssignment(const Expression& member,
                                                const ClassInfo& owner,
                                                MemberWrite mode) {
  if (const auto* field = owner.FindField(member.text); field != nullptr) {
    static_cast<void>(CheckConstFieldAssignment(member, *field, mode));
    return;
  }
  bool read_only = false;
  const auto& methods = owner.methods;
  const auto method = methods.find(member.text);
  if (method != methods.end()) {
    const auto& signature = method->second;
    if (signature.is_setter) {
      CheckAccess(signature.setter_visibility, signature.setter_owner, member.location);
      read_only = !signature.setter_parameter_type.has_value();
    } else {
      read_only = true;
    }
  }
  if (read_only) {
    AddDiagnostic(member.location, "methods and enum members are immutable");
  }
}

void TypeChecker::CheckMemberAssignment(const Expression& member, MemberWrite mode) {
  const auto& object = *member.object;
  const auto* receiver = facts_.FindValueType(object);
  if (receiver != nullptr && receiver->value_layout != nullptr) {
    CheckStructWriteTarget(object);
  }
  bool read_only =
      facts_.interface_members.contains(&member) || facts_.builtin_method_values.contains(&member);
  if (const auto found = facts_.static_members.find(&member);
      found != facts_.static_members.end()) {
    const auto& owner = classes_.at(found->second.owner);
    if (const auto field = owner.static_fields.find(found->second.member);
        field != owner.static_fields.end() &&
        CheckConstFieldAssignment(member, field->second, mode) == CheckStatus::Failed) {
      return;
    }
    const auto source_id = owner.declaration->location.source_id;
    read_only = read_only || owner.methods.contains(found->second.member) ||
                (source_id < sources_.size() && IsStandardSourcePath(sources_[source_id].path));
  } else {
    const auto private_owner = IsPrivateName(member.text) ? facts_.private_members.find(&member)
                                                          : facts_.private_members.end();
    const bool has_private_owner = private_owner != facts_.private_members.end();
    if (receiver != nullptr && (receiver->kind == Type::Kind::Class || has_private_owner)) {
      const auto& owner =
          classes_.at(has_private_owner ? private_owner->second : NonNullableTypeName(*receiver));
      CheckInstanceMemberAssignment(member, owner, mode);
      return;
    }
    if (object.kind == Expression::Kind::Name && LookupLocal(object.text) == nullptr) {
      const auto type = types_.find(object.text);
      read_only = read_only || (type != types_.end() && type->second.kind == Type::Kind::Enum);
    }
  }
  if (read_only) {
    AddDiagnostic(member.location, "methods and enum members are immutable");
  }
}

}  // namespace vela::frontend
