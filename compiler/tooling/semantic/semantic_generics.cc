#include "compiler/tooling/semantic/semantic_index.h"

#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_set.h>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/tooling/parameter_list.h"

namespace vela::tooling {

const frontend::NodeFacts& SemanticIndex::Facts() const {
  return phase_ == IndexPhase::Definitions ? model_.definitions : model_;
}

const frontend::NodeFacts& SemanticIndex::FactsFor(const frontend::Expression& expression) const {
  const auto& definitions = model_.definitions;
  return definitions.expression_types.contains(&expression) ||
                 definitions.bindings.contains(&expression)
             ? definitions
             : model_;
}

frontend::TypeDescriptor SemanticIndex::Capability(frontend::TypeDescriptor type) const {
  absl::flat_hash_set<frontend::TypeParameterId> visited;
  while (type.kind == frontend::TypeDescriptor::Kind::Parameter) {
    const auto& identity = type.parameter->identity;
    const auto bound = model_.parameter_bounds.find(identity);
    if (bound == model_.parameter_bounds.end() || !visited.insert(identity).second) {
      return {};
    }
    const bool known_non_null = type.known_non_null;
    const bool nullable = type.nullable || (bound->second.nullable && !type.known_non_null);
    type = bound->second;
    if (known_non_null && type.kind == frontend::TypeDescriptor::Kind::Parameter) {
      type.known_non_null = true;
    }
    if (nullable && !type.nullable) {
      type = frontend::MakeNullableType(type);
    } else if (!nullable && type.nullable) {
      type.name = frontend::NonNullableTypeName(type);
      type.nullable = false;
    }
  }
  return type;
}

std::vector<std::string_view> SemanticIndex::MemberOwners(
    const frontend::TypeDescriptor& type) const {
  std::vector<std::string_view> owners;
  absl::flat_hash_set<std::string_view> visited;
  auto name = type.name;
  while (visited.insert(name).second) {
    owners.push_back(name);
    const auto owner = model_.classes.find(name);
    if (owner == model_.classes.end()) {
      break;
    }
    const auto& parent = owner->second.base_class;
    if (!parent) {
      break;
    }
    name = *parent;
  }
  return owners;
}

std::string SemanticIndex::DisplayType(frontend::TypeDescriptor type) const {
  return tooling::DisplayType(model_, std::move(type));
}

std::string DisplayType(const frontend::SemanticModel& model, frontend::TypeDescriptor type) {
  using Kind = frontend::TypeDescriptor::Kind;
  if (type.kind == Kind::Parameter) {
    return type.parameter->name + (type.nullable ? "?" : "");
  }
  if (type.nullable) {
    type.name = frontend::NonNullableTypeName(type);
    type.nullable = false;
    return (type.kind == Kind::Function ? "(" + DisplayType(model, type) + ")"
                                        : DisplayType(model, type)) +
           '?';
  }
  if (const auto application = model.type_applications.find(type.name);
      application != model.type_applications.end()) {
    return DisplaySymbolName(application->second.ToString());
  }
  if (const auto element = model.array_elements.find(type.name);
      element != model.array_elements.end()) {
    const auto payload = DisplayType(model, element->second);
    return type.kind == Kind::ReactiveList ? "Reactive.list<" + payload + '>' : payload + "[]";
  }
  if (const auto function = model.function_types.find(type.name);
      function != model.function_types.end()) {
    std::string text = "(";
    for (const auto& parameter : function->second.parameters) {
      text += (text.size() == 1 ? "" : ", ") + DisplayType(model, parameter.type);
    }
    return text + ") => " + DisplayType(model, function->second.return_type);
  }
  if (const auto application = model.generic_arguments.find(type.name);
      application != model.generic_arguments.end()) {
    const auto& arguments = application->second;
    switch (type.kind) {
      case Kind::Future:
        return "Future<" + DisplayType(model, arguments.front()) + '>';
      case Kind::Completer:
        return "Completer<" + DisplayType(model, arguments.front()) + '>';
      case Kind::Set:
        return "Set<" + DisplayType(model, arguments.front()) + '>';
      case Kind::Map:
        return "Map<" + DisplayType(model, arguments.front()) + ", " +
               DisplayType(model, arguments.back()) + '>';
      default:
        break;
    }
  }
  return DisplaySymbolName(type.name);
}

void SemanticIndex::MarkTypeParameters(std::span<const frontend::TypeParameter> parameters) {
  for (const auto& parameter : parameters) {
    const auto detail =
        "type parameter " + parameter.name +
        (parameter.bound ? " extends " + DisplaySymbolName(parameter.bound->ToString()) : "");
    const auto symbol = AddSymbol(parameter.location, CompletionKind::Type, detail);
    symbols_[symbol].role = Symbol::Role::TypeParameter;
    type_parameter_symbols_.insert_or_assign(parameter.identity, symbol);
    const auto key = KeyAt(parameter.location);
    references_.insert_or_assign(key, Reference{.symbol = symbol});
  }
  for (const auto& parameter : parameters) {
    if (parameter.bound) {
      VisitType(*parameter.bound);
    }
  }
}

std::string SemanticIndex::DisplaySignature(const frontend::FunctionDescriptor& signature) const {
  ParameterList parameters;
  for (const auto& parameter : signature.parameters) {
    parameters.Add(parameter.name, DisplayType(parameter.type),
                   {
                       .rest = parameter.rest,
                       .optional = signature.optional_parameters.contains(parameter.name),
                       .default_value = {},
                   });
  }
  return parameters.ToString() + ": " + DisplayType(signature.return_type);
}

void SemanticIndex::VisitDefinitions(const Scope& root) {
  const auto previous = phase_;
  phase_ = IndexPhase::Definitions;
  const auto& templates = program_.templates;
  for (const auto& function : templates.functions) {
    VisitFunction(function, root);
  }
  for (const auto& declaration : templates.classes) {
    VisitClass(declaration, root);
  }
  for (const auto& declaration : templates.interfaces) {
    VisitInterface(declaration, root);
  }
  for (const auto& alias : templates.aliases) {
    MarkTypeParameters(alias.type_parameters);
    VisitType(alias.target);
  }
  phase_ = previous;
}

}  // namespace vela::tooling
