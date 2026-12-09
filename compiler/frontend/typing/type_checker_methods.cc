#include <absl/container/flat_hash_map.h>
#include <absl/container/node_hash_map.h>
#include "base/builtin.h"
#include "base/type_kind.h"
#include "compiler/frontend/syntax/names.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "base/declaration.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/capture_analysis.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/generics/specialization.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {
namespace {

bool IsJsonDecode(const Function& declaration) {
  return declaration.intrinsic == Builtin::JsonTypedParse ||
         declaration.intrinsic == Builtin::JsonSafeParse;
}

}  // namespace

std::optional<TypeChecker::Type> TypeChecker::CheckStaticMethod(const ClassInfo& owner,
                                                                const Expression& member,
                                                                const Expression* call,
                                                                const Type* expected) {
  if (const auto overloads = StaticOverloads(owner.type.name, member.text); !overloads.empty()) {
    return CheckStaticOverload(owner, overloads, member, call, expected);
  }
  return CheckDeclaredMethod(owner.method_templates, owner.methods, member, call, expected,
                             MethodAccess::Static);
}

std::optional<TypeChecker::Type> TypeChecker::CheckDeclaredMethod(
    const absl::flat_hash_map<std::string, MethodTemplate>& templates,
    const absl::node_hash_map<std::string, FunctionInfo>& methods,
    const Expression& member,
    const Expression* call,
    const Type* expected,
    MethodAccess access) {
  if (const auto applied = CheckMethodApplication(templates, member, call, expected, access)) {
    return applied;
  }
  const auto found = methods.find(member.text);
  if (found == methods.end()) {
    return std::nullopt;
  }
  const auto& method = found->second;
  if ((access == MethodAccess::Static && method.storage != MemberStorage::Static) ||
      (access == MethodAccess::Super && method.is_getter && call != nullptr)) {
    return std::nullopt;
  }
  CheckAccess(method.visibility, method.member_owner, member.location);
  if (CheckMethodStorage(method.storage, access, member.location) == CheckStatus::Failed) {
    return InvalidType();
  }
  if (method.is_getter && access == MethodAccess::Instance) {
    auto type = method.return_type;
    InvalidateCapturedRefinements();
    if (call != nullptr) {
      RecordExpressionType(member, type);
      return CheckIndirectCall(*call, type);
    }
    return type;
  }
  RecordMethodReference(member, call, access,
                        {.owner = method.member_owner, .member = member.text});
  if (call != nullptr) {
    return CheckFunctionCall(method, *call);
  }
  return method.is_getter ? method.return_type : FunctionValueType(method, expected);
}

TypeChecker::CheckStatus TypeChecker::CheckMethodStorage(MemberStorage storage,
                                                         MethodAccess access,
                                                         SourceLocation location) {
  if ((storage == MemberStorage::Static) == (access == MethodAccess::Static)) {
    return CheckStatus::Succeeded;
  }
  AddDiagnostic(location, "static method must be accessed through its class");
  return CheckStatus::Failed;
}

void TypeChecker::RecordMethodReference(const Expression& member,
                                        const Expression* call,
                                        MethodAccess access,
                                        MemberReference target) {
  const auto* node = call == nullptr ? &member : call;
  switch (access) {
    case MethodAccess::Static:
      facts_.static_members.insert_or_assign(node, std::move(target));
      return;
    case MethodAccess::Interface:
      facts_.interface_members.insert_or_assign(node, std::move(target));
      return;
    case MethodAccess::Instance:
      facts_.instance_members.insert_or_assign(node, std::move(target));
      return;
    case MethodAccess::Super:
      facts_.super_members.insert_or_assign(&member, std::move(target));
      return;
  }
}

std::optional<TypeChecker::Type> TypeChecker::CheckMethodApplication(
    const absl::flat_hash_map<std::string, MethodTemplate>& methods,
    const Expression& member,
    const Expression* call,
    const Type* expected,
    MethodAccess access) {
  if (const auto method = methods.find(member.text); method != methods.end()) {
    if (method->second.declaration->requires_explicit_type_arguments &&
        member.type_arguments.empty()) {
      AddDiagnostic(member.location, method->second.owner + '.' + member.text +
                                         " requires an explicit type argument");
      return InvalidType();
    }
    return CheckGenericMethod(method->second, member, call, expected, access);
  }
  if (!member.type_arguments.empty()) {
    AddDiagnostic(member.location, "type arguments require a generic method");
    return InvalidType();
  }
  return std::nullopt;
}

