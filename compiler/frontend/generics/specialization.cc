#include "compiler/frontend/generics/specialization.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "base/declaration.h"
#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/builtins/standard_environment.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/ast_clone.h"
#include "compiler/frontend/typing/type_limits.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {
namespace {

bool IsBuiltinGenericName(std::string_view name) {
  return name == kSetTypeName || name == kMapTypeName || name == kFutureTypeName ||
         name == kCompleterTypeName;
}

bool IsBuiltinGenericExpression(const Expression& expression, const Expression* object) {
  if (IsBuiltinGenericName(expression.text)) {
    return true;
  }
  return expression.kind == Expression::Kind::Member && object != nullptr &&
         object->kind == Expression::Kind::Name && object->text == kFutureTypeName;
}

bool IsTypeWithinLimit(const TypeName& type, std::size_t depth = 1) {
  if (depth > kMaxTypeNesting) {
    return false;
  }
  return std::ranges::all_of(type.arguments, [&](const TypeName& child) -> bool {
    return IsTypeWithinLimit(child, depth + 1);
  });
}

std::vector<Function> ExtractMethodTemplates(std::vector<Function>& methods) {
  std::vector<Function> concrete;
  std::vector<Function> templates;
  for (auto& method : methods) {
    (method.type_parameters.empty() ? concrete : templates).push_back(std::move(method));
  }
  methods = std::move(concrete);
  return templates;
}

}  // namespace

std::string SpecializationName(std::string_view base, std::span<const TypeName> arguments) {
  std::string result(base);
  result += '<';
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    if (index != 0) {
      result += ", ";
    }
    result += CanonicalTypeText(arguments[index]);
  }
  return result + '>';
}

void Specializer::Error(SourceLocation location, std::string message) {
  diagnostics_.push_back({
      .location = location,
      .message = std::move(message),
      .source_path = location.source_id < program_.sources.size()
                         ? program_.sources.at(location.source_id).path
                         : std::string(),
  });
}

void Specializer::ReportNestingLimit(SourceLocation location) {
  Error(location, "type nesting exceeds the limit of " + std::to_string(kMaxTypeNesting) +
                      "; check expanding generic recursion");
}

std::string Specializer::ExpansionLimitMessage() {
  return "generic expansion depth exceeds the limit of " +
         std::to_string(kMaxGenericExpansionDepth) + "; check expanding recursion";
}

TypeSubstitutions Specializer::Bind(std::span<const TypeParameter> parameters,
                                    std::span<const TypeName> arguments,
                                    SourceLocation location) {
  TypeSubstitutions result;
  if (parameters.size() != arguments.size()) {
    Error(location, "generic argument count does not match type parameter count");
    return result;
  }
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    result.emplace(parameters[index].identity, arguments[index]);
  }
  return result;
}

void Specializer::RenameMethodParameters(std::span<const Function> methods,
                                         const std::string& owner,
                                         TypeSubstitutions& substitutions) {
  for (const auto& method : methods) {
    const auto method_owner = owner + '.' + method.name;
    for (std::size_t index = 0; index < method.type_parameters.size(); ++index) {
      const auto& parameter = method.type_parameters.at(index);
      auto renamed = ParameterTypeName(parameter, parameter.location);
      renamed.parameter = {
          .owner = method_owner,
          .index = static_cast<std::uint32_t>(index),
      };
      substitutions.emplace(parameter.identity, std::move(renamed));
    }
  }
}

void Specializer::AssignMethodParameters(std::vector<Function>& methods, const std::string& owner) {
  for (auto& method : methods) {
    const auto method_owner = owner + '.' + method.name;
    for (std::size_t index = 0; index < method.type_parameters.size(); ++index) {
      method.type_parameters.at(index).identity = {
          .owner = method_owner,
          .index = static_cast<std::uint32_t>(index),
      };
    }
  }
}

Specializer::Pending<Function> Specializer::MakeFunctionApplication(
    const Function& source,
    const std::string& key,
    const std::vector<TypeName>& arguments,
    SourceLocation location) {
  Function declaration;
  declaration.name = key;
  declaration.application = Function::Application{.name = source.name, .arguments = arguments};
  return {
      .declaration = std::move(declaration),
      .substitutions = Bind(source.type_parameters, arguments, location),
      .source = &source,
      .expansion_depth = expansion_depth_ + 1,
      .abstract = nullptr,
  };
}

