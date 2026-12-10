#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/names.h"
#include "compiler/frontend/typing/type_inference.h"
#include "compiler/frontend/typing/type_name.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {

TypeChecker::FunctionContext::FunctionContext(TypeChecker& checker)
    : checker_(&checker),
      scopes_(std::exchange(checker.scopes_, {})),
      refinements_(std::exchange(checker.refinements_, {})),
      lambdas_(std::exchange(checker.lambda_scopes_, {})),
      constants_(std::exchange(checker.constant_bindings_, {})),
      signals_(std::exchange(checker.signal_bindings_, {})),
      computations_(std::exchange(checker.computed_bindings_, {})),
      predicate_(std::exchange(checker.predicate_scope_, std::nullopt)),
      owner_(std::exchange(checker.owner_, nullptr)),
      constructor_(std::exchange(checker.in_constructor_, false)),
      asynchronous_(std::exchange(checker.in_async_function_, false)),
      loop_(std::exchange(checker.loop_depth_, 0)),
      switching_(std::exchange(checker.switch_depth_, 0)) {}

TypeChecker::FunctionContext::~FunctionContext() {
  auto& checker = *checker_;
  checker.scopes_ = std::move(scopes_);
  checker.refinements_ = std::move(refinements_);
  checker.lambda_scopes_ = std::move(lambdas_);
  checker.constant_bindings_ = std::move(constants_);
  checker.signal_bindings_ = std::move(signals_);
  checker.computed_bindings_ = std::move(computations_);
  checker.predicate_scope_ = predicate_;
  checker.owner_ = owner_;
  checker.in_constructor_ = constructor_;
  checker.in_async_function_ = asynchronous_;
  checker.loop_depth_ = loop_;
  checker.switch_depth_ = switching_;
}

void TypeChecker::RecordInferredDeclarationType(SourceLocation location, const Type& type) {
  if (IsValid(type) && (checking_definitions_ || !inferred_declaration_types_.contains(location))) {
    inferred_declaration_types_.insert_or_assign(location, DescribeType(type));
  }
}

TypeChecker::Type TypeChecker::CheckInferredDeclarationType(const Expression& initializer,
                                                            const Type& type) {
  if (type.kind == Type::Kind::Null) {
    AddDiagnostic(initializer.location, "cannot infer a value type from " + TypeNameFor(type) +
                                            "; add a type annotation");
    return InvalidType();
  }
  return CheckDeclarationValueType(initializer, type);
}

TypeChecker::Type TypeChecker::CheckDeclarationValueType(const Expression& initializer,
                                                         const Type& type) {
  if (type.kind == Type::Kind::Void) {
    AddDiagnostic(initializer.location, "void is not a value type");
    return InvalidType();
  }
  return type;
}

void TypeChecker::DeclareReceiver(const Function& function, const ClassInfo& owner) {
  // 接收者身份跨默认值检查和函数体检查保持稳定。
  const auto* body = function.body.get();
  const auto binding_id = body == nullptr ? next_binding_id_++ : BindingIdentity(body);
  scopes_.back().try_emplace(kReceiverName, LocalBinding{
                                                .type = owner.type,
                                                .kind = BindingKind::Constant,
                                                .id = binding_id,
                                                .scope = scopes_.size() - 1,
                                            });
}

void TypeChecker::BindFunctionParameter(const Function& function,
                                        const Parameter& parameter,
                                        const Type& type,
                                        BindingKind kind) {
  if (const auto* binding =
          DeclareLocal(parameter.name, type, parameter.location, kind, &parameter);
      binding != nullptr && function.body) {
    parameter_usage_.Declare(parameter, binding->id);
  }
}

void TypeChecker::QueueParameterInference(const Function& function,
                                          FunctionInfo& signature,
                                          const ClassInfo* owner) {
  if (function.HasInferredDefaults()) {
    pending_parameters_.emplace(&signature, PendingParameters{
                                                .function = &function,
                                                .owner = owner,
                                            });
  }
}

TypeChecker::Type TypeChecker::InferDefaultType(const Parameter& parameter) {
  if (const auto cached = inferred_parameters_.find(&parameter);
      cached != inferred_parameters_.end()) {
    return cached->second;
  }
  if (!inferring_parameters_.insert(&parameter).second) {
    AddDiagnostic(parameter.location, "cyclic parameter type inference requires a type annotation");
    return InvalidType();
  }
  const auto& initializer = *parameter.initializer;
  const auto type =
      CheckInferredDeclarationType(initializer, CheckParameterDefault(initializer, nullptr));
  inferred_parameters_.emplace(&parameter, type);
  RecordInferredDeclarationType(parameter.location, type);
  inferring_parameters_.erase(&parameter);
  return type;
}

