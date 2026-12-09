#include "compiler/ir/preparation.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "base/declaration.h"
#include "base/native_program_mode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/declaration_ids.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/parser.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_checker.h"
#include "compiler/ir/declaration_bindings.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/lowerer.h"
#include "compiler/ir/optimizer.h"

namespace vela::ir {
namespace {

void BindTypeDependencies(Program& program,
                          const frontend::SemanticModel& model,
                          const DeclarationBindings& bindings) {
  using Kind = frontend::TypeDescriptor::Kind;
  absl::flat_hash_map<std::string, std::vector<DeclarationId>> cache;
  const auto collect =
      [&](const auto& self,
          const frontend::TypeDescriptor& type) -> const std::vector<DeclarationId>& {
    const auto key = frontend::NonNullableTypeName(type);
    if (const auto found = cache.find(key); found != cache.end()) {
      return found->second;
    }
    std::vector<DeclarationId> result;
    const auto append = [&](const auto& child) {
      const auto& dependencies = self(self, child);
      result.insert(result.end(), dependencies.begin(), dependencies.end());
    };
    switch (type.kind) {
      case Kind::Class:
      case Kind::Enum:
      case Kind::Interface: {
        const auto nominal = bindings.nominals.find(key);
        // $Cell 等 lowering 内部类型只属于函数版本，不请求源码模板。
        if (nominal != bindings.nominals.end()) {
          result.push_back(nominal->second);
        }
        break;
      }
      case Kind::Array:
      case Kind::ReactiveList:
        append(model.array_elements.at(key));
        break;
      case Kind::Function: {
        const auto& signature = model.function_types.at(key);
        append(signature.return_type);
        for (const auto& parameter : signature.parameters) {
          append(parameter.type);
        }
        break;
      }
      case Kind::ReactiveRead:
      case Kind::Future:
      case Kind::Completer:
      case Kind::Set:
      case Kind::Map:
        for (const auto& argument : model.generic_arguments.at(key)) {
          append(argument);
        }
        break;
      default:
        break;
    }
    return cache.emplace(key, std::move(result)).first->second;
  };
  for (auto& function : program.functions) {
    absl::flat_hash_set<DeclarationId> dependencies;
    const auto append = [&](const auto& type) {
      const auto& types = collect(collect, type);
      dependencies.insert(types.begin(), types.end());
    };
    append(function.return_type);
    for (const auto& type : function.value_types) {
      append(type);
    }
    function.type_dependencies.assign(dependencies.begin(), dependencies.end());
    std::ranges::sort(function.type_dependencies, {}, &DeclarationId::value);
  }
}

DeclarationId TopLevelDeclaration(const DeclarationBindings& bindings,
                                  const frontend::DeclarationOrigin& origin,
                                  const std::string& name) {
  if (origin.kind == DeclarationKind::Function) {
    return bindings.named_functions.at(name);
  }
  if (origin.kind == DeclarationKind::Global) {
    return bindings.globals.at(name);
  }
  return bindings.nominals.at(name);
}

void DescribeDeclarations(Program& program,
                          const frontend::Program& source,
                          const DeclarationBindings& bindings,
                          std::span<const frontend::DeclarationRecord> records) {
  absl::flat_hash_map<DeclarationId, std::vector<std::string>> type_parameters;
  absl::flat_hash_map<DeclarationId, std::string> signatures;
  absl::flat_hash_map<std::tuple<DeclarationId, DeclarationKind, std::string_view>,
                      const frontend::DeclarationOrigin::Member*>
      member_contracts;
  absl::flat_hash_map<DeclarationId, std::vector<std::string>> enum_members;
  for (const auto& enumeration : source.enums) {
    auto& members = enum_members.try_emplace(bindings.nominals.at(enumeration.name)).first->second;
    for (const auto& member : enumeration.members) {
      members.push_back(member.name);
    }
  }
  for (const auto& [name, origin] : source.origins) {
    if (!origin.arguments.empty()) {
      continue;
    }
    const auto identity = TopLevelDeclaration(bindings, origin, name);
    type_parameters.emplace(
        identity, frontend::DescribeTypeParameterContracts(origin.type_parameters, source.origins));
    if (origin.generic_signature) {
      signatures.emplace(identity, *origin.generic_signature);
    }
    for (const auto& member : origin.members) {
      member_contracts.emplace(std::tuple(identity, member.kind, std::string_view(member.name)),
                               &member);
    }
  }
  for (std::size_t index = 0; index < records.size(); ++index) {
    const auto& record = records[index];
    if (record.retired) {
      continue;
    }
    const DeclarationId identity{static_cast<std::uint64_t>(index)};
    auto parameters = type_parameters.find(identity);
    const auto contract =
        member_contracts.find({record.key.owner, record.key.kind, record.key.name});
    if (record.key.arguments.empty() && contract != member_contracts.end()) {
      parameters = type_parameters.emplace(identity, contract->second->type_parameters).first;
      if (const auto& signature = contract->second->generic_signature) {
        signatures.emplace(identity, *signature);
      }
    }
    const auto signature = signatures.find(identity);
    const auto members = enum_members.find(identity);
    program.declarations.push_back({
        .identity = identity,
        .owner = record.key.owner,
        .kind = record.key.kind,
        .name = record.key.name,
        .type_parameters =
            parameters == type_parameters.end() ? std::vector<std::string>{} : parameters->second,
        .enum_members =
            members == enum_members.end() ? std::vector<std::string>{} : members->second,
        .generic_signature = signature == signatures.end() ? std::string() : signature->second,
        .definition = record.definition,
    });
  }
}

void BindGlobalIdentities(Program& program,
                          const frontend::Program& source,
                          const DeclarationBindings& bindings,
                          std::span<const frontend::DeclarationRecord> records) {
  program.global_declarations.resize(program.global_initializers.size());
  program.global_flags.resize(program.global_initializers.size());
  absl::flat_hash_map<DeclarationId, std::size_t> global_slots;
  for (std::size_t index = 0; index < program.global_initializers.size(); ++index) {
    const auto function = program.global_initializers.at(index);
    const auto initializer = program.functions.at(function).identity.declaration;
    const auto declaration = records[static_cast<std::size_t>(initializer.value)].key.owner;
    program.global_declarations.at(index) = declaration;
    global_slots.emplace(declaration, index);
  }
  for (const auto& global : source.globals) {
    auto& flags = program.global_flags.at(global_slots.at(bindings.globals.at(global.name)));
    if (global.binding == frontend::BindingKind::Constant) {
      flags |= static_cast<std::uint32_t>(GlobalFlag::Constant);
    }
    if (global.reactivity == frontend::Reactivity::Signal) {
      flags |= static_cast<std::uint32_t>(GlobalFlag::Signal);
    } else if (global.reactivity == frontend::Reactivity::Computed) {
      flags |= static_cast<std::uint32_t>(GlobalFlag::Computed);
    }
    if (global.export_kind == frontend::ExportKind::Local) {
      flags |= static_cast<std::uint32_t>(GlobalFlag::ModuleLocal);
    }
  }
  for (const auto& owner : source.classes) {
    for (const auto& field : owner.fields) {
      if (field.storage != frontend::MemberStorage::Static) {
        continue;
      }
      const auto identity =
          bindings.globals.at(QualifiedMemberKey({.owner = owner.name, .name = field.name}));
      auto& flags = program.global_flags.at(global_slots.at(identity));
      if (field.binding == frontend::BindingKind::Constant) {
        flags |= static_cast<std::uint32_t>(GlobalFlag::Constant);
      }
      if (field.visibility == frontend::Visibility::Private) {
        flags |= static_cast<std::uint32_t>(GlobalFlag::Private);
      }
    }
  }
}

}  // namespace

static LoweringResult LowerProgram(const frontend::Program& source,
                                   const frontend::SemanticModel& model,
                                   const PreparationOptions& options) {
  frontend::DeclarationIds local_identities;
  auto& identities = options.declarations == nullptr ? local_identities : *options.declarations;
  const auto declarations = BindDeclarations(source, model, identities, options.revision);
  auto lowered =
      Lowerer(source, model, declarations, options.native_mode, options.array_reductions).Lower();
  if (!lowered.Succeeded()) {
    return lowered;
  }
  auto& program = lowered.program;
  program.source_paths.reserve(source.sources.size());
  program.source_texts.reserve(source.sources.size());
  for (const auto& file : source.sources) {
    program.source_paths.push_back(file.path);
    program.source_texts.emplace_back(file.text);
  }
  program.revision = declarations.revision;
  const auto records = identities.records();
  DescribeDeclarations(program, source, declarations, records);
  BindGlobalIdentities(program, source, declarations, records);
  program.interface_declarations.resize(program.layouts.interfaces.size());
  for (const auto& interface : source.interfaces) {
    program.interface_declarations.at(model.interfaces.at(interface.name).index) =
        declarations.nominals.at(interface.name);
  }
  if (options.native_mode == NativeProgramMode::Reloadable) {
    BindTypeDependencies(program, model, declarations);
  }
  return lowered;
}

LoweringResult PrepareProgram(const frontend::Program& source,
                              const frontend::SemanticModel& model,
                              const PreparationOptions& options) {
  auto lowered = LowerProgram(source, model, options);
  if (!lowered.Succeeded() || options.optimization == PreparationOptimization::Disabled) {
    return lowered;
  }
  auto& program = lowered.program;
  for (auto& function : program.functions) {
    if (function.native_symbol.empty()) {
      Optimize(function, program.functions);
    }
  }
  return lowered;
}

LoweringResult PrepareParsed(frontend::ParseResult parsed,
                             frontend::DiagnosticOptions options,
                             const PreparationOptions& preparation) {
  if (!parsed.diagnostics.empty()) {
    return {.program = {}, .diagnostics = std::move(parsed.diagnostics)};
  }
  auto checked = frontend::TypeChecker(options).Check(parsed.program);
  if (!checked.Succeeded()) {
    return {.program = {}, .diagnostics = std::move(checked.diagnostics)};
  }
  auto lowered = PrepareProgram(parsed.program, checked.model, preparation);
  for (auto& diagnostic : checked.diagnostics) {
    lowered.diagnostics.push_back(std::move(diagnostic));
  }
  return lowered;
}

}  // namespace vela::ir