template <typename T>
void Specializer::QueueNominal(const T& source,
                               const std::string& key,
                               std::span<const TypeName> arguments,
                               SourceLocation location,
                               T* application,
                               std::deque<Pending<T>>& pending,
                               Work::Kind kind) {
  T declaration;
  declaration.name = key;
  auto substitutions = Bind(source.type_parameters, arguments, location);
  RenameMethodParameters(source.method_templates, key, substitutions);
  if (application != nullptr) {
    application->name = key;
  }
  pending.push_back({
      .declaration = std::move(declaration),
      .substitutions = std::move(substitutions),
      .source = &source,
      .expansion_depth = expansion_depth_ + 1,
      .abstract = application,
  });
  work_.push_back({.kind = kind, .index = pending.size() - 1});
}

std::string Specializer::Instantiate(const std::string& name,
                                     const std::vector<TypeName>& arguments,
                                     SourceLocation location,
                                     ApplicationKind application_kind) {
  const auto key = SpecializationName(name, arguments);
  const auto [state, inserted] = application_states_.try_emplace(key, ApplicationState::Recorded);
  if (state->second == ApplicationState::Instantiated) {
    return key;
  }
  if (inserted) {
    applications_.push_back({.name = name, .arguments = arguments, .location = location});
  }
  // 限制单条依赖链的展开深度，不限制项目中彼此独立的具体特化数量。
  if (expansion_depth_ >= kMaxGenericExpansionDepth) {
    Error(location, ExpansionLimitMessage());
    return key;
  }
  const auto function = function_templates_.find(name);
  // 泛型函数的抽象应用只需要替换后的签名，由类型检查器直接求解，不产生声明。
  if (application_kind == ApplicationKind::Abstract && function != function_templates_.end()) {
    return key;
  }
  state->second = ApplicationState::Instantiated;
  expansion_depths_.emplace(key, expansion_depth_ + 1);
  generic_types_.emplace(key, TypeName{
                                  .name = name,
                                  .location = location,
                                  .kind = TypeName::Kind::Generic,
                                  .arguments = arguments,
                                  .parameter = {},
                              });
  if (application_kind == ApplicationKind::Concrete) {
    if (const auto origin = program_.origins.find(name); origin != program_.origins.end()) {
      auto concrete_origin = origin->second;
      concrete_origin.arguments = arguments;
      concrete_origin.type_parameters.clear();
      program_.origins.emplace(key, std::move(concrete_origin));
    }
  }
  // 模板表在 Collect 后不再插入或改写，队列借用的节点地址保持稳定。
  // 只排入模板引用；取出队列项时融合克隆与规范化，不沿泛型调用链递归展开 C++ 栈。
  if (function != function_templates_.end()) {
    functions_.push_back(MakeFunctionApplication(*function->second, key, arguments, location));
    work_.push_back({.kind = Work::Kind::Function, .index = functions_.size() - 1});
  } else if (const auto owner = class_templates_.find(name); owner != class_templates_.end()) {
    Class* application = nullptr;
    if (application_kind == ApplicationKind::Abstract) {
      application =
          program_.templates.class_applications.emplace_back(std::make_unique<Class>()).get();
    }
    QueueNominal(*owner->second, key, arguments, location, application, classes_,
                 Work::Kind::Class);
  } else if (const auto interface = interface_templates_.find(name);
             interface != interface_templates_.end()) {
    Interface* application = nullptr;
    if (application_kind == ApplicationKind::Abstract) {
      application =
          program_.templates.interface_applications.emplace_back(std::make_unique<Interface>())
              .get();
    }
    QueueNominal(*interface->second, key, arguments, location, application, interfaces_,
                 Work::Kind::Interface);
  } else {
    Error(location, "unknown generic declaration '" + name + "'");
  }
  return key;
}

bool Specializer::IsShadowed(const std::string& name) const {
  return std::ranges::any_of(scopes_ | std::views::reverse,
                             [&](const auto& scope) -> bool { return scope.contains(name); });
}