TypeChecker::Type TypeChecker::CheckParameterDefault(const Expression& initializer,
                                                     const Type* expected) {
  // 调用者可以提供该实参。默认表达式内部的写入不能单独证明后续参数或函数体的收窄。
  const auto branch = refinements_.BeginBranch();
  const auto type = CheckExpression(initializer, expected);
  auto changes = refinements_.Capture(branch);
  refinements_.MergeAlternatives(changes, {},
                                 {.first = ExpressionCanComplete(initializer), .second = true});
  return type;
}

void TypeChecker::CompleteParameterInference(const FunctionInfo& signature) {
  const auto found = pending_parameters_.find(&signature);
  if (found == pending_parameters_.end()) {
    return;
  }
  const auto [target, pending] = *found;
  pending_parameters_.erase(found);
  InferDefaultParameters(*pending.function, *target, pending.owner);
}

TypeChecker::FunctionInfo TypeChecker::ResolveSignatureWithDefaults(const Function& function,
                                                                    const ClassInfo* owner) {
  auto signature = ResolveSignature(function);
  InferDefaultParameters(function, signature, owner);
  return signature;
}

void TypeChecker::InferDefaultParameters(const Function& function,
                                         FunctionInfo& signature,
                                         const ClassInfo* owner) {
  bool needs_scope = false;
  for (const auto& parameter : function.parameters) {
    if (!parameter.HasInferredDefault()) {
      continue;
    }
    auto& type = signature.parameters.at(signature.parameter_indices.at(parameter.name)).type;
    if (!IsValid(type)) {
      const auto cached = inferred_parameters_.find(&parameter);
      if (cached == inferred_parameters_.end()) {
        needs_scope = true;
        break;
      }
      type = cached->second;
    }
  }
  if (!needs_scope) {
    return;
  }
  std::optional<FunctionContext> context;
  if (!function.name.empty()) {
    context.emplace(*this);
    if (owner == nullptr) {
      const auto found = method_default_owners_.find(&function);
      if (found != method_default_owners_.end()) {
        owner = found->second;
      }
    }
    owner_ = owner;
    in_async_function_ = function.is_async;
    in_constructor_ = function.name == kConstructorName;
  }
  BeginScope();
  if (owner != nullptr && function.storage == MemberStorage::Instance && !in_constructor_) {
    DeclareReceiver(function, *owner);
  }
  for (const auto& parameter : function.parameters) {
    if (parameter.binding != Parameter::Binding::Local) {
      continue;
    }
    auto& type = signature.parameters.at(signature.parameter_indices.at(parameter.name)).type;
    if (parameter.HasInferredDefault() && !IsValid(type)) {
      type = InferDefaultType(parameter);
    }
    BindFunctionParameter(function, parameter, type, BindingKind::Mutable);
  }
  EndScope();
}

void TypeChecker::DeclareFunctionParameters(const Function& function,
                                            const FunctionInfo& signature,
                                            BindingKind kind) {
  CompleteParameterInference(signature);
  for (const auto& parameter : function.parameters) {
    if (parameter.binding != Parameter::Binding::Local) {
      continue;
    }
    const auto& type = signature.parameters.at(signature.parameter_indices.at(parameter.name)).type;
    if (parameter.initializer && !(inferred_parameters_.contains(&parameter) &&
                                   facts_.expression_types.contains(parameter.initializer.get()))) {
      const auto& initializer = *parameter.initializer;
      const auto actual = CheckParameterDefault(initializer, &type);
      RecordConversion(initializer, type, actual);
      if (IsValid(actual) && !CanAssign(type, actual)) {
        AddDiagnostic(initializer.location, "parameter default does not match its declared type");
      }
    }
    BindFunctionParameter(function, parameter, type, kind);
  }
}

