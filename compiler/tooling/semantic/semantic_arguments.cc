#include "compiler/tooling/semantic/semantic_index.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/node_hash_map.h>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/parser.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/tooling/parameter_list.h"
#include "compiler/tooling/semantic/semantic_syntax.h"

namespace vela::tooling {
namespace {

using frontend::Token;
using frontend::TokenKind;
using frontend::TokenRole;
enum class ArgumentContext : std::uint8_t { Call, Attribute };

std::optional<TokenKind> ArgumentClosing(const Token& token) {
  switch (token.kind) {
    case TokenKind::Less:
      return token.role == TokenRole::TypeDelimiter ? std::optional(TokenKind::Greater)
                                                    : std::nullopt;
    case TokenKind::StringHead:
      return TokenKind::StringTail;
    default:
      return ClosingDelimiter(token.kind);
  }
}

std::optional<std::size_t> CalleeToken(const std::vector<Token>& tokens, std::size_t opening) {
  if (opening == 0) {
    return std::nullopt;
  }
  auto index = opening - 1;
  const auto& previous = tokens[index];
  if (previous.kind == TokenKind::Greater && previous.role == TokenRole::TypeDelimiter) {
    std::size_t depth = 1;
    while (index > 0 && depth != 0) {
      const auto& token = tokens[--index];
      if (token.role == TokenRole::TypeDelimiter) {
        if (token.kind == TokenKind::Greater) {
          ++depth;
        } else if (token.kind == TokenKind::Less) {
          --depth;
        }
      }
    }
    if (depth != 0 || index == 0) {
      return std::nullopt;
    }
    --index;
  }
  const auto kind = tokens[index].kind;
  return IsNameLikeToken(kind) ? std::optional(index) : std::nullopt;
}

bool IsArgumentBoundary(TokenKind kind) {
  return kind == TokenKind::Comma || kind == TokenKind::RightParen ||
         kind == TokenKind::RightBracket || kind == TokenKind::RightBrace ||
         kind == TokenKind::Semicolon || kind == TokenKind::EndOfFile;
}

const Token& ArgumentEnd(std::span<const Token> arguments) {
  std::vector<TokenKind> closing;
  for (const auto& token : arguments) {
    if (closing.empty() && token.kind != TokenKind::Comma && IsArgumentBoundary(token.kind)) {
      return token;
    }
    TrackDelimiter(closing, token.kind, ArgumentClosing(token));
  }
  return arguments.back();
}

std::string ArgumentSource(const frontend::SourceSnapshot& snapshot,
                           std::span<const Token> arguments,
                           const Token& opening,
                           std::size_t offset,
                           ArgumentContext context) {
  const auto source = std::string_view(snapshot.text);
  const auto& tokens = snapshot.tokens;
  const auto& end = ArgumentEnd(arguments);
  const auto suffix = end.offset + (end.kind == TokenKind::RightParen ? end.length : 0);
  const auto begin = opening.offset + opening.length;
  std::string text(source.substr(0, begin));
  for (const auto character : source.substr(begin, offset - begin)) {
    text += character == '\n' ? '\n' : ' ';
  }
  text += kCompletionMarker;
  text += context == ArgumentContext::Attribute ? ": null)" : ")";
  if (end.kind == TokenKind::RightBrace) {
    text += ';';
  }
  text += source.substr(suffix);
  // 实参尚未输入时也构造调用或特性的 AST；实参错误不应阻止展示声明契约。
  std::vector<TokenKind> closing;
  for (const auto& token : tokens) {
    if (token.offset < begin) {
      TrackDelimiter(closing, token.kind, ArgumentClosing(token));
    }
  }
  TrackDelimiter(closing, TokenKind::RightParen, std::nullopt);
  for (const auto& token : tokens) {
    if (token.offset >= suffix) {
      TrackDelimiter(closing, token.kind, ArgumentClosing(token));
    }
  }
  AppendClosingDelimiters(text, closing, CompletionBrace::TerminateStatement);
  return text;
}

std::optional<std::vector<std::size_t>> ArgumentOpenings(const std::vector<Token>& tokens,
                                                         std::size_t offset) {
  std::vector<std::size_t> opening;
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    const auto& token = tokens[index];
    if (token.offset >= offset) {
      break;
    }
    if (ArgumentClosing(token)) {
      opening.push_back(index);
    } else if (!opening.empty() && ArgumentClosing(tokens[opening.back()]) == token.kind) {
      opening.pop_back();
    }
  }
  return opening;
}

std::string ArgumentName(std::span<const Token> argument) {
  if (argument.size() > 1 && argument.front().kind == TokenKind::Identifier &&
      argument[1].kind == TokenKind::Colon) {
    return argument.front().lexeme;
  }
  return {};
}

bool IsArgumentNameSlot(std::span<const Token> argument, std::size_t offset) {
  if (argument.empty() || argument.front().offset >= offset) {
    return true;
  }
  const auto& token = argument.front();
  return token.kind == TokenKind::Identifier && offset <= token.offset + token.length;
}

void SetArgumentPrefix(ArgumentCompletionQuery& query,
                       std::span<const Token> argument,
                       std::size_t offset) {
  if (argument.empty()) {
    return;
  }
  const auto& first = argument.front();
  query.prefix = first.offset < offset ? first.lexeme.substr(0, offset - first.offset) : "";
  query.has_colon = !ArgumentName(argument).empty();
}

std::optional<ArgumentCompletionQuery> ReadArgumentSlots(std::span<const Token> arguments,
                                                         std::size_t offset) {
  ArgumentCompletionQuery query{
      .source = {},
      .prefix = {},
      .supplied_names = {},
  };
  std::vector<TokenKind> closing;
  std::size_t argument_start = 0;
  bool selected = false;
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    const auto& token = arguments[index];
    const auto boundary = IsArgumentBoundary(token.kind);
    if (closing.empty() && boundary) {
      const auto argument = arguments.subspan(argument_start, index - argument_start);
      auto name = ArgumentName(argument);
      if (!selected && token.offset >= offset) {
        if (!IsArgumentNameSlot(argument, offset)) {
          return std::nullopt;
        }
        SetArgumentPrefix(query, argument, offset);
        selected = true;
      } else if (!name.empty()) {
        query.supplied_names.insert(std::move(name));
      } else if (!selected && !argument.empty()) {
        ++query.positional_arguments;
      }
      if (token.kind != TokenKind::Comma) {
        break;
      }
      argument_start = index + 1;
    } else {
      TrackDelimiter(closing, token.kind, ArgumentClosing(token));
    }
  }
  return selected ? std::optional(std::move(query)) : std::nullopt;
}