bool Specializer::IsGenericDeclaration(std::string_view name) const {
  return function_templates_.contains(name) || class_templates_.contains(name) ||
         interface_templates_.contains(name);
}

void Specializer::Normalize(TypeName& type, const TypeSubstitutions& substitutions) {
  if (type_depth_ >= kMaxTypeNesting) {
    ReportNestingLimit(type.location);
    return;
  }
  ++type_depth_;
  NormalizeType(type, substitutions);
  if (type_depth_ == 1 && diagnostics_.empty() && !IsTypeWithinLimit(type)) {
    ReportNestingLimit(type.location);
  }
  --type_depth_;
}

void Specializer::NormalizeType(TypeName& type, const TypeSubstitutions& substitutions) {
  if (type.kind == TypeName::Kind::Parameter) {
    if (const auto found = substitutions.find(type.parameter); found != substitutions.end()) {
      const auto location = type.location;
      type = found->second;
      // 方法参数换名保留引用位置，具体实参沿用书写实参的位置。
      if (type.kind == TypeName::Kind::Parameter) {
        type.location = location;
      }
    }
    return;
  }
  const bool collapse = SubstitutesNullableElement(type, substitutions);
  for (auto& argument : type.arguments) {
    Normalize(argument, substitutions);
  }
  if (collapse && IsNullableTypeName(type.arguments.front())) {
    type = TypeName(type.arguments.front());
    return;
  }
  NormalizeTypeHead(type);
}

std::optional<TypeName> Specializer::ExpandAliasHead(const TypeName& type,
                                                     AliasExpansionMode mode) {
  if (type.kind != TypeName::Kind::Named && type.kind != TypeName::Kind::Generic) {
    return std::nullopt;
  }
  const auto found = aliases_.find(type.name);
  if (found == aliases_.end()) {
    return std::nullopt;
  }
  const auto& alias = found->second;
  const auto key = SpecializationName(type.name, type.arguments);
  if (active_aliases_.size() >= kMaxTypeNesting || !active_aliases_.insert(key).second) {
    Error(type.location, "cyclic or expanding type alias '" + type.name + "'");
    return type;
  }
  if (!alias.type_parameters.empty() &&
      application_states_.try_emplace(key, ApplicationState::Recorded).second) {
    applications_.push_back(
        {.name = type.name, .arguments = type.arguments, .location = type.location});
  }
  const auto substitutions = Bind(alias.type_parameters, type.arguments, type.location);
  auto expanded = mode == AliasExpansionMode::Normalize
                      ? CloneNormalizedType(alias.target, substitutions)
                      : ExpandAlias(SubstituteTypeName(alias.target, substitutions));
  active_aliases_.erase(key);
  return expanded;
}

void Specializer::NormalizeTypeHead(TypeName& type) {
  if (auto expanded = ExpandAliasHead(type, AliasExpansionMode::Normalize)) {
    type = std::move(*expanded);
    return;
  }
  if (type.kind == TypeName::Kind::Generic) {
    // 内建泛型由类型检查器直接解析；含类型参数的应用留给定义检查建立抽象成员签名。
    if (IsBuiltinGenericName(type.name) || type.name == kReactiveReadTypeName ||
        std::ranges::any_of(type.arguments, HasTypeParameters)) {
      return;
    }
    type.name = Instantiate(type.name, type.arguments, type.location, ApplicationKind::Concrete);
    type.kind = TypeName::Kind::Named;
    type.arguments.clear();
  }
}

TypeName Specializer::CloneNormalizedType(const TypeName& source,
                                          const TypeSubstitutions& substitutions) {
  auto result = source;
  Normalize(result, substitutions);
  return result;
}

TypeName Specializer::TransformType(const TypeName& source) {
  return CloneNormalizedType(source, *clone_substitutions_);
}

void Specializer::TransformApplication(Expression& target, const Expression& source) {
  NormalizeExpressionHead(target, *clone_substitutions_, source.object.get());
}