void TypeChecker::CheckGeneratedFunction(std::size_t index, const ClassInfo* access_owner) {
  const auto* function = facts_.generated_functions.at(index).declaration.get();
  // 检查函数体可能生成其它函数，不能跨 vector 扩容借用签名。
  const auto signature = facts_.generated_functions.at(index).signature;
  const FunctionContext context(*this);
  owner_ = access_owner;
  in_async_function_ = function->is_async;
  BeginScope();
  DeclareFunctionParameters(*function, signature, BindingKind::Constant);
  const auto flow = CheckBlock(*function->body, signature.return_type);
  facts_.control_flow.insert_or_assign(function->body.get(), flow);
  EndScope();
}

TypeChecker::Type TypeChecker::CheckConstructorValue(const Expression& expression,
                                                     const ClassInfo& constructor,
                                                     const Type* expected) {
  const auto& declaration = *constructor.declaration;
  if (declaration.constructor_kind == ConstructorKind::Unavailable) {
    AddDiagnostic(expression.location, "class has no public constructor");
    return InvalidType();
  }
  CheckAccess(constructor.constructor.visibility, constructor.type.name, expression.location);
  auto signature = expected != nullptr && expected->kind == Type::Kind::Function
                       ? function_types_.at(NonNullable(*expected).name)
                       : constructor.constructor;
  if (!IsValid(signature.return_type)) {
    signature.return_type = constructor.type;
  }
  signature.optional_parameters.clear();
  const auto type = FunctionType(signature);
  const auto key =
      "$constructor.value." + std::string(constructor.type.name) + "." + std::string(type.name);
  if (const auto existing = function_value_ids_.find(key); existing != function_value_ids_.end()) {
    facts_.constructor_values.insert_or_assign(&expression, existing->second);
    return type;
  }
  const auto location = expression.location;
  auto function = std::make_unique<Function>();
  function->name = key;
  function->location = location;
  function->return_type = DescribeType(signature.return_type);
  function->body = std::make_unique<Statement>();
  function->body->kind = Statement::Kind::Block;
  function->body->location = location;
  auto returned = std::make_unique<Statement>();
  returned->kind = Statement::Kind::Return;
  returned->location = location;
  auto call = std::make_unique<Expression>();
  call->kind = Expression::Kind::Call;
  call->location = location;
  call->callee = std::make_unique<Expression>();
  call->callee->kind = Expression::Kind::Name;
  call->callee->text = constructor.type.name;
  call->callee->location = location;
  FunctionInfo implementation;
  implementation.return_type = signature.return_type;
  for (std::size_t index = 0; index < signature.parameters.size(); ++index) {
    const auto name = "$argument" + std::to_string(index);
    const auto& parameter_type = signature.parameters[index].type;
    function->parameters.push_back({
        .type = DescribeType(parameter_type),
        .name = name,
        .location = location,
        .initializer = {},
        .member_name = {},
    });
    implementation.AddParameter(name, parameter_type);
    auto argument = std::make_unique<Expression>();
    argument->kind = Expression::Kind::Name;
    argument->text = name;
    argument->location = location;
    call->arguments.push_back({
        .name = index < constructor.constructor.parameters.size()
                    ? constructor.constructor.parameters[index].name
                    : name,
        .location = location,
        .value = std::move(argument),
    });
  }
  returned->expression = std::move(call);
  function->body->statements.push_back(std::move(returned));
  const auto index = facts_.generated_functions.size();
  function_value_ids_.emplace(key, index);
  facts_.constructor_values.insert_or_assign(&expression, index);
  facts_.generated_functions.push_back(
      {.declaration = std::move(function), .signature = std::move(implementation)});
  CheckGeneratedFunction(index, owner_);
  return type;
}

TypeChecker::Type TypeChecker::FunctionType(const FunctionInfo& signature) {
  return FunctionType(signature.parameters, signature.return_type, signature.narrowed_parameter,
                      signature.false_narrowed_parameter);
}

TypeChecker::Type TypeChecker::FunctionType(std::span<const FunctionInfo::Parameter> parameters,
                                            const Type& return_type,
                                            const std::optional<Type>& narrowed_parameter,
                                            const std::optional<Type>& false_narrowed_parameter) {
  return RegisterFunctionType(
      MakeFunctionType(parameters, return_type, narrowed_parameter, false_narrowed_parameter),
      parameters, return_type, narrowed_parameter, false_narrowed_parameter);
}