struct ArgumentDetail final {
  std::string type;
  std::string_view default_value;
};

template <typename Parameter, typename Describe, typename Add>
void VisitArgumentParameters(const ArgumentCompletionQuery& query,
                             std::span<const Parameter> parameters,
                             const Describe& describe,
                             const Add& add) {
  if (query.positional_arguments >= parameters.size()) {
    return;
  }
  for (const auto& parameter : parameters.subspan(query.positional_arguments)) {
    const auto& name = parameter.name;
    if (!name.starts_with(query.prefix) || query.supplied_names.contains(name)) {
      continue;
    }
    if (const auto detail = describe(parameter)) {
      add(name, FormatParameter(name, detail->type, {.default_value = detail->default_value}));
    }
  }
}

Completion NamedArgumentCompletion(const ArgumentCompletionQuery& query,
                                   const std::string& name,
                                   std::string detail) {
  return {
      .label = name + ':',
      .detail = std::move(detail),
      .kind = CompletionKind::Field,
      .insert_text = name + (query.has_colon ? "" : ": "),
      .documentation = {},
  };
}

}  // namespace

std::optional<ArgumentCompletionQuery> PrepareArgumentCompletion(
    const frontend::SourceSnapshot& snapshot,
    std::size_t offset) {
  // 快照已保留 parser 的泛型标记，比较运算中的逗号不能误作类型实参。
  const auto& tokens = snapshot.tokens;
  const auto opening = ArgumentOpenings(tokens, offset);
  if (!opening || opening->empty()) {
    return std::nullopt;
  }
  const auto start = opening->back();
  const auto& open = tokens[start];
  if (open.kind != TokenKind::LeftParen) {
    return std::nullopt;
  }
  const auto callee = CalleeToken(tokens, start);
  if (!callee) {
    return std::nullopt;
  }
  auto query = ReadArgumentSlots(std::span(tokens).subspan(start + 1), offset);
  if (query) {
    const auto context = opening->size() > 1 && tokens[opening->at(opening->size() - 2)].role ==
                                                    TokenRole::AttributeDelimiter
                             ? ArgumentContext::Attribute
                             : ArgumentContext::Call;
    query->source =
        ArgumentSource(snapshot, std::span(tokens).subspan(start + 1), open, offset, context);
    query->callee_offset = tokens[*callee].offset;
  }
  return query;
}