TypeChecker::InferenceMember TypeChecker::InferenceMethod(const Expression& member) {
  const auto find_template = [&member](const auto& methods) {
    const auto method = methods.find(member.text);
    return method == methods.end() ? nullptr : method->second.declaration;
  };
  if (const auto* owner = StaticOwner(member)) {
    if (const auto overloads = StaticOverloads(owner->type.name, member.text); !overloads.empty()) {
      return {.declaration = nullptr, .overloads = overloads};
    }
    return {.declaration = find_template(owner->method_templates), .overloads = {}};
  }
  const auto& object = *member.object;
  if (object.kind == Expression::Kind::Name && object.text == kSuperName && owner_ != nullptr &&
      owner_->base_class) {
    const auto& base = classes_.at(*owner_->base_class);
    return {.declaration = find_template(base.method_templates), .overloads = {}};
  }
  const auto receiver = NonNullable(InferenceReceiver(object));
  if (IsNominalType(receiver.kind)) {
    const auto& methods = receiver.kind == Type::Kind::Class
                              ? classes_.at(receiver.name).method_templates
                              : interfaces_.at(receiver.name).method_templates;
    return {.declaration = find_template(methods), .overloads = {}};
  }
  return {.declaration = nullptr, .overloads = {}};
}

TypeChecker::Type TypeChecker::InferenceReceiver(const Expression& expression) {
  Type receiver;
  if (const auto* found = facts_.FindValueType(expression)) {
    receiver = *found;
  } else if (expression.kind == Expression::Kind::Name) {
    if (const auto* binding = LookupLocal(expression.text)) {
      const auto* refined = refinements_.Find(binding->id);
      receiver = refined == nullptr ? binding->type : *refined;
    }
  }
  const auto capability = ParameterCapability(receiver);
  if (!capability) {
    return InvalidType();
  }
  receiver = *capability;
  if (receiver.kind == Type::Kind::ReactiveRead && !receiver.nullable &&
      !facts_.reactive_loads.contains(&expression)) {
    return ReactiveReadPayload(receiver);
  }
  return receiver;
}

void TypeChecker::PrepareInferenceReceiver(const Expression& expression) {
  if (prepared_expressions_.contains(&expression)) {
    return;
  }
  if (expression.kind == Expression::Kind::NullSafeChain) {
    const auto& receiver = *expression.left;
    if (CanCheckExpression(receiver, nullptr)) {
      const auto prepared = prepared_expressions_.find(&receiver);
      const auto type = prepared == prepared_expressions_.end()
                            ? PrepareInferenceExpression(receiver)
                            : prepared->second.type;
      const auto branch = BeginGuardedAccess(receiver, ParameterCapability(type, receiver.location),
                                             expression.GuardedAccess());
      PrepareInferenceReceiver(*expression.right);
      refinements_.Discard(branch);
    }
    return;
  }
  if (expression.kind == Expression::Kind::Match) {
    EnsurePreparedMatch(expression);
    return;
  }
  if (expression.kind == Expression::Kind::Binary &&
      expression.operation == TokenKind::QuestionQuestion) {
    PrepareInferenceReceiver(*expression.left);
    InvalidateAssignments(*expression.left);
    PrepareInferenceReceiver(*expression.right);
    return;
  }
  if (expression.kind == Expression::Kind::ArrayLiteral) {
    for (const auto& element : expression.elements) {
      PrepareInferenceReceiver(*element);
      InvalidateAssignments(*element);
    }
    return;
  }
  if (expression.kind == Expression::Kind::MapLiteral) {
    for (const auto& entry : expression.entries) {
      if (entry.key) {
        PrepareInferenceReceiver(*entry.key);
        InvalidateAssignments(*entry.key);
      }
      if (entry.value) {
        PrepareInferenceReceiver(*entry.value);
        InvalidateAssignments(*entry.value);
      }
    }
    return;
  }
  if (expression.kind == Expression::Kind::Conditional) {
    PrepareInferenceExpression(*expression.operand);
    auto true_facts = CaptureRefinedBranch(*expression.operand, ConditionTruth::AlwaysTrue,
                                           [&] { PrepareInferenceReceiver(*expression.left); });
    const auto false_facts =
        CaptureRefinedBranch(*expression.operand, ConditionTruth::AlwaysFalse,
                             [&] { PrepareInferenceReceiver(*expression.right); });
    refinements_.MergeAlternatives(true_facts, false_facts, {.first = true, .second = true});
    return;
  }
  PrepareInferenceMemberReceiver(expression);
}