TypeChecker::Type TypeChecker::RegisterFunctionType(
    Type type,
    std::span<const FunctionInfo::Parameter> parameters,
    const Type& return_type,
    const std::optional<Type>& narrowed_parameter,
    const std::optional<Type>& false_narrowed_parameter) {
  const auto [found, inserted] = function_types_.try_emplace(type.name);
  if (!inserted) {
    return type;
  }
  FunctionInfo positional;
  positional.return_type = return_type;
  positional.narrowed_parameter = narrowed_parameter;
  positional.false_narrowed_parameter = false_narrowed_parameter;
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    const auto& parameter = parameters[index].type;
    const auto key = std::to_string(index);
    positional.AddParameter(key, parameter);
  }
  found->second = std::move(positional);
  types_.try_emplace(type.name, type);
  return type;
}

TypeChecker::Type TypeChecker::ReactiveReadType(const Type& payload) {
  const auto [entry, inserted] = reactive_read_types_.try_emplace(payload.name);
  if (!inserted) {
    return entry->second;
  }
  const auto name =
      InternTypeName(std::string(kReactiveReadTypeName) + '<' + std::string(payload.name) + '>');
  entry->second = {
      .kind = Type::Kind::ReactiveRead,
      .name = name,
      .is_abstract = payload.is_abstract,
  };
  types_.try_emplace(name, entry->second);
  generic_arguments_.try_emplace(name, std::vector{payload});
  return entry->second;
}

const TypeChecker::Type& TypeChecker::ReactiveReadPayload(const Type& type) const {
  return generic_arguments_.at(NonNullableTypeName(type)).front();
}

TypeChecker::ReactiveReadExpectation TypeChecker::MakeReactiveReadExpectation(
    const Type& expected) const {
  return {.type = &expected, .payload = &ReactiveReadPayload(expected)};
}

bool TypeChecker::IsForwardedReader(const Type& actual, const Type* expected) {
  if (actual.kind == Type::Kind::ReactiveRead ||
      (actual.kind == Type::Kind::Null && expected != nullptr && expected->nullable)) {
    return true;
  }
  return actual.kind == Type::Kind::Parameter && ReactiveReadCapability(actual).has_value();
}

bool TypeChecker::HasKnownReaderResult(const Expression& expression, const Type* expected) {
  if (expression.kind == Expression::Kind::Name) {
    if (const auto* local = LookupLocal(expression.text)) {
      const auto* refined = refinements_.Find(local->id);
      return IsForwardedReader(refined == nullptr ? local->type : *refined, expected);
    }
    return false;
  }
  if (expression.kind == Expression::Kind::Conditional) {
    return HasKnownReaderResult(*expression.left, expected) &&
           HasKnownReaderResult(*expression.right, expected);
  }
  const bool call = expression.kind == Expression::Kind::Call;
  const auto& member = call ? *expression.callee : expression;
  if (member.kind != Expression::Kind::Member) {
    return false;
  }
  // 已经收窄的接收者只在当前求值点有效。声明明确的 reader 结果在此处执行。
  const auto* receiver = FindReaderReceiver(*member.object);
  if (receiver == nullptr) {
    return false;
  }
  const auto& owner = classes_.at(receiver->name);
  if (const auto* field = owner.FindField(member.text)) {
    if (!call) {
      return field->type.kind == Type::Kind::ReactiveRead;
    }
    return field->type.kind == Type::Kind::Function &&
           function_types_.at(NonNullableTypeName(field->type)).return_type.kind ==
               Type::Kind::ReactiveRead;
  }
  const auto method = owner.methods.find(member.text);
  return method != owner.methods.end() && (call || method->second.is_getter) &&
         method->second.return_type.kind == Type::Kind::ReactiveRead;
}

const TypeChecker::Type* TypeChecker::FindReaderReceiver(const Expression& expression) const {
  if (expression.kind != Expression::Kind::Name) {
    return nullptr;
  }
  const auto* local = LookupLocal(expression.text);
  const auto* refined = local == nullptr ? nullptr : refinements_.Find(local->id);
  if (refined == nullptr || refined->nullable) {
    return nullptr;
  }
  const auto& receiver =
      refined->kind == Type::Kind::ReactiveRead ? ReactiveReadPayload(*refined) : *refined;
  return receiver.kind == Type::Kind::Class && !receiver.nullable ? &receiver : nullptr;
}