const frontend::FunctionDescriptor* SemanticIndex::FindCallParameters(
    Key key,
    const frontend::Expression* call) const {
  if (const auto attribute = attribute_calls_.find(key); attribute != attribute_calls_.end()) {
    const auto& definitions = model_.definitions.attribute_types;
    const frontend::TypeDescriptor* type = nullptr;
    if (const auto defined = definitions.find(attribute->second); defined != definitions.end()) {
      type = &defined->second;
    } else if (const auto checked = model_.attribute_types.find(attribute->second);
               checked != model_.attribute_types.end()) {
      type = &checked->second;
    }
    return type == nullptr ? nullptr : &model_.classes.at(type->name).constructor;
  }
  if (call == nullptr) {
    return nullptr;
  }
  const auto& facts = FactsFor(*call);
  const auto target = facts.call_targets.find(call);
  if (target == facts.call_targets.end() ||
      target->second.argument_names == frontend::CallArgumentNames::Positional) {
    return nullptr;
  }
  return &target->second.signature;
}

std::vector<Completion> SemanticIndex::CompleteArguments(
    const ArgumentCompletionQuery& query) const {
  const Key key{0, query.callee_offset};
  const auto found = calls_.find(key);
  const auto* call = found == calls_.end() ? nullptr : found->second;
  const auto* signature = FindCallParameters(key, call);
  if (signature == nullptr) {
    return call == nullptr ? std::vector<Completion>{}
                           : CompleteOverloadArguments(query, *call->callee);
  }
  std::vector<Completion> result;
  VisitArgumentParameters(
      query, std::span(signature->parameters),
      [&](const auto& parameter) -> std::optional<ArgumentDetail> {
        if (parameter.rest) {
          return std::nullopt;
        }
        return ArgumentDetail{
            .type = DisplayType(parameter.type),
            .default_value = signature->optional_parameters.contains(parameter.name) ? "…" : "",
        };
      },
      [&](const std::string& name, std::string detail) {
        result.push_back(NamedArgumentCompletion(query, name, std::move(detail)));
      });
  return result;
}

std::vector<Completion> SemanticIndex::CompleteOverloadArguments(
    const ArgumentCompletionQuery& query,
    const frontend::Expression& callee) const {
  const Key key{0, query.callee_offset};
  const auto receiver = receivers_.find(key);
  if (receiver == receivers_.end() || receiver->second.storage != frontend::MemberStorage::Static) {
    return {};
  }
  const auto owner = model_.classes.find(receiver->second.type.name);
  if (owner == model_.classes.end()) {
    return {};
  }
  const auto& name = callee.text;
  const auto& source = *owner->second.declaration;
  absl::flat_hash_map<std::string, std::vector<std::string>> labels;
  for (const auto methods : {std::span(source.methods), std::span(source.method_templates)}) {
    for (const auto& method : methods) {
      if (method.overload_name != name || method.application) {
        continue;
      }
      VisitArgumentParameters(
          query, std::span(method.parameters),
          [&](const auto& parameter) {
            const bool optional =
                method.DefaultFor(parameter) != frontend::Function::ParameterDefault::Required ||
                std::ranges::contains(method.optional_parameters, parameter.name);
            return std::optional(ArgumentDetail{
                .type = DisplaySymbolName(parameter.type.ToString()),
                .default_value = optional ? "…" : "",
            });
          },
          [&](const std::string& label, std::string detail) {
            labels[label].push_back(std::move(detail));
          });
    }
  }
  std::vector<Completion> result;
  for (auto& [label, details] : labels) {
    std::ranges::sort(details);
    const auto duplicate = std::ranges::unique(details);
    details.erase(duplicate.begin(), duplicate.end());
    auto detail = std::move(details.front());
    for (const auto& variant : std::span(details).subspan(1)) {
      detail += " | ";
      detail += variant;
    }
    result.push_back(NamedArgumentCompletion(query, label, std::move(detail)));
  }
  return result;
}

const frontend::FunctionDescriptor* SemanticIndex::FindMemberValueParameters(
    const frontend::Expression& expression) const {
  const auto& facts = FactsFor(expression);
  for (const auto* members : {
           &facts.static_members,
           &facts.instance_members,
           &facts.interface_members,
           &facts.super_members,
       }) {
    const auto member = members->find(&expression);
    if (member != members->end()) {
      const auto& reference = member->second;
      if (const auto owner = model_.classes.find(reference.owner); owner != model_.classes.end()) {
        const auto method = owner->second.methods.find(reference.member);
        if (method != owner->second.methods.end()) {
          return &method->second;
        }
        const auto& type = facts.expression_types.at(&expression);
        return &model_.function_types.at(frontend::NonNullableTypeName(type));
      }
      return &model_.interfaces.at(reference.owner).methods.at(reference.member);
    }
  }
  return nullptr;
}

}  // namespace vela::tooling