const Expression& Specializer::OriginalTypeTest(const Expression& expression) const {
  const auto found = type_test_sources_.find(&expression);
  return found == type_test_sources_.end() ? expression : *found->second;
}

bool Specializer::IsSpecializedTypeTest(const Expression& expression) const {
  return type_tests_classified_ && type_test_sources_.contains(&expression);
}

void Specializer::MarkGenericTypeTest(const Expression& expression) {
  generic_type_tests_.insert(&OriginalTypeTest(expression));
}

void Specializer::FinishTypeTestClassification() {
  absl::erase_if(type_test_sources_,
                 [&](const auto& test) { return !generic_type_tests_.contains(test.second); });
  type_tests_classified_ = true;
}

void Specializer::RecordTypeTest(Expression& target, const Expression& source) {
  const auto& origin = OriginalTypeTest(source);
  if (!type_tests_classified_ || generic_type_tests_.contains(&origin)) {
    type_test_sources_.emplace(&target, &origin);
  }
}

void Specializer::BeginScope() {
  scopes_.emplace_back();
}

void Specializer::EndScope() {
  scopes_.pop_back();
}

void Specializer::Declare(const std::string& name) {
  scopes_.back().insert(name);
}

void Specializer::NormalizeExpressionHead(Expression& expression,
                                          const TypeSubstitutions& substitutions,
                                          const Expression* object) {
  if (expression.type_arguments.empty()) {
    return;
  }
  if (expression.kind == Expression::Kind::Name && IsShadowed(expression.text)) {
    Error(expression.location, "type arguments cannot be applied to a local binding");
    return;
  }
  // 方法应用和含类型参数的应用依赖接收者或抽象环境，由类型检查器在调用点求解。
  if ((expression.kind == Expression::Kind::Member &&
       !IsBuiltinGenericExpression(expression, object)) ||
      std::ranges::any_of(expression.type_arguments, HasTypeParameters)) {
    return;
  }
  if (aliases_.contains(expression.text)) {
    TypeName type{
        .name = expression.text,
        .location = expression.location,
        .kind = TypeName::Kind::Generic,
        .arguments = expression.type_arguments,
        .parameter = {},
    };
    Normalize(type, substitutions);
    if (type.kind == TypeName::Kind::Named ||
        (type.kind == TypeName::Kind::Generic &&
         (type.name == kSetTypeName || type.name == kMapTypeName))) {
      expression.text = type.name;
      expression.type_arguments = type.arguments;
    } else {
      Error(expression.location, "type alias does not name a constructible type");
    }
  } else if (IsGenericDeclaration(expression.text)) {
    expression.text = Instantiate(expression.text, expression.type_arguments, expression.location,
                                  ApplicationKind::Concrete);
    expression.type_arguments.clear();
  } else if (!IsBuiltinGenericExpression(expression, object)) {
    Error(expression.location, "type arguments require a generic declaration");
  }
}

void Specializer::Normalize(Expression* expression, const TypeSubstitutions& substitutions) {
  if (expression == nullptr) {
    return;
  }
  if (expression->type.kind != TypeName::Kind::Inferred) {
    Normalize(expression->type, substitutions);
  }
  for (auto& argument : expression->type_arguments) {
    Normalize(argument, substitutions);
  }
  NormalizeExpressionHead(*expression, substitutions, expression->object.get());
  const auto normalize = [&](Expression* child) { Normalize(child, substitutions); };
  VisitExpressionParts(
      *expression, normalize,
      [&](const auto& arguments) { VisitCallArgumentValues(arguments, normalize); },
      [&](const MatchArm& arm) {
        BeginScope();
        if (arm.kind == MatchArm::Kind::Binding) {
          Declare(arm.binding);
        }
        normalize(arm.pattern.get());
        normalize(arm.value.get());
        EndScope();
      });
  if (expression->function) {
    Normalize(*expression->function, substitutions);
  }
}

