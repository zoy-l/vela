#include "compiler/frontend/modules/module_binding.h"
#include "base/declaration.h"
#include "compiler/frontend/modules/source_file.h"
#include "compiler/frontend/modules/source_loader.h"
#include "compiler/frontend/modules/source_progress.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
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

#include "compiler/frontend/builtins/builtins.h"
#include "compiler/frontend/builtins/standard_environment.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/parser.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {
namespace {

struct Symbol final {
  std::string target;
  ExportKind export_kind = ExportKind::Local;
};

struct NameBinding final {
  std::string target;
  std::optional<std::size_t> imported;
};
struct ImportBinding final {
  std::uint32_t dependency;
  std::size_t imported;
};
struct ModuleScope final {
  absl::flat_hash_map<std::string, Symbol> declarations;
  absl::flat_hash_map<std::string, NameBinding> names;
  absl::flat_hash_map<std::string, ImportBinding> prefixes;
  std::vector<bool> used_imports;
};

class ModuleBinding final {
 public:
  ModuleBinding(std::vector<SourceModule> modules,
                std::vector<SourceFile> sources,
                SourceProgressCallback progress = {})
      : modules_(std::move(modules)),
        sources_(std::move(sources)),
        scopes_(modules_.size()),
        progress_(std::move(progress)) {}

  ParseResult Run();
  Diagnostics BindStandard(Program& program);

 private:
  void Error(SourceLocation location, std::string message);
  template <class Declaration>
  void Declare(const Declaration& declaration, DeclarationKind kind, std::size_t index);
  void CollectDeclarations();
  void BindImports();
  void AddImport(const Program::Import& imported,
                 std::uint32_t dependency,
                 std::size_t import_index,
                 ModuleScope& scope);
  void BindProgram(Program& program);
  void BindClass(Class& declaration, const std::string& owner);
  void BindInterface(Interface& declaration, const std::string& owner);
  void BindFunction(Function& function, const std::string& owner);
  // 先登记整个参数列表再绑定上界，允许上界引用列表中后出现的参数。
  void BeginTypeParameters(std::vector<TypeParameter>& parameters, const std::string& owner);
  void EndTypeParameters();
  void BeginScope();
  void EndScope();
  void DeclareLocal(std::string_view name);
  void BindType(TypeName& type);
  void BindAttributes(std::span<Attribute> attributes);
  void BindExpression(Expression* expression);
  void BindStatement(Statement* statement);
  void BindScoped(Statement* statement);
  [[nodiscard]] bool IsLocal(const std::string& name) const;
  [[nodiscard]] const TypeParameter* FindTypeParameter(std::string_view name) const;
  std::string Resolve(const std::string& name, SourceLocation location);
  std::string ExportedName(std::uint32_t dependency,
                           const std::string& name,
                           SourceLocation location);

