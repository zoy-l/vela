#include "compiler/frontend/syntax/ast_clone.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <utility>
#include <vector>
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"

namespace vela::frontend {
namespace {

class AstCloner final {
 public:
  enum class Bodies : std::uint8_t { Include, Exclude };
  explicit AstCloner(std::optional<SourceLocation> origin = std::nullopt,
                     AstCloneTransform* transform = nullptr,
                     Bodies bodies = Bodies::Include)
      : origin_(origin), transform_(transform), bodies_(bodies) {}
  Function CloneFunction(const Function& source);
  Class CloneClass(const Class& source);
  Interface CloneInterface(const Interface& source);
  Program CloneProgram(const Program& source);

 private:
  [[nodiscard]] SourceLocation Relocate(SourceLocation location) const {
    if (origin_) {
      location.source_id = origin_->source_id;
      location.line += origin_->line - 1;
    }
    return location;
  }
  [[nodiscard]] TypeName CloneType(const TypeName& source) const {
    if (transform_ != nullptr && source.kind != TypeName::Kind::Inferred) {
      return transform_->TransformType(source);
    }
    TypeName result{
        .name = source.name,
        .location = Relocate(source.location),
        .kind = source.kind,
        .arguments = {},
        .parameter = source.parameter,
    };
    result.arguments.reserve(source.arguments.size());
    for (const auto& argument : source.arguments) {
      result.arguments.push_back(CloneType(argument));
    }
    return result;
  }
  [[nodiscard]] std::vector<TypeParameter> CloneTypeParameters(
      const std::vector<TypeParameter>& source) const {
    std::vector<TypeParameter> result;
    result.reserve(source.size());
    for (const auto& parameter : source) {
      result.push_back({
          .name = parameter.name,
          .location = Relocate(parameter.location),
          .bound = parameter.bound ? std::optional(CloneType(*parameter.bound)) : std::nullopt,
          .identity = parameter.identity,
      });
    }
    return result;
  }
  std::unique_ptr<Expression> CloneExpression(const Expression* source);
  std::unique_ptr<Statement> CloneStatement(const Statement* source);
  std::unique_ptr<Statement> CloneScopedStatement(const Statement* source);
  Field CloneField(const Field& source);
  std::vector<CallArgument> CloneCallArguments(const std::vector<CallArgument>& source);
  std::vector<Attribute> CloneAttributes(const std::vector<Attribute>& source);
  std::optional<SourceLocation> origin_;
  AstCloneTransform* transform_;
  Bodies bodies_;
};

std::unique_ptr<Expression> AstCloner::CloneExpression(const Expression* source) {
  if (source == nullptr) {
    return nullptr;
  }
  auto result = std::make_unique<Expression>();
  result->kind = source->kind;
  result->operation = source->operation;
  result->location = Relocate(source->location);
  result->text = source->text;
  result->null_safe = source->null_safe;
  result->postfix = source->postfix;
  result->double_value = source->double_value;
  result->boolean_value = source->boolean_value;
  result->type_arguments.reserve(source->type_arguments.size());
  result->arms.reserve(source->arms.size());
  result->elements.reserve(source->elements.size());
  result->entries.reserve(source->entries.size());
  result->type = CloneType(source->type);
  for (const auto& type : source->type_arguments) {
    result->type_arguments.push_back(CloneType(type));
  }
  if (transform_ != nullptr && !result->type_arguments.empty()) {
    transform_->TransformApplication(*result, *source);
  }
  result->left = CloneExpression(source->left.get());
  result->right = CloneExpression(source->right.get());
  result->operand = CloneExpression(source->operand.get());
  result->callee = CloneExpression(source->callee.get());
  result->object = CloneExpression(source->object.get());
  result->index = CloneExpression(source->index.get());
  for (const auto& element : source->elements) {
    result->elements.push_back(CloneExpression(element.get()));
  }
  for (const auto& entry : source->entries) {
    result->entries.push_back({
        .key = CloneExpression(entry.key.get()),
        .value = CloneExpression(entry.value.get()),
    });
  }
  result->arguments = CloneCallArguments(source->arguments);
  for (const auto& arm : source->arms) {
    if (transform_ != nullptr) {
      transform_->BeginScope();
      if (arm.kind == MatchArm::Kind::Binding) {
        transform_->Declare(arm.binding);
      }
    }
    result->arms.push_back({
        .kind = arm.kind,
        .location = Relocate(arm.location),
        .binding = arm.binding,
        .pattern = CloneExpression(arm.pattern.get()),
        .value = CloneExpression(arm.value.get()),
    });
    if (transform_ != nullptr) {
      transform_->EndScope();
    }
  }
  if (source->function) {
    result->function = std::make_unique<Function>(CloneFunction(*source->function));
  }
  return result;
}

std::unique_ptr<Statement> AstCloner::CloneScopedStatement(const Statement* source) {
  if (source == nullptr) {
    return nullptr;
  }
  if (transform_ != nullptr) {
    transform_->BeginScope();
  }
  auto result = CloneStatement(source);
  if (transform_ != nullptr) {
    transform_->EndScope();
  }
  return result;
}

std::unique_ptr<Statement> AstCloner::CloneStatement(const Statement* source) {
  if (source == nullptr) {
    return nullptr;
  }
  const bool has_scope = source->IntroducesScope();
  if (transform_ != nullptr && has_scope) {
    transform_->BeginScope();
  }
  auto result = std::make_unique<Statement>();
  result->kind = source->kind;
  result->location = Relocate(source->location);
  result->type = CloneType(source->type);
  result->echo = source->echo;
  result->binding = source->binding;
  result->reactivity = source->reactivity;
  result->name = source->name;
  result->initializer = CloneStatement(source->initializer.get());
  result->expression = CloneExpression(source->expression.get());
  result->condition = CloneExpression(source->condition.get());
  result->iterable = CloneExpression(source->iterable.get());
  if (transform_ != nullptr && source->kind == Statement::Kind::ForEach) {
    transform_->Declare(source->name);
  }
  result->then_branch = CloneScopedStatement(source->then_branch.get());
  result->else_branch = CloneScopedStatement(source->else_branch.get());
  result->finally_branch = CloneScopedStatement(source->finally_branch.get());
  result->catches.reserve(source->catches.size());
  result->statements.reserve(source->statements.size());
  result->cases.reserve(source->cases.size());
  for (const auto& clause : source->catches) {
    if (transform_ != nullptr) {
      transform_->BeginScope();
    }
    auto type = CloneType(clause.type);
    if (transform_ != nullptr && !clause.name.empty()) {
      transform_->Declare(clause.name);
    }
    result->catches.push_back({
        .location = Relocate(clause.location),
        .name = clause.name,
        .type = std::move(type),
        .body = CloneStatement(clause.body.get()),
    });
    if (transform_ != nullptr) {
      transform_->EndScope();
    }
  }
  result->increment = CloneExpression(source->increment.get());
  for (const auto& child : source->statements) {
    result->statements.push_back(CloneStatement(child.get()));
  }
  for (const auto& branch : source->cases) {
    result->cases.push_back({
        .location = Relocate(branch.location),
        .label = CloneExpression(branch.label.get()),
        .body = CloneStatement(branch.body.get()),
    });
  }
  if (transform_ != nullptr) {
    if (source->kind == Statement::Kind::VariableDeclaration) {
      transform_->Declare(source->name);
    }
    if (has_scope) {
      transform_->EndScope();
    }
  }
  return result;
}

Function AstCloner::CloneFunction(const Function& source) {
  if (transform_ != nullptr) {
    transform_->BeginScope();
  }
  Function result;
  result.name = source.name;
  result.attributes = CloneAttributes(source.attributes);
  result.return_type = CloneType(source.return_type);
  result.parameters.reserve(source.parameters.size());
  for (const auto& parameter : source.parameters) {
    result.parameters.push_back({
        .type = CloneType(parameter.type),
        .name = parameter.name,
        .location = Relocate(parameter.location),
        .initializer = CloneExpression(parameter.initializer.get()),
        .binding = parameter.binding,
        .member_name = parameter.member_name,
    });
    if (transform_ != nullptr) {
      auto& copied = result.parameters.back();
      InitializeNullableDefault(copied.type, copied.initializer);
      if (parameter.binding == Parameter::Binding::Local) {
        transform_->Declare(parameter.name);
      }
    }
  }
  result.body = bodies_ == Bodies::Include ? CloneStatement(source.body.get()) : nullptr;
  result.location = Relocate(source.location);
  result.type_parameters = CloneTypeParameters(source.type_parameters);
  if (source.application) {
    Function::Application application{.name = source.application->name, .arguments = {}};
    for (const auto& argument : source.application->arguments) {
      application.arguments.push_back(CloneType(argument));
    }
    result.application = std::move(application);
  }
  result.visibility = source.visibility;
  result.storage = source.storage;
  result.export_kind = source.export_kind;
  result.native_symbol = source.native_symbol;
  result.intrinsic = source.intrinsic;
  result.intrinsic_operation = source.intrinsic_operation;
  result.optional_parameters = source.optional_parameters;
  result.is_async = source.is_async;
  result.is_override = source.is_override;
  result.is_getter = source.is_getter;
  result.is_setter = source.is_setter;
  result.has_super_call = source.has_super_call;
  if (transform_ != nullptr) {
    transform_->EndScope();
  }
  return result;
}

Field AstCloner::CloneField(const Field& source) {
  const auto bodies = bodies_;
  if (source.reactivity == Reactivity::Computed && source.type.kind == TypeName::Kind::Inferred) {
    // 抽象应用也需要表达式体来推导成员类型；不复制无关方法体。
    bodies_ = Bodies::Include;
  }
  auto initializer = CloneExpression(source.initializer.get());
  bodies_ = bodies;
  Field result{
      .type = CloneType(source.type),
      .name = source.name,
      .location = Relocate(source.location),
      .visibility = source.visibility,
      .storage = source.storage,
      .binding = source.binding,
      .reactivity = source.reactivity,
      .initializer = std::move(initializer),
      .attributes = CloneAttributes(source.attributes),
  };
  if (transform_ != nullptr) {
    InitializeNullableDefault(result.type, result.initializer);
  }
  return result;
}

std::vector<CallArgument> AstCloner::CloneCallArguments(const std::vector<CallArgument>& source) {
  std::vector<CallArgument> result;
  result.reserve(source.size());
  for (const auto& argument : source) {
    result.push_back({
        .name = argument.name,
        .location = Relocate(argument.location),
        .value = CloneExpression(argument.value.get()),
    });
  }
  return result;
}

std::vector<Attribute> AstCloner::CloneAttributes(const std::vector<Attribute>& source) {
  std::vector<Attribute> result;
  result.reserve(source.size());
  for (const auto& attribute : source) {
    Attribute copied{
        .type = CloneType(attribute.type),
        .arguments = CloneCallArguments(attribute.arguments),
        .location = Relocate(attribute.location),
    };
    result.push_back(std::move(copied));
  }
  return result;
}

Program AstCloner::CloneProgram(const Program& source) {
  Program result;
  result.functions.reserve(source.functions.size());
  result.classes.reserve(source.classes.size());
  result.enums.reserve(source.enums.size());
  result.globals.reserve(source.globals.size());
  const auto relocate_imports = [this](auto imports) {
    for (auto& imported : imports) {
      imported.location = Relocate(imported.location);
      imported.diagnostic_location = Relocate(imported.diagnostic_location);
    }
    return imports;
  };
  result.imports = relocate_imports(source.imports);
  result.unused_imports = relocate_imports(source.unused_imports);
  result.sources = source.sources;
  result.import_sources = source.import_sources;
  result.file_resolutions = source.file_resolutions;
  result.standard_names = source.standard_names;
  result.origins = source.origins;
  result.reflection.reserve(source.reflection.size());
  for (const auto& selection : source.reflection) {
    ReflectionSelection copied{
        .module = selection.module,
        .type = CloneType(selection.type),
        .members = {},
        .source_path = selection.source_path,
        .location = Relocate(selection.location),
        .source = selection.source,
    };
    copied.members.reserve(selection.members.size());
    for (const auto& member : selection.members) {
      copied.members.push_back({
          .kind = member.kind,
          .name = member.name,
          .type_arguments = {},
          .location = Relocate(member.location),
      });
      auto& arguments = copied.members.back().type_arguments;
      arguments.reserve(member.type_arguments.size());
      for (const auto& argument : member.type_arguments) {
        arguments.push_back(CloneType(argument));
      }
    }
    result.reflection.push_back(std::move(copied));
  }
  for (const auto& declaration : source.enums) {
    Enum copied{
        .name = declaration.name,
        .members = {},
        .location = Relocate(declaration.location),
        .export_kind = declaration.export_kind,
        .attributes = CloneAttributes(declaration.attributes),
    };
    copied.members.reserve(declaration.members.size());
    for (const auto& member : declaration.members) {
      copied.members.push_back({
          .name = member.name,
          .location = Relocate(member.location),
          .attributes = CloneAttributes(member.attributes),
      });
    }
    result.enums.push_back(std::move(copied));
  }
  result.aliases.reserve(source.aliases.size());
  for (const auto& alias : source.aliases) {
    result.aliases.push_back({
        .name = alias.name,
        .target = CloneType(alias.target),
        .location = Relocate(alias.location),
        .type_parameters = CloneTypeParameters(alias.type_parameters),
        .export_kind = alias.export_kind,
    });
  }
  for (const auto& function : source.functions) {
    result.functions.push_back(CloneFunction(function));
  }
  result.interfaces.reserve(source.interfaces.size());
  for (const auto& declaration : source.interfaces) {
    result.interfaces.push_back(CloneInterface(declaration));
  }
  for (const auto& owner : source.classes) {
    result.classes.push_back(CloneClass(owner));
  }
  for (const auto& global : source.globals) {
    result.globals.push_back({
        .name = global.name,
        .type = CloneType(global.type),
        .initializer = CloneExpression(global.initializer.get()),
        .location = Relocate(global.location),
        .binding = global.binding,
        .export_kind = global.export_kind,
    });
  }
  return result;
}

Interface AstCloner::CloneInterface(const Interface& source) {
  Interface result;
  result.attributes = CloneAttributes(source.attributes);
  result.name = source.name;
  result.location = Relocate(source.location);
  result.type_parameters = CloneTypeParameters(source.type_parameters);
  result.export_kind = source.export_kind;
  for (const auto& method : source.methods) {
    result.methods.push_back(CloneFunction(method));
  }
  for (const auto& method : source.method_templates) {
    result.method_templates.push_back(CloneFunction(method));
  }
  return result;
}

Class AstCloner::CloneClass(const Class& source) {
  Class result;
  result.kind = source.kind;
  result.attributes = CloneAttributes(source.attributes);
  result.name = source.name;
  result.native_key = source.native_key;
  result.location = Relocate(source.location);
  result.type_parameters = CloneTypeParameters(source.type_parameters);
  result.constructor_kind = source.constructor_kind;
  result.reflection_role = source.reflection_role;
  result.export_kind = source.export_kind;
  result.interfaces.reserve(source.interfaces.size());
  result.fields.reserve(source.fields.size());
  if (source.base_class) {
    result.base_class = CloneType(*source.base_class);
  }
  for (const auto& type : source.interfaces) {
    result.interfaces.push_back(CloneType(type));
  }
  for (const auto& field : source.fields) {
    result.fields.push_back(CloneField(field));
  }
  for (const auto& method : source.methods) {
    result.methods.push_back(CloneFunction(method));
  }
  for (const auto& method : source.method_templates) {
    result.method_templates.push_back(CloneFunction(method));
  }
  if (source.constructor) {
    result.constructor = std::make_unique<Function>(CloneFunction(*source.constructor));
  }
  return result;
}

}  // namespace

Function CloneFunction(const Function& source, AstCloneTransform& transform) {
  return AstCloner(std::nullopt, &transform).CloneFunction(source);
}
Class CloneClass(const Class& source, AstCloneTransform& transform) {
  return AstCloner(std::nullopt, &transform).CloneClass(source);
}
Class CloneClassDeclaration(const Class& source, AstCloneTransform& transform) {
  return AstCloner(std::nullopt, &transform, AstCloner::Bodies::Exclude).CloneClass(source);
}
Interface CloneInterface(const Interface& source, AstCloneTransform& transform) {
  return AstCloner(std::nullopt, &transform).CloneInterface(source);
}
Program CloneProgram(const Program& source, SourceLocation origin) {
  return AstCloner(origin).CloneProgram(source);
}

Program CloneProgramDeclaration(const Program& source) {
  return AstCloner(std::nullopt, nullptr, AstCloner::Bodies::Exclude).CloneProgram(source);
}

}  // namespace vela::frontend