void Specializer::Normalize(Statement* statement, const TypeSubstitutions& substitutions) {
  if (statement == nullptr) {
    return;
  }
  const bool has_scope = statement->IntroducesScope();
  if (has_scope) {
    scopes_.emplace_back();
  }
  if (statement->type.kind != TypeName::Kind::Inferred) {
    Normalize(statement->type, substitutions);
  }
  VisitStatementParts(
      *statement, [&](auto field) { Normalize(((*statement).*field).get(), substitutions); },
      [&](auto field) {
        auto* child = ((*statement).*field).get();
        if (field == &Statement::initializer) {
          Normalize(child, substitutions);
        } else {
          NormalizeScoped(child, substitutions);
        }
      },
      [&] { Declare(statement->name); },
      [&](Statement::Catch& clause) {
        BeginScope();
        if (!clause.name.empty()) {
          Normalize(clause.type, substitutions);
          Declare(clause.name);
        }
        Normalize(clause.body.get(), substitutions);
        EndScope();
      },
      [&](Statement* child) { Normalize(child, substitutions); },
      [&](const Statement::Case& branch) {
        Normalize(branch.label.get(), substitutions);
        Normalize(branch.body.get(), substitutions);
      });
  if (statement->kind == Statement::Kind::VariableDeclaration) {
    scopes_.back().insert(statement->name);
  }
  if (has_scope) {
    scopes_.pop_back();
  }
}

void Specializer::NormalizeScoped(Statement* statement, const TypeSubstitutions& substitutions) {
  if (statement != nullptr) {
    scopes_.emplace_back();
    Normalize(statement, substitutions);
    scopes_.pop_back();
  }
}

void Specializer::NormalizeInitializedType(TypeName& type,
                                           std::unique_ptr<Expression>& initializer,
                                           const TypeSubstitutions& substitutions) {
  Normalize(type, substitutions);
  InitializeNullableDefault(type, initializer);
  Normalize(initializer.get(), substitutions);
}

void Specializer::Normalize(Function& function, const TypeSubstitutions& substitutions) {
  NormalizeAttributes(function.attributes, substitutions);
  scopes_.emplace_back();
  for (auto& parameter : function.type_parameters) {
    if (parameter.bound) {
      Normalize(*parameter.bound, substitutions);
    }
  }
  Normalize(function.return_type, substitutions);
  for (auto& parameter : function.parameters) {
    NormalizeInitializedType(parameter.type, parameter.initializer, substitutions);
    if (parameter.binding == Parameter::Binding::Local) {
      scopes_.back().insert(parameter.name);
    }
  }
  Normalize(function.body.get(), substitutions);
  scopes_.pop_back();
}

void Specializer::Normalize(Class& owner, const TypeSubstitutions& substitutions) {
  NormalizeAttributes(owner.attributes, substitutions);
  if (owner.base_class) {
    Normalize(*owner.base_class, substitutions);
  }
  for (auto& interface : owner.interfaces) {
    Normalize(interface, substitutions);
  }
  for (auto& field : owner.fields) {
    NormalizeAttributes(field.attributes, substitutions);
    NormalizeInitializedType(field.type, field.initializer, substitutions);
  }
  for (auto& method : owner.methods) {
    Normalize(method, substitutions);
  }
  for (auto& method : owner.method_templates) {
    Normalize(method, substitutions);
  }
  if (owner.constructor) {
    Normalize(*owner.constructor, substitutions);
  }
}

void Specializer::NormalizeAttributes(std::span<Attribute> attributes,
                                      const TypeSubstitutions& substitutions) {
  for (auto& attribute : attributes) {
    Normalize(attribute.type, substitutions);
    for (auto& argument : attribute.arguments) {
      Normalize(argument.value.get(), substitutions);
    }
  }
}

void Specializer::CollectDeclarations() {
  absl::flat_hash_set<std::string> names;
  const auto declare = [&](const auto& declaration, const std::string& kind) -> void {
    if (!names.insert(declaration.name).second) {
      Error(declaration.location, "duplicate " + kind + " '" + declaration.name + "'");
    }
  };
  for (const auto& declaration : program_.functions) {
    declare(declaration, "function");
  }
  for (const auto& declaration : program_.classes) {
    declare(declaration, "type");
  }
  for (const auto& declaration : program_.enums) {
    declare(declaration, "type");
  }
  for (const auto& declaration : program_.interfaces) {
    declare(declaration, "interface");
  }
  for (const auto& declaration : program_.aliases) {
    declare(declaration, "type alias");
  }
  for (const auto& declaration : program_.globals) {
    declare(declaration, "global");
  }
}