void TypeChecker::PrepareInferenceMemberReceiver(const Expression& expression) {
  const auto& member = expression.kind == Expression::Kind::Call ? *expression.callee : expression;
  const auto* receiver = member.object.get();
  // 枚举类型名由枚举成员解析处理，预检查只处理值接收者。
  if (member.kind != Expression::Kind::Member || StaticOwner(member) != nullptr ||
      ResolveUnqualifiedEnumMember(member) ||
      (receiver->kind == Expression::Kind::Name && receiver->text == kSuperName) ||
      prepared_expressions_.contains(receiver) || !CanCheckExpression(*receiver, nullptr)) {
    return;
  }
  if (receiver->kind == Expression::Kind::Name && LookupLocal(receiver->text) == nullptr &&
      (receiver->text == kFutureTypeName || receiver->text == kTimerTypeName)) {
    return;
  }
  PrepareInferenceExpression(*receiver);
}

TypeChecker::Type TypeChecker::PrepareInferenceExpression(const Expression& expression,
                                                          InferenceInput input) {
  const auto branch = refinements_.BeginBranch();
  const auto type = input == InferenceInput::Reader ? CheckReactiveRead(expression, {})
                                                    : CheckValueExpression(expression);
  auto changes = refinements_.Capture(branch);
  refinements_.Apply(changes);
  // 保留接收者检查及流效果；上下文就绪后只继续方法具体化，不重新检查源码接收者。
  if (input == InferenceInput::Value ||
      (IsValid(type) && !facts_.reactive_reads.contains(&expression))) {
    prepared_expressions_.insert_or_assign(
        &expression, PreparedExpression{.type = type, .refinements = std::move(changes)});
  }
  return type;
}

std::optional<std::size_t> TypeChecker::CallbackParameterCount(const Expression& expression) {
  if (expression.kind == Expression::Kind::NullSafeChain) {
    return CallbackParameterCount(*expression.right);
  }
  if (expression.kind == Expression::Kind::Lambda) {
    if (expression.IsOmittedParameterLambda()) {
      return std::nullopt;
    }
    return expression.function->parameters.size();
  }
  if (expression.kind == Expression::Kind::Member) {
    const auto source = InferenceMethod(expression);
    if (!source.overloads.empty()) {
      return OverloadArity(source.overloads, expression.type_arguments.size());
    }
    return source.declaration == nullptr ? std::nullopt
                                         : std::optional(source.declaration->parameters.size());
  }
  if (const auto* signature = GenericSignature(expression)) {
    return signature->parameters.size();
  }
  if (expression.kind == Expression::Kind::Conditional ||
      (expression.kind == Expression::Kind::Binary &&
       expression.operation == TokenKind::QuestionQuestion)) {
    const auto left = CallbackParameterCount(*expression.left);
    const auto right = CallbackParameterCount(*expression.right);
    if (!left) {
      return right;
    }
    return !right || left == right ? left : std::nullopt;
  }
  if (expression.kind != Expression::Kind::Match) {
    return std::nullopt;
  }
  std::optional<std::size_t> count;
  for (const auto& arm : expression.arms) {
    const auto current = CallbackParameterCount(*arm.value);
    if (current && count && current != count) {
      return std::nullopt;
    }
    if (current) {
      count = current;
    }
  }
  return count;
}

const TypeChecker::InferenceSignature& TypeChecker::FunctionInferenceSignature(
    const Function& function) {
  const auto found = function_inference_signatures_.find(&function);
  if (found != function_inference_signatures_.end()) {
    return found->second;
  }
  InferenceSignature source;
  source.type_parameters = function.type_parameters;
  std::optional<FunctionInfo> resolved;
  if (!function.name.empty() && function.HasInferredDefaults()) {
    resolved = ResolveSignatureWithDefaults(function);
  }
  for (const auto& parameter : function.parameters) {
    auto type = parameter.type;
    if (parameter.HasInferredDefault()) {
      if (resolved) {
        type = DescribeType(
            resolved->parameters.at(resolved->parameter_indices.at(parameter.name)).type);
      } else if (const auto inferred = inferred_parameters_.find(&parameter);
                 inferred != inferred_parameters_.end()) {
        type = DescribeType(inferred->second);
      }
    }
    const auto default_kind = function.DefaultFor(parameter);
    source.parameters.push_back({
        .type = std::move(type),
        .name = parameter.name,
        .location = parameter.location,
        .has_default = default_kind == Function::ParameterDefault::Expression,
    });
    if (default_kind != Function::ParameterDefault::Required) {
      source.optional_parameters.insert(parameter.name);
    }
  }
  source.return_type = function.return_type;
  source.optional_parameters.insert(function.optional_parameters.begin(),
                                    function.optional_parameters.end());
  NormalizeInferenceSignature(source);
  return function_inference_signatures_.emplace(&function, std::move(source)).first->second;
}