const TypeChecker::Type* TypeChecker::ProjectReactiveReadContext(ReactiveReadExpectation read,
                                                                 const InferenceSignature* source) {
  if (source != nullptr && IsReactiveReadPattern(source->return_type)) {
    return read.type;
  }
  return read.payload;
}

TypeChecker::Refinements::Checkpoint TypeChecker::BeginClosureRefinements() {
  const auto checkpoint = refinements_.BeginBranch();
  // 闭包执行时，共享绑定可能已被重新赋值，响应式读取也可能产生新值。
  refinements_.Erase(assigned_bindings_);
  refinements_.Erase(signal_bindings_);
  refinements_.Erase(computed_bindings_);
  return checkpoint;
}

TypeChecker::Type TypeChecker::CheckReactiveRead(const Expression& expression,
                                                 ReactiveReadExpectation read) {
  if (const auto existing = facts_.reactive_reads.find(&expression);
      existing != facts_.reactive_reads.end()) {
    return facts_.closures.at(existing->second).type;
  }
  const auto* expected = read.type;
  if (HasKnownReaderResult(expression, expected)) {
    return CheckExpressionCore(expression, expected);
  }
  const auto checkpoint = BeginClosureRefinements();
  lambda_scopes_.push_back({
      .scope = scopes_.size(),
      .kind = LambdaScope::Kind::ReactiveRead,
      .captured_bindings = {},
      .captures = {},
  });
  BeginScope();
  auto actual = CheckExpressionCore(expression, nullptr, read);
  EndScope();
  auto scope = std::move(lambda_scopes_.back());
  lambda_scopes_.pop_back();
  refinements_.Discard(checkpoint);
  if (IsForwardedReader(actual, expected)) {
    if (scope.await_location) {
      RecordDeferredAwait(*scope.await_location);
    }
    InvalidateAssignments(expression);
    return actual;
  }
  if (!IsValid(actual)) {
    return InvalidType();
  }
  const auto result = read.payload == nullptr ? actual : *read.payload;
  if (result.kind == Type::Kind::Void || !CanAssign(result, actual)) {
    AddDiagnostic(expression.location, "cannot create a Reactive.read from '" +
                                           TypeNameFor(actual) + "' with value type '" +
                                           TypeNameFor(result) + "'");
    return InvalidType();
  }
  if (scope.await_location) {
    AddDiagnostic(*scope.await_location, "await is not allowed in a Reactive.read expression");
    return InvalidType();
  }
  RecordConversion(expression, result, actual);
  const auto type = expected == nullptr ? ReactiveReadType(result) : NonNullable(*expected);
  RegisterReactiveRead(expression, type, std::move(scope.captures));
  return type;
}

void TypeChecker::RegisterReactiveRead(const Expression& expression,
                                       const Type& type,
                                       std::vector<Capture> captures) {
  const auto& actual = facts_.expression_types.at(&expression);
  const auto& payload = ReactiveReadPayload(type);
  if (actual.kind != Type::Kind::Never && expression.kind == Expression::Kind::Call &&
      expression.arguments.empty() && expression.callee->kind == Expression::Kind::Lambda &&
      !expression.callee->function->is_async && IsSameType(actual, payload)) {
    // 立即调用的无参块本身就是 getter，不需要在读取时再分配并调用一层闭包。
    const auto index = facts_.lambda_indices.at(expression.callee.get());
    facts_.closures.at(index).type = type;
    facts_.reactive_reads.emplace(&expression, index);
  } else {
    RegisterReactiveGetter(expression, type, actual.kind, payload, std::move(captures));
  }
  expression_flows_.insert_or_assign(
      &expression, ExpressionFlow{.can_complete = true, .condition = ConditionTruth::Unknown});
  facts_.non_completing_expressions.erase(&expression);
  facts_.mutable_struct_places.erase(&expression);
}

void TypeChecker::RegisterReactiveGetter(const Expression& expression,
                                         const Type& type,
                                         Type::Kind actual_kind,
                                         const Type& payload,
                                         std::vector<Capture> captures) {
  auto constant =
      actual_kind != Type::Kind::Dynamic && !facts_.checked_conversions.contains(&expression)
          ? EvaluateConstant(expression)
          : std::nullopt;
  if (constant) {
    captures.clear();
  }
  for (const auto& capture : captures) {
    if (capture.kind == BindingKind::Mutable) {
      TrackMutableCapture(capture.binding, capture.type, capture.reactivity);
    }
  }
  facts_.reactive_reads.emplace(&expression, facts_.closures.size());
  FunctionInfo getter;
  getter.return_type = payload;
  facts_.closures.push_back({
      .body = &expression,
      .signature = std::move(getter),
      .captures = std::move(captures),
      .type = type,
      .reader_constant = std::move(constant),
  });
}