void Specializer::CollectAliases() {
  for (auto& alias : program_.aliases) {
    if (IsBuiltinName(alias.name)) {
      Error(alias.location, "type alias name is reserved for a builtin");
    }
    if (!aliases_.emplace(alias.name, alias).second) {
      Error(alias.location, "duplicate type alias '" + alias.name + "'");
    }
  }
}

void Specializer::CollectFunctionTemplates() {
  for (auto& function : program_.functions) {
    auto& origin = program_.origins.at(function.name);
    DescribeParameters(origin, function.type_parameters);
    if (!function.type_parameters.empty()) {
      origin.generic_signature = DescribeFunctionContract(function, function.name, std::nullopt);
    }
    if (IsBuiltinName(function.name)) {
      Error(function.location, "function name is reserved for a builtin");
    }
    if (function.type_parameters.empty()) {
      functions_.push_back({
          .declaration = std::move(function),
          .substitutions = {},
          .source = nullptr,
          .expansion_depth = 0,
          .abstract = nullptr,
      });
      work_.push_back({.kind = Work::Kind::Function, .index = functions_.size() - 1});
    } else {
      program_.templates.functions.push_back(std::move(function));
    }
  }
  program_.functions.clear();
  for (auto& function : program_.templates.functions) {
    function_templates_.emplace(function.name, &function);
  }
}

template <typename T, typename Describe>
void Specializer::CollectNominalTemplates(std::vector<T>& declarations,
                                          absl::flat_hash_map<std::string, T*>& index,
                                          std::vector<T>& templates,
                                          std::deque<Pending<T>>& pending,
                                          Work::Kind kind,
                                          const Describe& describe) {
  for (auto& owner : declarations) {
    owner.method_templates = ExtractMethodTemplates(owner.methods);
    describe(owner);
    if (owner.type_parameters.empty()) {
      pending.push_back({
          .declaration = std::move(owner),
          .substitutions = {},
          .source = nullptr,
          .expansion_depth = 0,
          .abstract = nullptr,
      });
      work_.push_back({.kind = kind, .index = pending.size() - 1});
    } else {
      templates.push_back(std::move(owner));
    }
  }
  declarations.clear();
  for (auto& owner : templates) {
    index.emplace(owner.name, &owner);
  }
}

void Specializer::NormalizeAliases() {
  std::vector<Program::TypeAlias> concrete;
  for (auto& alias : program_.aliases) {
    DescribeParameters(program_.origins.at(alias.name), alias.type_parameters);
    (alias.type_parameters.empty() ? concrete : program_.templates.aliases)
        .push_back(std::move(alias));
  }
  program_.aliases = std::move(concrete);
  for (auto& alias : program_.aliases) {
    Normalize(alias.target, {});
  }
}

Diagnostics Specializer::Initialize() {
  CollectDeclarations();
  CollectAliases();
  CollectFunctionTemplates();
  CollectNominalTemplates(
      program_.classes, class_templates_, program_.templates.classes, classes_, Work::Kind::Class,
      [this](const Class& owner) {
        if (IsBuiltinName(owner.name) && !IsStandardTypeNamespace(program_, owner)) {
          Error(owner.location, "type name is reserved for a builtin");
        }
        DescribeClassTemplate(owner);
      });
  CollectNominalTemplates(program_.interfaces, interface_templates_, program_.templates.interfaces,
                          interfaces_, Work::Kind::Interface,
                          [this](const Interface& owner) { DescribeInterfaceTemplate(owner); });
  NormalizeAliases();
  for (auto& declaration : program_.enums) {
    NormalizeAttributes(declaration.attributes, {});
    for (auto& member : declaration.members) {
      NormalizeAttributes(member.attributes, {});
    }
  }
  for (auto& selection : program_.reflection) {
    ForEachReflectionType(selection, [&](TypeName& type) { Normalize(type, {}); });
  }
  for (auto& global : program_.globals) {
    if (global.type.kind != TypeName::Kind::Inferred) {
      Normalize(global.type, {});
    }
    Normalize(global.initializer.get(), {});
  }
  Expand();
  Publish();
  return TakeDiagnostics();
}