void TypeChecker::NormalizeInferenceSignature(InferenceSignature& source) {
  const auto normalize = [this](TypeName type) {
    return specializer_->DescribeType(specializer_->ExpandAlias(std::move(type)));
  };
  source.return_type = normalize(std::move(source.return_type));
  for (auto& parameter : source.parameters) {
    parameter.type = normalize(std::move(parameter.type));
  }
}

std::expected<MemberReference, Diagnostic> TypeChecker::MaterializeMethod(
    const MethodTemplate& method,
    std::span<const TypeName> arguments,
    SourceLocation location) {
  const auto& type = types_.at(method.owner);
  const auto created = specializer_->SpecializeMethod({
      .owner = method.owner,
      .kind =
          type.kind == Type::Kind::Interface ? DeclarationKind::Interface : DeclarationKind::Class,
      .declaration = method.declaration,
      .arguments = std::vector<TypeName>(arguments.begin(), arguments.end()),
      .location = location,
  });
  if (!created) {
    return std::unexpected(created.error());
  }
  RegisterSpecializations();
  const auto& name = specializer_->method(*created).name;
  if (IsJsonDecode(*method.declaration)) {
    json_decode_requests_.try_emplace(
        method.owner + '.' + name,
        JSONDecodeRequest{
            .type = ResolveType(arguments.front(), VoidTypePolicy::Allowed),
            .location = location,
        });
  }
  return MemberReference{.owner = method.owner, .member = name};
}

TypeChecker::Type TypeChecker::CheckGenericMethod(const MethodTemplate& method,
                                                  const Expression& member,
                                                  const Expression* call,
                                                  const Type* expected,
                                                  MethodAccess access) {
  const auto& declaration = *method.declaration;
  CheckAccess(declaration.visibility, method.owner, member.location);
  if (CheckMethodStorage(declaration.storage, access, member.location) == CheckStatus::Failed) {
    return InvalidType();
  }
  ValidateTypeParameters(declaration.type_parameters);
  const auto& source = FunctionInferenceSignature(declaration);
  FunctionInfo signature;
  std::vector<TypeName> arguments;
  std::vector<std::optional<Type>> checked;
  if (call != nullptr) {
    const auto callbacks = declaration.overload_name ? InferenceCallbacks::AdaptDeclaredArity
                                                     : InferenceCallbacks::Exact;
    auto inferred = InferInvocation(source, *call, expected, member.type_arguments, callbacks);
    if (!inferred) {
      return InvalidType();
    }
    arguments = std::move(inferred->type_arguments);
    signature = std::move(inferred->signature);
    checked = std::move(inferred->arguments);
  } else {
    auto inferred = InferFunctionValue(source, member, expected);
    if (!inferred) {
      return InvalidType();
    }
    arguments = std::move(*inferred);
    signature = ResolveAppliedSignature(source, arguments, member);
  }
  signature.member_owner = method.owner;
  signature.storage = declaration.storage;
  signature.visibility = declaration.visibility;
  if (IsJsonDecode(declaration) && checking_definitions_ && !HasTypeParameters(arguments.front())) {
    const auto target = ResolveType(arguments.front(), VoidTypePolicy::Allowed);
    json_decode_requests_.try_emplace(
        "$definition.json." + std::string(target.name),
        JSONDecodeRequest{.type = target, .location = member.location});
  }
  const auto owner_type = types_.at(method.owner);
  const bool abstract = checking_definitions_ || owner_type.is_abstract ||
                        std::ranges::any_of(arguments, HasTypeParameters);
  if (!abstract) {
    const auto target = MaterializeMethod(method, arguments, member.location);
    if (!target) {
      AddDiagnostic(target.error().location, target.error().message);
      return InvalidType();
    }
    RecordMethodReference(member, call, access, *target);
  } else if (declaration.overload_name) {
    RecordMethodReference(member, call, access,
                          {.owner = method.owner, .member = declaration.name});
  }
  const auto function_type = FunctionValueType(signature, call == nullptr ? expected : nullptr);
  RecordExpressionType(member, function_type);
  return call != nullptr ? CheckFunctionCall(signature, *call, checked) : function_type;
}