void TypeChecker::TrackMutableCapture(std::uint32_t binding,
                                      const Type& type,
                                      Reactivity reactivity) {
  const bool assigned = assigned_bindings_.contains(binding);
  // 从未重新赋值的普通函数引用可以按值捕获。响应式槽和值类型 receiver 仍须共享存储。
  if (assigned || type.kind != Type::Kind::Function || reactivity != Reactivity::None) {
    captured_mutables_.insert(binding);
  }
  if (assigned && reactivity == Reactivity::None) {
    unstable_captures_.insert(binding);
  }
}

TypeChecker::Type TypeChecker::FunctionValueType(const FunctionInfo& signature,
                                                 const Type* expected) {
  CompleteParameterInference(signature);
  const auto narrowed = ResolvePredicate(signature, ConditionTruth::AlwaysTrue);
  const auto false_narrowed = ResolvePredicate(signature, ConditionTruth::AlwaysFalse);
  if (expected == nullptr || expected->kind != Type::Kind::Function) {
    return FunctionType(signature.parameters, signature.return_type, narrowed, false_narrowed);
  }
  return FunctionValueType(signature, function_types_.at(NonNullable(*expected).name), narrowed,
                           false_narrowed);
}

TypeChecker::Type TypeChecker::FunctionValueType(
    const FunctionInfo& signature,
    const FunctionInfo& context,
    const std::optional<Type>& narrowed_parameter,
    const std::optional<Type>& false_narrowed_parameter) {
  const auto count = context.parameters.size();
  if (count > signature.parameters.size() ||
      (IsValid(context.return_type) && signature.return_type.kind != Type::Kind::Never &&
       !IsSameType(context.return_type, signature.return_type))) {
    return FunctionType(signature.parameters, signature.return_type, narrowed_parameter,
                        false_narrowed_parameter);
  }
  for (std::size_t index = 0; index < signature.parameters.size(); ++index) {
    const auto& parameter = signature.parameters[index];
    if (index < count ? !IsSameType(parameter.type, context.parameters[index].type)
                      : !signature.optional_parameters.contains(parameter.name)) {
      return FunctionType(signature.parameters, signature.return_type, narrowed_parameter,
                          false_narrowed_parameter);
    }
  }
  return FunctionType(context.parameters, signature.return_type, narrowed_parameter,
                      false_narrowed_parameter);
}

void TypeChecker::CaptureLocal(const Expression& expression, const LocalBinding& binding) {
  facts_.bindings.insert_or_assign(&expression, binding.id);
  parameter_usage_.Read(expression, binding.id);
  for (auto& context : lambda_scopes_) {
    if (binding.scope >= context.scope) {
      continue;
    }
    if (context.captured_bindings.insert(binding.id).second) {
      context.captures.push_back({
          .name = expression.text,
          .type = binding.type,
          .binding = binding.id,
          .kind = binding.kind,
          .reactivity = binding.reactivity,
      });
    }
  }
}

TypeChecker::Type TypeChecker::CheckLambda(const Expression& expression, const Type* expected) {
  if (expected == nullptr || expected->kind != Type::Kind::Function) {
    return CheckLambdaWithSignature(expression, nullptr);
  }
  // 函数体检查可以登记新类型，跨检查持有独立的签名上下文。
  const auto context = function_types_.at(NonNullableTypeName(*expected));
  return CheckLambdaWithSignature(expression, &context);
}

TypeChecker::Type TypeChecker::CheckLambdaWithSignature(const Expression& expression,
                                                        const FunctionInfo* context) {
  auto& closure = CheckLambdaBody(expression, context);
  auto& signature = closure.signature;
  if (expression.IsOmittedParameterLambda() && context != nullptr) {
    signature.parameters = context->parameters;
    signature.parameter_indices = context->parameter_indices;
  }
  closure.type = context != nullptr
                     ? FunctionValueType(signature, *context, signature.narrowed_parameter,
                                         signature.false_narrowed_parameter)
                     : FunctionType(signature);
  return closure.type;
}