void Specializer::NormalizeArguments(std::span<TypeName> arguments) {
  for (auto& argument : arguments) {
    Normalize(argument, {});
  }
}

Diagnostics Specializer::Retain(std::span<const GenericSpecialization> retained) {
  for (const auto& request : retained) {
    if (request.method) {
      continue;
    }
    auto arguments = request.arguments;
    NormalizeArguments(arguments);
    const auto application_kind = std::ranges::any_of(arguments, HasTypeParameters)
                                      ? ApplicationKind::Abstract
                                      : ApplicationKind::Concrete;
    (void)Instantiate(request.name, arguments, {}, application_kind);
  }
  Expand();
  Publish();
  return TakeDiagnostics();
}

void Specializer::Expand() {
  const auto depth = expansion_depth_;
  // 深度优先处理依赖，保证指数分叉的展开递归先触达深度边界，而非耗尽整个宽度。
  while (diagnostics_.empty() && !work_.empty()) {
    const auto work = work_.back();
    work_.pop_back();
    if (work.kind == Work::Kind::Function) {
      ExpandFunction(functions_.at(work.index));
    } else if (work.kind == Work::Kind::Class) {
      ExpandClass(classes_.at(work.index));
    } else if (work.kind == Work::Kind::Interface) {
      ExpandInterface(interfaces_.at(work.index));
    } else {
      ExpandFunction(methods_.at(work.index).function);
    }
  }
  expansion_depth_ = depth;
}

void Specializer::ExpandFunction(Pending<Function>& pending) {
  expansion_depth_ = pending.expansion_depth;
  if (pending.source == nullptr) {
    Normalize(pending.declaration, pending.substitutions);
    return;
  }
  const auto name = pending.declaration.name;
  auto application = std::move(pending.declaration.application);
  clone_substitutions_ = &pending.substitutions;
  pending.declaration = CloneFunction(*pending.source, *this);
  clone_substitutions_ = nullptr;
  pending.declaration.name = name;
  pending.declaration.type_parameters.clear();
  pending.declaration.application = std::move(application);
}

template <typename T, typename Clone>
void Specializer::CloneNominal(Pending<T>& pending, T& target, const Clone& clone) {
  const auto name = target.name;
  clone_substitutions_ = &pending.substitutions;
  target = clone(*pending.source);
  clone_substitutions_ = nullptr;
  target.name = name;
  target.type_parameters.clear();
  AssignMethodParameters(target.method_templates, name);
}

void Specializer::ExpandClass(Pending<Class>& pending) {
  expansion_depth_ = pending.expansion_depth;
  auto& target = pending.abstract != nullptr ? *pending.abstract : pending.declaration;
  class_declarations_.insert_or_assign(target.name, &target);
  if (pending.source == nullptr) {
    Normalize(target, pending.substitutions);
    return;
  }
  // 抽象应用只提供成员签名；方法体由模板自身的定义检查覆盖，不复制以免重复诊断。
  CloneNominal(pending, target, [&](const Class& source) {
    return pending.abstract != nullptr ? CloneClassDeclaration(source, *this)
                                       : CloneClass(source, *this);
  });
}

void Specializer::ExpandInterface(Pending<Interface>& pending) {
  expansion_depth_ = pending.expansion_depth;
  auto& target = pending.abstract != nullptr ? *pending.abstract : pending.declaration;
  interface_declarations_.insert_or_assign(target.name, &target);
  if (pending.source != nullptr) {
    CloneNominal(pending, target,
                 [&](const Interface& source) { return CloneInterface(source, *this); });
    return;
  }
  NormalizeAttributes(target.attributes, pending.substitutions);
  for (auto& method : target.methods) {
    Normalize(method, pending.substitutions);
  }
  for (auto& method : target.method_templates) {
    Normalize(method, pending.substitutions);
  }
}