void TypeChecker::RegisterMethodApplications() {
  while (registered_methods_ < specializer_->method_count()) {
    const auto index = registered_methods_++;
    const auto& method = specializer_->method(index);
    const auto owner = std::string(specializer_->method_owner(index));
    const auto class_owner = classes_.find(owner);
    auto signature = ResolveSignatureWithDefaults(
        method, class_owner == classes_.end() ? nullptr : &class_owner->second);
    signature.member_owner = owner;
    if (specializer_->method_owner_kind(index) == DeclarationKind::Interface) {
      auto& interface = interfaces_.at(owner);
      interface.methods.try_emplace(method.name, std::move(signature));
    } else {
      classes_.at(owner).methods.try_emplace(method.name, std::move(signature));
      CollectCapturedDeclarations(method, captured_declarations_);
    }
    if (!method.IsVirtualMethod()) {
      continue;
    }
    method_applications_[owner].emplace(method.name, &method);
    const auto implementers = dispatch_implementers_.find(owner);
    if (implementers != dispatch_implementers_.end()) {
      for (const auto& implementation : implementers->second) {
        QueueMethodBinding(classes_.at(implementation), owner, method);
      }
    }
  }
}

void TypeChecker::RegisterDispatchImplementer(ClassInfo& owner, const std::string& contract) {
  if (registered_implementers_.emplace(contract, owner.type.name).second) {
    dispatch_implementers_[contract].emplace_back(owner.type.name);
  }
  for (const auto& [name, method] : method_applications_[contract]) {
    static_cast<void>(name);
    QueueMethodBinding(owner, contract, *method);
  }
}

void TypeChecker::QueueMethodBinding(const ClassInfo& owner,
                                     const std::string& contract,
                                     const Function& method) {
  const auto& application = method.application;
  if (!application) {
    std::unreachable();
  }
  const auto contract_name = types_.at(contract).name;
  if (!queued_method_bindings_.emplace(owner.type.name, contract_name, method.name).second) {
    return;
  }
  method_bindings_.push_back({
      .owner = owner.type.name,
      .contract = contract_name,
      .method = method.name,
      .application = &*application,
      .location = method.location,
  });
}

void TypeChecker::DrainMethodBindings() {
  while (!method_bindings_.empty()) {
    auto binding = method_bindings_.back();
    method_bindings_.pop_back();
    auto& owner = classes_.at(binding.owner);
    const auto& application = *binding.application;
    const auto implementation = owner.method_templates.at(application.name);
    const auto target = MaterializeMethod(implementation, application.arguments, binding.location);
    if (!target) {
      AddDiagnostic(target.error().location, target.error().message);
      continue;
    }
    owner.virtual_targets.insert_or_assign(
        {std::string(binding.contract), std::string(binding.method), DeclarationKind::Method},
        *target);
  }
}

std::optional<std::vector<TypeChecker::Type>> TypeChecker::ApplyMethod(
    const MethodTemplate& method,
    std::span<const TypeName> arguments,
    SourceLocation location) {
  const auto& declaration = *method.declaration;
  if (declaration.type_parameters.empty()) {
    return std::vector<Type>{};
  }
  BoundCheck check{
      .owner = method.owner + '.' + declaration.name,
      .parameters = declaration.type_parameters,
      .arguments = ResolveTypeArguments(arguments),
      .location = location,
  };
  if (!CheckTypeArguments(check)) {
    return std::nullopt;
  }
  const auto target = MaterializeMethod(method, arguments, location);
  if (!target) {
    AddDiagnostic(target.error().location, target.error().message);
    return std::nullopt;
  }
  return std::move(check.arguments);
}

void TypeChecker::RestoreMethodSpecializations(std::span<const GenericSpecialization> retained) {
  for (const auto& request : retained) {
    if (!request.method) {
      continue;
    }
    const auto& application = *request.method;
    const auto type = ResolveType(
        {
            .name = request.name,
            .location = {},
            .kind = request.arguments.empty() ? TypeName::Kind::Named : TypeName::Kind::Generic,
            .arguments = request.arguments,
            .parameter = {},
        },
        VoidTypePolicy::Forbidden);
    if (!IsValid(type)) {
      continue;
    }
    const auto& name = application.name;
    const auto* templates = type.kind == Type::Kind::Class
                                ? &classes_.at(type.name).method_templates
                                : &interfaces_.at(type.name).method_templates;
    const auto method = templates->find(name);
    if (method == templates->end()) {
      continue;
    }
    const auto& arguments = application.arguments;
    if (arguments.size() != method->second.declaration->type_parameters.size()) {
      AddDiagnostic({},
                    "retained generic method argument count does not match type parameter count");
      continue;
    }
    static_cast<void>(ApplyMethod(method->second, arguments, {}));
  }
}

}  // namespace vela::frontend