  std::vector<SourceModule> modules_;
  std::vector<SourceFile> sources_;
  std::vector<ModuleScope> scopes_;
  SourceProgressCallback progress_;
  Diagnostics diagnostics_;
  std::uint32_t current_ = 0;
  std::vector<std::vector<std::string_view>> locals_;
  absl::flat_hash_map<std::string_view, std::uint32_t> local_bindings_;
  // 参数节点由正在绑定的声明拥有；作用域只在绑定该声明期间借用。
  std::vector<absl::flat_hash_map<std::string_view, const TypeParameter*>> type_parameters_;
  absl::flat_hash_map<std::string_view, const TypeParameter*> type_parameter_bindings_;
};

void ModuleBinding::Error(SourceLocation location, std::string message) {
  diagnostics_.push_back({
      .location = location,
      .message = std::move(message),
      .source_path = sources_.at(location.source_id).path,
  });
}

template <class Declaration>
void ModuleBinding::Declare(const Declaration& declaration,
                            DeclarationKind kind,
                            std::size_t index) {
  auto& scope = scopes_.at(index);
  auto& module = modules_.at(index);
  if (IsBuiltinName(declaration.name) || IsStandardName(declaration.name)) {
    Error(declaration.location, "declaration name is reserved for a builtin");
  }
  const auto binding_id = module.binding_id;
  const auto target = index == 0 ? declaration.name
                                 : "$module" + std::to_string(binding_id) + "." + declaration.name;
  if (!scope.declarations
           .emplace(declaration.name,
                    Symbol{.target = target, .export_kind = declaration.export_kind})
           .second) {
    const auto* category = kind == DeclarationKind::Function ? "function" : "module declaration";
    Error(declaration.location,
          "duplicate " + std::string(category) + " '" + declaration.name + "'");
  }
  scope.names.try_emplace(declaration.name, NameBinding{target, std::nullopt});
  // 类型参数的身份与上界在绑定声明后写入，来源只记录已解析的形式。
  module.program.origins.emplace(target, DeclarationOrigin{
                                             .module_uri = sources_.at(index).path,
                                             .name = declaration.name,
                                             .kind = kind,
                                             .arguments = {},
                                             .type_parameters = {},
                                             .members = {},
                                             .generic_signature = std::string(),
                                         });
}

void ModuleBinding::CollectDeclarations() {
  for (std::size_t index = 0; index < modules_.size(); ++index) {
    const auto started = std::chrono::steady_clock::now();
    auto& module = modules_.at(index);
    const auto& program = module.program;
    for (const auto& declaration : program.functions) {
      Declare(declaration, DeclarationKind::Function, index);
    }
    for (const auto& declaration : program.classes) {
      Declare(declaration, DeclarationKind::Class, index);
    }
    for (const auto& declaration : program.enums) {
      Declare(declaration, DeclarationKind::Enum, index);
    }
    for (const auto& declaration : program.interfaces) {
      Declare(declaration, DeclarationKind::Interface, index);
    }
    for (const auto& declaration : program.aliases) {
      Declare(declaration, DeclarationKind::Alias, index);
    }
    for (const auto& declaration : program.globals) {
      Declare(declaration, DeclarationKind::Global, index);
    }
    module.elapsed += std::chrono::steady_clock::now() - started;
  }
}

void ModuleBinding::AddImport(const Program::Import& imported,
                              std::uint32_t dependency,
                              std::size_t import_index,
                              ModuleScope& scope) {
  if (!imported.alias.empty()) {
    if (IsBuiltinName(imported.alias) || IsStandardName(imported.alias) ||
        scope.names.contains(imported.alias) ||
        !scope.prefixes
             .emplace(imported.alias,
                      ImportBinding{.dependency = dependency, .imported = import_index})
             .second) {
      Error(imported.location, "duplicate or reserved import prefix '" + imported.alias + "'");
    }
    return;
  }
  for (const auto& [name, symbol] : scopes_.at(dependency).declarations) {
    if (symbol.export_kind != ExportKind::Exported) {
      continue;
    }
    const auto [found, inserted] = scope.names.try_emplace(
        name, NameBinding{.target = symbol.target, .imported = import_index});
    if (scope.prefixes.contains(name) || (!inserted && found->second.target != symbol.target)) {
      Error(imported.location, "conflicting imported name '" + name + "'; use an import prefix");
    }
  }
}

void ModuleBinding::BindImports() {
  for (std::size_t index = 0; index < modules_.size(); ++index) {
    const auto started = std::chrono::steady_clock::now();
    auto& module = modules_.at(index);
    auto& scope = scopes_.at(index);
    const auto& imports = module.program.imports;
    scope.used_imports.resize(imports.size());
    for (std::size_t imported = 0; imported < imports.size(); ++imported) {
      AddImport(imports.at(imported), module.dependencies.at(imported), imported, scope);
    }
    module.elapsed += std::chrono::steady_clock::now() - started;
  }
}

bool ModuleBinding::IsLocal(const std::string& name) const {
  return local_bindings_.contains(name);
}

const TypeParameter* ModuleBinding::FindTypeParameter(std::string_view name) const {
  const auto found = type_parameter_bindings_.find(name);
  return found == type_parameter_bindings_.end() ? nullptr : found->second;
}

void ModuleBinding::BeginScope() {
  locals_.emplace_back();
}

void ModuleBinding::EndScope() {
  for (const auto name : locals_.back()) {
    const auto found = local_bindings_.find(name);
    if (--found->second == 0) {
      local_bindings_.erase(found);
    }
  }
  locals_.pop_back();
}

void ModuleBinding::DeclareLocal(std::string_view name) {
  locals_.back().push_back(name);
  ++local_bindings_[name];
}

void ModuleBinding::BeginTypeParameters(std::vector<TypeParameter>& parameters,
                                        const std::string& owner) {
  auto& scope = type_parameters_.emplace_back();
  for (std::size_t index = 0; index < parameters.size(); ++index) {
    auto& parameter = parameters.at(index);
    parameter.identity = {.owner = owner, .index = static_cast<std::uint32_t>(index)};
    const auto [previous, inserted] = scope.try_emplace(parameter.name, nullptr);
    if (!inserted) {
      Error(parameter.location, "duplicate generic parameter '" + parameter.name + "'");
      continue;
    }
    auto& current = type_parameter_bindings_[parameter.name];
    previous->second = current;
    current = &parameter;
  }
  for (auto& parameter : parameters) {
    if (parameter.bound) {
      BindType(*parameter.bound);
    }
  }
}

void ModuleBinding::EndTypeParameters() {
  for (const auto& [name, previous] : type_parameters_.back()) {
    if (previous == nullptr) {
      type_parameter_bindings_.erase(name);
    } else {
      type_parameter_bindings_.at(name) = previous;
    }
  }
  type_parameters_.pop_back();
}

std::string ModuleBinding::ExportedName(std::uint32_t dependency,
                                        const std::string& name,
                                        SourceLocation location) {
  const auto& declarations = scopes_.at(dependency).declarations;
  const auto found = declarations.find(name);
  if (found == declarations.end() || found->second.export_kind != ExportKind::Exported) {
    Error(location, "module does not export '" + name + "'");
    return name;
  }
  return found->second.target;
}

std::string ModuleBinding::Resolve(const std::string& name, SourceLocation location) {
  auto& scope = scopes_.at(current_);
  const auto separator = name.find('.');
  if (separator != std::string::npos) {
    const auto prefix = scope.prefixes.find(std::string_view(name).substr(0, separator));
    if (prefix != scope.prefixes.end()) {
      scope.used_imports[prefix->second.imported] = true;
      return ExportedName(prefix->second.dependency, name.substr(separator + 1), location);
    }
  }
  const auto found = scope.names.find(name);
  if (found != scope.names.end()) {
    const auto& binding = found->second;
    if (binding.imported) {
      scope.used_imports[*binding.imported] = true;
    }
    return binding.target;
  }
  if (current_ != 0 && scopes_.front().declarations.contains(name)) {
    // 入口声明保留宿主可见名称；合并 AST 不能令其他模块越过各自的 import 作用域。
    Error(location, "name '" + name + "' is not declared or imported by this module");
  }
  // 未绑定的未限定名字交由类型检查器按表达式/类型上下文诊断，避免模块绑定抢占其语义。
  return name;
}

void ModuleBinding::BindType(TypeName& type) {
  if (type.kind == TypeName::Kind::Inferred) {
    return;
  }
  for (auto& argument : type.arguments) {
    BindType(argument);
  }
  if (type.kind != TypeName::Kind::Named && type.kind != TypeName::Kind::Generic) {
    return;
  }
  if (const auto* parameter = FindTypeParameter(type.name)) {
    if (type.kind == TypeName::Kind::Generic) {
      Error(type.location, "generic parameter '" + type.name + "' does not accept type arguments");
      return;
    }
    type.kind = TypeName::Kind::Parameter;
    type.parameter = parameter->identity;
    return;
  }
  // 类型参数在其作用域内遮蔽同名导入前缀；参数没有可限定访问的成员类型。
  if (const auto separator = type.name.find('.');
      separator != std::string::npos &&
      (FindTypeParameter(std::string_view(type.name).substr(0, separator)) != nullptr)) {
    Error(type.location, "generic parameter '" + type.name.substr(0, separator) +
                             "' does not declare member types");
    return;
  }
  type.name = Resolve(type.name, type.location);
  if (type.name == kReactiveListTypeName) {
    type.kind = TypeName::Kind::ReactiveList;
  }
}

void ModuleBinding::BindExpression(Expression* expression) {
  if (expression == nullptr) {
    return;
  }
  if (expression->kind == Expression::Kind::Member &&
      expression->object->kind == Expression::Kind::Name && !IsLocal(expression->object->text)) {
    auto& scope = scopes_.at(current_);
    const auto& prefixes = scope.prefixes;
    const auto prefix = prefixes.find(expression->object->text);
    if (prefix != prefixes.end()) {
      scope.used_imports[prefix->second.imported] = true;
      expression->text =
          ExportedName(prefix->second.dependency, expression->text, expression->location);
      expression->kind = Expression::Kind::Name;
      expression->object.reset();
    }
  } else if (expression->kind == Expression::Kind::Name && !IsLocal(expression->text)) {
    if (scopes_.at(current_).prefixes.contains(expression->text)) {
      Error(expression->location, "an import prefix must be followed by an exported member");
    } else if (FindTypeParameter(expression->text) != nullptr) {
      // 上界只提供静态能力，不提供构造或静态成员；需要实例时显式传入工厂函数。
      Error(expression->location, "generic parameter '" + expression->text +
                                      "' is not a value; pass a function such as () => " +
                                      expression->text);
    } else {
      expression->text = Resolve(expression->text, expression->location);
    }
  }
  BindType(expression->type);
  for (auto& argument : expression->type_arguments) {
    BindType(argument);
  }
  const auto bind = [this](Expression* child) { BindExpression(child); };
  VisitExpressionParts(
      *expression, bind, [&](const auto& arguments) { VisitCallArgumentValues(arguments, bind); },
      [&](MatchArm& arm) {
        BindExpression(arm.pattern.get());
        BeginScope();
        if (arm.kind == MatchArm::Kind::Binding) {
          DeclareLocal(arm.binding);
        }
        BindExpression(arm.value.get());
        EndScope();
      });
  if (expression->function) {
    BindFunction(*expression->function, {});
  }
}

void ModuleBinding::BindScoped(Statement* statement) {
  BeginScope();
  BindStatement(statement);
  EndScope();
}

void ModuleBinding::BindStatement(Statement* statement) {
  if (statement == nullptr) {
    return;
  }
  const bool scope = statement->IntroducesScope();
  if (scope) {
    BeginScope();
  }
  BindType(statement->type);
  VisitStatementParts(
      *statement, [&](auto field) { BindExpression(((*statement).*field).get()); },
      [&](auto field) {
        auto* child = ((*statement).*field).get();
        if (field == &Statement::initializer) {
          BindStatement(child);
        } else {
          BindScoped(child);
        }
      },
      [&] { DeclareLocal(statement->name); },
      [&](Statement::Catch& clause) {
        BeginScope();
        if (!clause.name.empty()) {
          BindType(clause.type);
          DeclareLocal(clause.name);
        }
        BindStatement(clause.body.get());
        EndScope();
      },
      [&](Statement* child) { BindStatement(child); },
      [&](Statement::Case& branch) {
        BindExpression(branch.label.get());
        BindScoped(branch.body.get());
      });
  if (statement->kind == Statement::Kind::VariableDeclaration) {
    DeclareLocal(statement->name);
  }
  if (scope) {
    EndScope();
  }
}

void ModuleBinding::BindFunction(Function& function, const std::string& owner) {
  BeginTypeParameters(function.type_parameters, owner);
  BindAttributes(function.attributes);
  BeginScope();
  BindType(function.return_type);
  for (auto& parameter : function.parameters) {
    BindType(parameter.type);
    BindExpression(parameter.initializer.get());
    if (parameter.binding == Parameter::Binding::Local) {
      DeclareLocal(parameter.name);
    }
  }
  BindStatement(function.body.get());
  EndScope();
  EndTypeParameters();
}

void ModuleBinding::BindClass(Class& declaration, const std::string& owner) {
  BeginTypeParameters(declaration.type_parameters, owner);
  BindAttributes(declaration.attributes);
  if (declaration.base_class) {
    BindType(*declaration.base_class);
  }
  for (auto& interface : declaration.interfaces) {
    BindType(interface);
  }
  for (auto& field : declaration.fields) {
    BindAttributes(field.attributes);
    BindType(field.type);
    BindExpression(field.initializer.get());
  }
  for (auto& method : declaration.methods) {
    BindFunction(method, owner + '.' + method.name);
  }
  if (declaration.constructor) {
    BindFunction(*declaration.constructor, {});
  }
  EndTypeParameters();
}

void ModuleBinding::BindInterface(Interface& declaration, const std::string& owner) {
  BeginTypeParameters(declaration.type_parameters, owner);
  BindAttributes(declaration.attributes);
  for (auto& method : declaration.methods) {
    BindFunction(method, owner + '.' + method.name);
  }
  EndTypeParameters();
}

void ModuleBinding::BindProgram(Program& program) {
  for (auto& declaration : program.enums) {
    BindAttributes(declaration.attributes);
    for (auto& member : declaration.members) {
      BindAttributes(member.attributes);
    }
  }
  for (auto& selection : program.reflection) {
    const auto begin = diagnostics_.size();
    ForEachReflectionType(selection, [&](TypeName& type) {
      type.SetSourceId(current_);
      BindType(type);
    });
    for (auto& diagnostic : std::span(diagnostics_).subspan(begin)) {
      diagnostic.location = selection.location;
      diagnostic.source_path = selection.source_path;
    }
  }
  const auto target = [&](const auto& declaration) -> std::string {
    return scopes_.at(current_).declarations.at(declaration.name).target;
  };
  const auto rename = [&](auto& declaration) -> void {
    declaration.name = target(declaration);
    if constexpr (requires { declaration.type_parameters; }) {
      program.origins.at(declaration.name).type_parameters = declaration.type_parameters;
    }
  };
  for (auto& function : program.functions) {
    BindFunction(function, target(function));
    rename(function);
  }
  for (auto& declaration : program.classes) {
    BindClass(declaration, target(declaration));
    rename(declaration);
  }
  for (auto& declaration : program.enums) {
    rename(declaration);
  }
  for (auto& declaration : program.interfaces) {
    BindInterface(declaration, target(declaration));
    rename(declaration);
  }
  for (auto& alias : program.aliases) {
    BeginTypeParameters(alias.type_parameters, target(alias));
    BindType(alias.target);
    EndTypeParameters();
    rename(alias);
  }
  for (auto& global : program.globals) {
    BindType(global.type);
    BindExpression(global.initializer.get());
    rename(global);
  }
}

void ModuleBinding::BindAttributes(std::span<Attribute> attributes) {
  for (auto& attribute : attributes) {
    BindType(attribute.type);
    for (auto& argument : attribute.arguments) {
      BindExpression(argument.value.get());
    }
  }
}

ParseResult ModuleBinding::Run() {
  CollectDeclarations();
  if (diagnostics_.empty()) {
    BindImports();
  }
  Program combined;
  const auto can_bind = diagnostics_.empty();
  const auto total = static_cast<std::size_t>(std::ranges::count_if(
      sources_, [](const SourceFile& source) { return IsFileModule(source.path); }));
  std::size_t completed = 0;
  for (auto& module : modules_) {
    const auto started = std::chrono::steady_clock::now();
    combined.import_sources.push_back(std::move(module.dependencies));
    // 声明与导入表已经建立；函数体中的未知名字不能阻止后续依赖绑定其声明身份。
    if (can_bind) {
      BindProgram(module.program);
      const auto& used = scopes_[current_].used_imports;
      for (std::size_t index = 0; index < used.size(); ++index) {
        if (!used[index]) {
          combined.unused_imports.push_back(std::move(module.program.imports[index]));
        }
      }
    }
    module.program.imports.clear();
    AppendProgram(combined, std::move(module.program));
    const auto& path = sources_[current_].path;
    if (progress_ && IsFileModule(path)) {
      progress_({
          .kind = SourceProgressKind::File,
          .path = path,
          .completed = ++completed,
          .total = total,
          .elapsed = module.elapsed + (std::chrono::steady_clock::now() - started),
      });
    }
    ++current_;
  }
  if (progress_) {
    progress_(
        {.kind = SourceProgressKind::Loading, .path = {}, .completed = completed, .total = total});
  }
  combined.sources = std::move(sources_);
  return {.program = std::move(combined), .diagnostics = std::move(diagnostics_)};
}

Diagnostics ModuleBinding::BindStandard(Program& program) {
  for (auto& declaration : program.classes) {
    BindClass(declaration, declaration.name);
  }
  return std::move(diagnostics_);
}

}  // namespace

ParseResult BindModules(std::vector<SourceModule> modules,
                        std::vector<SourceFile> sources,
                        const SourceProgressCallback& progress) {
  return ModuleBinding(std::move(modules), std::move(sources), progress).Run();
}

Diagnostics BindStandardDeclarations(Program& program, SourceFile source) {
  std::vector<SourceModule> modules(1);
  std::vector<SourceFile> sources;
  sources.push_back(std::move(source));
  return ModuleBinding(std::move(modules), std::move(sources)).BindStandard(program);
}

}  // namespace vela::frontend
