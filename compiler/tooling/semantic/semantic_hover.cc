#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/tooling/semantic/semantic_index.h"

#include <cstddef>
#include <optional>
#include <string>
#include <utility>

#include "compiler/tooling/source_text.h"

namespace vela::tooling {

std::string SemanticIndex::HoverSignature(const Completion& completion,
                                          const std::string& owner,
                                          Symbol::Role role,
                                          frontend::Reactivity reactivity) {
  auto signature = completion.label;
  if (reactivity != frontend::Reactivity::None) {
    return std::string(frontend::ReactivityKeyword(reactivity)) + ' ' +
           (owner.empty() ? "" : owner + '.') + signature + ": " + completion.detail;
  }
  switch (completion.kind) {
    case CompletionKind::Function:
      signature = "func " + signature + completion.detail;
      break;
    case CompletionKind::Method:
      signature = "(method) " + owner + '.' + signature + completion.detail;
      break;
    case CompletionKind::Class:
    case CompletionKind::Struct:
      signature = completion.detail;
      break;
    case CompletionKind::Interface:
      signature = completion.detail.starts_with("interface ") ? completion.detail
                                                              : completion.detail + ' ' + signature;
      break;
    case CompletionKind::Enum:
      signature = completion.detail + ' ' + signature;
      break;
    case CompletionKind::Type:
      if (role == Symbol::Role::TypeParameter || completion.detail.starts_with("type ")) {
        signature = completion.detail;
      } else {
        signature =
            "type " + signature + (completion.detail == signature ? "" : " = " + completion.detail);
      }
      break;
    case CompletionKind::Constant:
      signature = "const " + signature + ": " + completion.detail;
      break;
    case CompletionKind::EnumMember:
      signature = "(enum member) " + completion.detail;
      break;
    case CompletionKind::Field:
    case CompletionKind::Property:
      signature = "(property) " + owner + '.' + signature + ": " + completion.detail;
      break;
    default:
      signature = (role == Symbol::Role::Parameter ? "(parameter) " : "") + signature + ": " +
                  completion.detail;
      break;
  }
  return signature;
}

const frontend::FunctionDescriptor* SemanticIndex::FindHoverMethodParameters(
    Key key,
    const frontend::Expression* expression) const {
  if (expression != nullptr) {
    if (const auto* signature = FindMemberValueParameters(*expression)) {
      return signature;
    }
  }
  const auto call = calls_.find(key);
  return call == calls_.end() ? nullptr : FindCallParameters(key, call->second);
}

std::optional<Hover> SemanticIndex::FindHover(std::size_t offset, PositionEncoding encoding) const {
  const auto* token = QueryToken(offset);
  if (token == nullptr) {
    return std::nullopt;
  }
  Completion completion;
  std::string owner;
  auto role = Symbol::Role::Ordinary;
  auto reactivity = frontend::Reactivity::None;
  const Key key{0, token->offset};
  const auto symbol = references_.find(key);
  if (symbol != references_.end()) {
    const auto& reference = symbol->second;
    const auto& declaration = symbols_[reference.symbol];
    completion = declaration.completion;
    owner = declaration.owner;
    role = declaration.role;
    reactivity = declaration.reactivity;
    const auto kind = completion.kind;
    if (kind == CompletionKind::Method) {
      if (const auto* signature = FindHoverMethodParameters(key, reference.expression)) {
        completion.detail = DisplaySignature(*signature);
      }
    }
    if (reference.expression != nullptr &&
        (kind == CompletionKind::Variable || kind == CompletionKind::Constant ||
         kind == CompletionKind::Field || kind == CompletionKind::Property)) {
      const auto& types = FactsFor(*reference.expression).expression_types;
      const auto type = types.find(reference.expression);
      if (type != types.end() && type->second.kind != frontend::TypeDescriptor::Kind::Invalid) {
        completion.detail = DisplayType(type->second);
      }
    }
  } else if (const auto builtin = BuiltinCompletion(*token)) {
    completion = *builtin;
  } else {
    return std::nullopt;
  }
  if (const auto receiver = receivers_.find(key); receiver != receivers_.end()) {
    owner = DisplayType(receiver->second.type);
  }
  const auto& source = sources_.front();
  return Hover{
      .signature = HoverSignature(completion, owner, role, reactivity),
      .documentation = std::move(completion.documentation),
      .range = source.lines.RangeAt(source.text, token->offset, token->length, encoding),
  };
}

}  // namespace vela::tooling