ClosureDescriptor& TypeChecker::CheckLambdaBody(const Expression& expression,
                                                const FunctionInfo* context) {
  if (const auto found = facts_.lambda_indices.find(&expression);
      found != facts_.lambda_indices.end()) {
    return facts_.closures.at(found->second);
  }
  const auto& function = *expression.function;
  const bool previous_async = in_async_function_;
  in_async_function_ = function.is_async;
  if (context != nullptr && !AcceptsLambdaArity(function, context->parameters.size())) {
    AddDiagnostic(function.location,
                  "lambda parameter count does not match its function type context");
  }
  auto signature = ResolveSignature(function, context);
  if (function.is_async && IsValid(signature.return_type) &&
      signature.return_type.kind != Type::Kind::Future) {
    AddDiagnostic(function.location, "async lambda return type must be Future<T>");
  }
  const auto index = facts_.closures.size();
  facts_.lambda_indices.emplace(&expression, index);
  facts_.closures.push_back(
      {.body = &function, .signature = signature, .captures = {}, .type = {}});
  lambda_scopes_.push_back({.scope = scopes_.size(), .captured_bindings = {}, .captures = {}});
  const auto checkpoint = BeginClosureRefinements();
  const auto previous_predicate = std::exchange(predicate_scope_, std::nullopt);
  const auto previous_loop = std::exchange(loop_depth_, 0);
  const auto previous_switch = std::exchange(switch_depth_, 0);
  InferDefaultParameters(function, signature);
  facts_.closures.at(index).signature = signature;
  BeginScope();
  DeclareFunctionParameters(function, signature, BindingKind::Mutable);
  checking_function_bodies_.insert(function.body.get());
  BeginPredicate(function, signature);
  const auto flow = CheckSequence(*function.body, signature.return_type);
  facts_.control_flow.insert_or_assign(function.body.get(), flow);
  if (!IsValid(signature.return_type)) {
    const auto inferred = lambda_scopes_.back().inferred_return.value_or(
        flow.can_fall_through ? Type{.kind = Type::Kind::Void, .name = kVoidTypeName}
                              : Type{.kind = Type::Kind::Never, .name = kNeverTypeName});
    signature.return_type = function.is_async ? MakeFutureType(expression, inferred) : inferred;
  }
  if (!CanFallThrough(function, signature.return_type) && flow.can_fall_through) {
    AddDiagnostic(function.location, "non-void lambda may fall through without returning");
  }
  auto predicate = FinishPredicate();
  signature.narrowed_parameter = predicate.matched;
  signature.false_narrowed_parameter = predicate.unmatched;
  if (signature.return_type.kind != Type::Kind::Bool || signature.return_type.nullable) {
    signature.narrowed_parameter.reset();
    signature.false_narrowed_parameter.reset();
  }
  function_predicates_.insert_or_assign(function.body.get(), std::move(predicate));
  checking_function_bodies_.erase(function.body.get());
  EndScope();
  loop_depth_ = previous_loop;
  switch_depth_ = previous_switch;
  refinements_.Discard(checkpoint);
  predicate_scope_ = previous_predicate;
  auto captures = std::move(lambda_scopes_.back().captures);
  lambda_scopes_.pop_back();
  in_async_function_ = previous_async;
  auto& closure = facts_.closures.at(index);
  closure.signature = std::move(signature);
  closure.captures = std::move(captures);
  return closure;
}

void TypeChecker::InferLambdaReturn(const Statement& statement) {
  const auto returned = statement.expression
                            ? CheckExpression(*statement.expression, nullptr)
                            : Type{.kind = Type::Kind::Void, .name = kVoidTypeName};
  const auto value = in_async_function_ ? AwaitedType(returned) : returned;
  if (!IsValid(value)) {
    return;
  }
  if (statement.expression && value.kind == Type::Kind::Bool && !value.nullable) {
    RecordPredicateReturn(*statement.expression);
  }
  auto& inferred = lambda_scopes_.back().inferred_return;
  if (!inferred) {
    inferred = value;
  } else if (const auto common =
                 TypeInference::CommonType(DescribeType(*inferred), DescribeType(value))) {
    inferred = ResolveType(*common, VoidTypePolicy::Allowed);
  } else {
    AddDiagnostic(statement.location,
                  "lambda return types do not match; add an explicit return type");
  }
}

}  // namespace vela::frontend
