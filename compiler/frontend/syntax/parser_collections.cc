#include "compiler/frontend/syntax/parser.h"

#include <memory>
#include <utility>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"

namespace vela::frontend {

std::unique_ptr<Expression> Parser::ParseCollectionLiteral() {
  const auto opening = previous_index_;
  auto expression = MakeExpression(Expression::Kind::ArrayLiteral, Previous().location);
  bool map = false;
  if (Check(TokenKind::Colon) && tokens_[current_ + 1].kind == TokenKind::RightBracket) {
    Advance();
    map = true;
  }
  while (!Check(TokenKind::RightBracket) && !IsAtEnd()) {
    if (Match(TokenKind::Comma)) {
      AddDiagnostic(Previous().location,
                    map ? "expected map key before ','" : "expected array element before ','");
      continue;
    }
    auto element = ParseExpression();
    if (!map && expression->elements.empty() && Check(TokenKind::Colon)) {
      map = true;
    }
    if (map) {
      MapEntry entry{.key = std::move(element), .value = ParseMapValue()};
      // 未完成条目保留已知的键和值供编辑器索引，编译入口以诊断拒绝执行。
      expression->entries.push_back(std::move(entry));
    } else if (element) {
      expression->elements.push_back(std::move(element));
    } else {
      return nullptr;
    }
    if (!Match(TokenKind::Comma)) {
      break;
    }
  }
  if (map) {
    expression->kind = Expression::Kind::MapLiteral;
  }
  const auto role = map ? TokenRole::MapDelimiter : TokenRole::ArrayDelimiter;
  tokens_[opening].role = role;
  const auto* message = map ? "expected ']' after map literal" : "expected ']' after array literal";
  if (Expect(TokenKind::RightBracket, message) != nullptr) {
    AnnotatePrevious(role);
  }
  return expression;
}

std::unique_ptr<Expression> Parser::ParseMapValue() {
  if (Expect(TokenKind::Colon, "expected ':' after map key") == nullptr) {
    return nullptr;
  }
  if (Check(TokenKind::Comma) || Check(TokenKind::RightBracket) || IsAtEnd()) {
    AddDiagnostic(Peek().location, "expected map value after ':'");
    return nullptr;
  }
  return ParseExpression();
}

}  // namespace vela::frontend
