#include "compiler/frontend/generics/specialization.h"
#include "compiler/frontend/syntax/names.h"

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <utility>

#include "base/declaration.h"
#include "compiler/frontend/modules/declaration_ids.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"

namespace vela::frontend {

void Specializer::DescribeParameters(DeclarationOrigin& origin,
                                     std::span<const TypeParameter> parameters) {
  origin.type_parameters.assign(parameters.begin(), parameters.end());
  for (auto& parameter : origin.type_parameters) {
    if (parameter.bound) {
      parameter.bound = ExpandAlias(std::move(*parameter.bound));
    }
  }
}

std::optional<std::string> Specializer::DescribeFunctionContract(
    const Function& function,
    const std::string& owner,
    std::optional<std::size_t> member) {
  TypeName signature{
      .name = {},
      .location = function.location,
      .kind = TypeName::Kind::Function,
      .arguments = {},
      .parameter = {},
  };
  for (const auto& parameter : function.parameters) {
    signature.arguments.push_back(parameter.type);
  }
  signature.arguments.push_back(function.return_type);
  auto parameter_owner = function.type_parameters.empty()
                             ? std::string()
                             : function.type_parameters.front().identity.owner;
  std::string defaults = "|defaults:";
  for (const auto& parameter : function.parameters) {
    defaults += parameter.initializer ? '1' : '0';
  }
  if (function.HasInferredDefaults()) {
    deferred_signatures_.push_back({
        .owner = owner,
        .member = member,
        .type = std::move(signature),
        .parameter_owner = std::move(parameter_owner),
        .defaults = std::move(defaults),
    });
    return std::nullopt;
  }
  return FormatFunctionContract(std::move(signature), parameter_owner, defaults);
}

std::string Specializer::FormatFunctionContract(TypeName signature,
                                                const std::string& parameter_owner,
                                                const std::string& defaults) {
  return DescribeTypeContract(ExpandAlias(std::move(signature)), parameter_owner,
                              program_.origins) +
         defaults;
}

void Specializer::CompleteSignatures(const SemanticModel& model) {
  for (auto& signature : deferred_signatures_) {
    for (auto& type : signature.type.arguments) {
      type = model.DeclarationType(type);
    }
    auto& origin = program_.origins.at(signature.owner);
    origin.SignatureFor(signature.member) = FormatFunctionContract(
        std::move(signature.type), signature.parameter_owner, signature.defaults);
  }
  deferred_signatures_.clear();
}

DeclarationOrigin::Member Specializer::DescribeMethod(const Function& method,
                                                      DeclarationKind kind,
                                                      const std::string& owner,
                                                      std::size_t member) {
  DeclarationOrigin parameters;
  DescribeParameters(parameters, method.type_parameters);
  return {
      .kind = kind,
      .name = method.name,
      .has_initializer = false,
      .type_parameters =
          DescribeTypeParameterContracts(parameters.type_parameters, program_.origins),
      .generic_signature = method.type_parameters.empty() && kind != DeclarationKind::Selector
                               ? std::string()
                               : DescribeFunctionContract(method, owner, member),
  };
}

void Specializer::DescribeClassTemplate(const Class& owner) {
  auto& description = program_.origins.at(owner.name);
  DescribeParameters(description, owner.type_parameters);
  auto& members = description.members;
  members.clear();
  members.push_back({
      .kind = DeclarationKind::Constructor,
      .name = std::string(kConstructorName),
      .type_parameters = {},
      .generic_signature = std::string(),
  });
  for (const auto& field : owner.fields) {
    std::string reactive_signature;
    if (field.reactivity != Reactivity::None) {
      reactive_signature = field.reactivity == Reactivity::Signal ? kSignalName : kComputedName;
    }
    members.push_back({
        .kind = field.storage == MemberStorage::Static ? DeclarationKind::StaticField
                                                       : DeclarationKind::Field,
        .name = field.name,
        .has_initializer = field.initializer != nullptr,
        .type_parameters = {},
        .generic_signature = std::move(reactive_signature),
    });
  }
  for (const auto& method : owner.methods) {
    auto kind = DeclarationKind::Method;
    if (method.is_getter) {
      kind = DeclarationKind::Getter;
    } else if (method.is_setter) {
      kind = DeclarationKind::Setter;
    } else if (method.storage == MemberStorage::Static) {
      kind = DeclarationKind::StaticMethod;
    }
    members.push_back(DescribeMethod(method, kind, owner.name, members.size()));
  }
  for (const auto& method : owner.method_templates) {
    members.push_back(DescribeMethod(method,
                                     method.storage == MemberStorage::Static
                                         ? DeclarationKind::StaticMethod
                                         : DeclarationKind::Method,
                                     owner.name, members.size()));
  }
}

void Specializer::DescribeInterfaceTemplate(const Interface& owner) {
  auto& description = program_.origins.at(owner.name);
  DescribeParameters(description, owner.type_parameters);
  auto& members = description.members;
  members.clear();
  for (const auto& method : owner.methods) {
    members.push_back(
        DescribeMethod(method, DeclarationKind::Selector, owner.name, members.size()));
  }
  for (const auto& method : owner.method_templates) {
    members.push_back(
        DescribeMethod(method, DeclarationKind::Selector, owner.name, members.size()));
  }
}

}  // namespace vela::frontend
