#pragma once

#include <cstddef>
#include <cstdint>

#include <string>

#include "compiler/frontend/diagnostic.h"

namespace vela::frontend {

enum class TokenKind : std::uint8_t {
  EndOfFile,
  Identifier,
  PrivateIdentifier,
  IntegerLiteral,
  DoubleLiteral,
  StringLiteral,
  StringHead,
  StringMiddle,
  StringTail,
  Class,
  Struct,
  Func,
  Async,
  Await,
  Type,
  Static,
  Constructor,
  Extends,
  Super,
  Override,
  Get,
  Set,
  Interface,
  Implements,
  Is,
  As,
  Match,
  Arrow,
  Let,
  Const,
  Import,
  Export,
  External,
  Try,
  Catch,
  Finally,
  Throw,
  Break,
  Continue,
  For,
  In,
  Print,
  Else,
  Enum,
  False,
  If,
  Return,
  True,
  Void,
  While,
  Switch,
  Case,
  Default,
  Null,
  Question,
  QuestionDot,
  QuestionQuestion,
  LeftBrace,
  RightBrace,
  LeftParen,
  RightParen,
  Semicolon,
  Comma,
  Colon,
  Dot,
  Equal,
  PlusEqual,
  MinusEqual,
  StarEqual,
  SlashEqual,
  Percent,
  PercentEqual,
  EqualEqual,
  Bang,
  BangEqual,
  Plus,
  PlusPlus,
  Minus,
  MinusMinus,
  Star,
  Slash,
  Less,
  LessEqual,
  Greater,
  GreaterEqual,
  ShiftLeft,
  ShiftLeftEqual,
  ShiftRight,
  ShiftRightEqual,
  ShiftUnsignedRight,
  ShiftUnsignedRightEqual,
  Ampersand,
  AmpersandEqual,
  Caret,
  CaretEqual,
  Pipe,
  PipeEqual,
  Tilde,
  AndAnd,
  OrOr,
  LeftBracket,
  RightBracket,
};

enum class TokenRole : std::uint8_t {
  Ordinary,
  TypeDelimiter,
  PrefixOperator,
  ConditionalOperator,
  MapDelimiter,
  AttributeDelimiter,
  ParameterDelimiter,
  ArgumentDelimiter,
  ArrayDelimiter,
  EnumDelimiter,
  MatchDelimiter,
  LambdaBodyStart,
  TrailingLambdaBodyStart,
  ReactiveDeclaration,
};

enum class StringDelimiter : std::uint8_t { None = 0, Single = 1, Triple = 3 };

[[nodiscard]] constexpr bool IsStringToken(TokenKind kind) noexcept {
  return kind == TokenKind::StringLiteral || kind == TokenKind::StringHead ||
         kind == TokenKind::StringMiddle || kind == TokenKind::StringTail;
}

[[nodiscard]] constexpr bool IsIdentifierStart(char value) noexcept {
  return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') || value == '_';
}

[[nodiscard]] constexpr bool IsIdentifierPart(char value) noexcept {
  return IsIdentifierStart(value) || (value >= '0' && value <= '9');
}

// 这些关键字在成员名位置没有语法歧义，声明和成员访问使用同一规则。
[[nodiscard]] inline bool IsMemberName(TokenKind kind) noexcept {
  return kind == TokenKind::Identifier || kind == TokenKind::PrivateIdentifier ||
         kind == TokenKind::Get || kind == TokenKind::Set || kind == TokenKind::Match ||
         kind == TokenKind::Type;
}

[[nodiscard]] constexpr bool IsDeclarationName(TokenKind kind) noexcept {
  return kind == TokenKind::Identifier || kind == TokenKind::Get || kind == TokenKind::Set;
}

[[nodiscard]] constexpr bool IsDeclarationStart(TokenKind kind) noexcept {
  switch (kind) {
    case TokenKind::Import:
    case TokenKind::Export:
    case TokenKind::External:
    case TokenKind::Func:
    case TokenKind::Async:
    case TokenKind::Class:
    case TokenKind::Struct:
    case TokenKind::Interface:
    case TokenKind::Enum:
    case TokenKind::Type:
    case TokenKind::Let:
    case TokenKind::Const:
      return true;
    default:
      return false;
  }
}

struct Token final {
  // 字符串保存解码内容，名字和数值保存源码文本；其余 token 通过 offset/length 取原文。
  std::string lexeme;
  // 原始源码的字节范围，字符串转义解码后仍能准确定位原文。
  std::size_t offset = 0;
  std::size_t length = 0;
  SourceLocation location;
  TokenKind kind = TokenKind::EndOfFile;
  TokenRole role = TokenRole::Ordinary;
  StringDelimiter string_delimiter = StringDelimiter::None;
  // 解析器在 lambda 实参的首个 token 上记录，具名实参从名称开始。
  bool starts_lambda_argument = false;
  // 类型解析消费的 '>' 前缀长度；保留原始复合 token，供格式化拆分其后的 '='。
  std::size_t type_closing_length = 0;
};

struct SourceComment final {
  SourceLocation location;
  std::size_t offset = 0;
  std::size_t length = 0;
};

}  // namespace vela::frontend