void Specializer::Publish() {
  for (auto& method : methods_) {
    auto& declaration = method.function.declaration;
    if (method.kind == DeclarationKind::Interface) {
      interface_declarations_.at(method.owner)->methods.push_back(std::move(declaration));
    } else {
      class_declarations_.at(method.owner)->methods.push_back(std::move(declaration));
    }
  }
  for (auto& function : functions_) {
    program_.functions.push_back(std::move(function.declaration));
  }
  functions_.clear();
  methods_.clear();
  const auto publish_nominal = [](auto& pending, auto& declarations, auto& index) {
    for (auto& item : pending) {
      if (item.abstract == nullptr) {
        declarations.push_back(std::move(item.declaration));
      }
    }
    pending.clear();
    for (auto& owner : declarations) {
      index.insert_or_assign(owner.name, &owner);
    }
  };
  publish_nominal(classes_, program_.classes, class_declarations_);
  publish_nominal(interfaces_, program_.interfaces, interface_declarations_);
}

const Function* Specializer::FunctionTemplate(std::string_view name) const {
  const auto found = function_templates_.find(name);
  return found == function_templates_.end() ? nullptr : found->second;
}

const Class* Specializer::ClassTemplate(std::string_view name) const {
  const auto found = class_templates_.find(name);
  return found == class_templates_.end() ? nullptr : found->second;
}

const Interface* Specializer::InterfaceTemplate(std::string_view name) const {
  const auto found = interface_templates_.find(name);
  return found == interface_templates_.end() ? nullptr : found->second;
}

const Program::TypeAlias* Specializer::AliasTemplate(std::string_view name) const {
  const auto found = aliases_.find(name);
  return found == aliases_.end() || found->second.type_parameters.empty() ? nullptr
                                                                          : &found->second;
}

TypeName Specializer::ExpandAlias(TypeName type) {
  if (auto expanded = ExpandAliasHead(type, AliasExpansionMode::Substitute)) {
    return std::move(*expanded);
  }
  for (auto& argument : type.arguments) {
    argument = ExpandAlias(std::move(argument));
  }
  return type;
}

TypeName Specializer::DescribeType(TypeName type) const {
  if (type.kind == TypeName::Kind::Named) {
    if (const auto found = generic_types_.find(type.name); found != generic_types_.end()) {
      type = found->second;
    }
  }
  for (auto& argument : type.arguments) {
    argument = DescribeType(std::move(argument));
  }
  return type;
}

std::string Specializer::Specialize(const std::string& name,
                                    const std::vector<TypeName>& arguments,
                                    SourceLocation location,
                                    ApplicationKind application_kind) {
  auto normalized = arguments;
  NormalizeArguments(normalized);
  const auto result = Instantiate(name, normalized, location, application_kind);
  Expand();
  return result;
}

Diagnostics Specializer::TakeDiagnostics() {
  return std::exchange(diagnostics_, {});
}

std::vector<Specializer::Application> Specializer::TakeApplications() {
  return std::exchange(applications_, {});
}

absl::flat_hash_map<std::string, TypeName> Specializer::TakeTypeApplications() {
  return std::exchange(generic_types_, {});
}

const Function* Specializer::FunctionSource(std::size_t index) const {
  return functions_.at(index).source;
}

const Class* Specializer::ClassSource(std::size_t index) const {
  return classes_.at(index).source;
}

const Function& Specializer::function(std::size_t index) const {
  return functions_.at(index).declaration;
}

const Class& Specializer::class_declaration(std::size_t index) const {
  const auto& pending = classes_.at(index);
  return pending.abstract != nullptr ? *pending.abstract : pending.declaration;
}

const Interface& Specializer::interface_declaration(std::size_t index) const {
  const auto& pending = interfaces_.at(index);
  return pending.abstract != nullptr ? *pending.abstract : pending.declaration;
}

bool Specializer::IsAbstractClass(std::size_t index) const {
  return classes_.at(index).abstract != nullptr;
}

bool Specializer::IsAbstractInterface(std::size_t index) const {
  return interfaces_.at(index).abstract != nullptr;
}

void Specializer::SetExpansionOwner(std::string_view name) {
  const auto found = expansion_depths_.find(name);
  expansion_depth_ = found == expansion_depths_.end() ? 0 : found->second;
}

}  // namespace vela::frontend
