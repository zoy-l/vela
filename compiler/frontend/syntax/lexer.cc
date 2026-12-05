#include "compiler/frontend/syntax/lexer.h"
#include "compiler/frontend/syntax/names.h"

#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include "base/utf8.h"
#include "compiler/frontend/syntax/integer_literal.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/type_names.h"

#include <absl/container/flat_hash_map.h>

namespace vela::frontend {
namespace {

constexpr std::uint32_t kHexLetterOffset = 10;
constexpr std::size_t kBracedUnicodeDigits = 6;

constexpr auto kKeywords = std::to_array<std::pair<std::string_view, TokenKind>>({
    {"type", TokenKind::Type},
    {"static", TokenKind::Static},
    {"constructor", TokenKind::Constructor},
    {"extends", TokenKind::Extends},
    {kSuperName, TokenKind::Super},
    {"override", TokenKind::Override},
    {"get", TokenKind::Get},
    {"set", TokenKind::Set},
    {"interface", TokenKind::Interface},
    {"implements", TokenKind::Implements},
    {"is", TokenKind::Is},
    {"as", TokenKind::As},
    {"match", TokenKind::Match},
    {"func", TokenKind::Func},
    {"async", TokenKind::Async},
    {"await", TokenKind::Await},
    {"let", TokenKind::Let},
    {"const", TokenKind::Const},
    {"class", TokenKind::Class},
    {"struct", TokenKind::Struct},
    {"else", TokenKind::Else},
    {"enum", TokenKind::Enum},
    {"false", TokenKind::False},
    {"if", TokenKind::If},
    {"return", TokenKind::Return},
    {"true", TokenKind::True},
    {kVoidTypeName, TokenKind::Void},
    {"while", TokenKind::While},
    {"import", TokenKind::Import},
    {"export", TokenKind::Export},
    {"external", TokenKind::External},
    {"try", TokenKind::Try},
    {"catch", TokenKind::Catch},
    {"finally", TokenKind::Finally},
    {"throw", TokenKind::Throw},
    {"break", TokenKind::Break},
    {"continue", TokenKind::Continue},
    {"for", TokenKind::For},
    {"in", TokenKind::In},
    {"print", TokenKind::Print},
    {"switch", TokenKind::Switch},
    {"case", TokenKind::Case},
    {"default", TokenKind::Default},
    {kNullTypeName, TokenKind::Null},
});

const absl::flat_hash_map<std::string_view, TokenKind> kKeywordKinds(kKeywords.begin(),
                                                                     kKeywords.end());

bool IsDigit(char character) {
  const auto value = static_cast<unsigned char>(character);
  return std::isdigit(value) != 0;
}

bool IsLineBreak(char character) {
  return character == '\n' || character == '\r';
}

std::optional<std::uint32_t> HexDigit(char character) {
  if (character >= '0' && character <= '9') {
    return static_cast<std::uint32_t>(character - '0');
  }
  if (character >= 'a' && character <= 'f') {
    return static_cast<std::uint32_t>(character - 'a') + kHexLetterOffset;
  }
  if (character >= 'A' && character <= 'F') {
    return static_cast<std::uint32_t>(character - 'A') + kHexLetterOffset;
  }
  return std::nullopt;
}

}  // namespace

std::span<const std::pair<std::string_view, TokenKind>> Keywords() noexcept {
  return kKeywords;
}

TokenKind IdentifierKind(std::string_view name) {
  const auto keyword = kKeywordKinds.find(name);
  return keyword == kKeywordKinds.end() ? TokenKind::Identifier : keyword->second;
}

std::string QuoteStringLiteral(std::string_view text) {
  constexpr std::string_view kHex = "0123456789abcdef";
  constexpr unsigned char kHexDigitMask = 0x0f;
  std::string result = "'";
  for (const char character : text) {
    const auto byte = static_cast<unsigned char>(character);
    constexpr unsigned char kFirstPrintable = 0x20;
    constexpr unsigned char kDelete = 0x7f;
    if (byte < kFirstPrintable || byte == kDelete) {
      result += "\\x";
      result += kHex[byte >> 4U];
      result += kHex[byte & kHexDigitMask];
    } else {
      if (character == '\\' || character == '\'' || character == '$') {
        result += '\\';
      }
      result += character;
    }
  }
  result += '\'';
  return result;
}

LexResult Lexer::Tokenize() {
  while (!IsAtEnd()) {
    SkipWhitespaceAndComments();
    if (IsAtEnd()) {
      break;
    }

    token_location_ = location_;
    const std::size_t start = current_;
    ScanToken(start);
  }

  tokens_.push_back({
      .lexeme = {},
      .offset = current_,
      .length = 0,
      .location = location_,
      .kind = TokenKind::EndOfFile,
  });
  return {
      .tokens = std::move(tokens_),
      .diagnostics = std::move(diagnostics_),
      .comments = std::move(comments_),
      .has_open_multiline_string = open_multiline_strings_ != 0,
  };
}

void Lexer::ScanToken(std::size_t start) {
  const char character = Advance();
  if (character == kPrivateNamePrefix && IsIdentifierStart(Peek())) {
    ScanIdentifier();
    return;
  }
  if (ScanPunctuation(character, start)) {
    return;
  }
  if (IsIdentifierStart(character)) {
    ScanIdentifier();
    return;
  }
  if (IsDigit(character)) {
    ScanNumber();
    return;
  }
  AddDiagnostic(token_location_, "unexpected character");
}

bool Lexer::ScanPunctuation(char character, std::size_t start) {
  switch (character) {
    case '{':
      AddToken(TokenKind::LeftBrace, start);
      break;
    case '}':
      AddToken(TokenKind::RightBrace, start);
      break;
    case '(':
      AddToken(TokenKind::LeftParen, start);
      break;
    case ')':
      AddToken(TokenKind::RightParen, start);
      break;
    case '[':
      AddToken(TokenKind::LeftBracket, start);
      break;
    case ']':
      AddToken(TokenKind::RightBracket, start);
      break;
    case ';':
      AddToken(TokenKind::Semicolon, start);
      break;
    case ',':
      AddToken(TokenKind::Comma, start);
      break;
    case ':':
      AddToken(TokenKind::Colon, start);
      break;
    case '?':
      ScanQuestion(start);
      break;
    case '.':
      AddToken(TokenKind::Dot, start);
      break;
    case '+':
    case '-':
    case '*':
    case '/':
    case '%':
      ScanArithmetic({.character = character, .start = start});
      break;
    case '=':
      ScanEquals(start);
      break;
    case '<':
      ScanLess(start);
      break;
    case '>':
      ScanGreater(start);
      break;
    case '!':
      AddToken(Match('=') ? TokenKind::BangEqual : TokenKind::Bang, start);
      break;
    case '&':
    case '|':
    case '^':
    case '~':
      ScanBitwise({.character = character, .start = start});
      break;
    case '"':
    case '\'':
      ScanString(character);
      return true;
    default:
      return false;
  }
  return true;
}

void Lexer::ScanQuestion(std::size_t start) {
  if (Match('.')) {
    AddToken(TokenKind::QuestionDot, start);
  } else if (Match('?')) {
    AddToken(TokenKind::QuestionQuestion, start);
  } else {
    AddToken(TokenKind::Question, start);
  }
}

void Lexer::ScanArithmetic(PunctuationContext context) {
  const auto [character, start] = context;
  if (character == '+') {
    if (Match('+')) {
      AddToken(TokenKind::PlusPlus, start);
    } else {
      AddToken(Match('=') ? TokenKind::PlusEqual : TokenKind::Plus, start);
    }
  } else if (character == '-') {
    if (Match('-')) {
      AddToken(TokenKind::MinusMinus, start);
    } else {
      AddToken(Match('=') ? TokenKind::MinusEqual : TokenKind::Minus, start);
    }
  } else if (character == '*') {
    AddToken(Match('=') ? TokenKind::StarEqual : TokenKind::Star, start);
  } else if (character == '/') {
    AddToken(Match('=') ? TokenKind::SlashEqual : TokenKind::Slash, start);
  } else {
    AddToken(Match('=') ? TokenKind::PercentEqual : TokenKind::Percent, start);
  }
}

void Lexer::ScanEquals(std::size_t start) {
  if (Match('=')) {
    AddToken(TokenKind::EqualEqual, start);
  } else if (Match('>')) {
    AddToken(TokenKind::Arrow, start);
  } else {
    AddToken(TokenKind::Equal, start);
  }
}

void Lexer::ScanLess(std::size_t start) {
  if (Match('<')) {
    AddToken(Match('=') ? TokenKind::ShiftLeftEqual : TokenKind::ShiftLeft, start);
  } else {
    AddToken(Match('=') ? TokenKind::LessEqual : TokenKind::Less, start);
  }
}

void Lexer::ScanGreater(std::size_t start) {
  if (Match('>')) {
    if (Match('>')) {
      AddToken(Match('=') ? TokenKind::ShiftUnsignedRightEqual : TokenKind::ShiftUnsignedRight,
               start);
    } else {
      AddToken(Match('=') ? TokenKind::ShiftRightEqual : TokenKind::ShiftRight, start);
    }
  } else {
    AddToken(Match('=') ? TokenKind::GreaterEqual : TokenKind::Greater, start);
  }
}

void Lexer::ScanBitwise(PunctuationContext context) {
  const auto [character, start] = context;
  if (character == '&') {
    if (Match('&')) {
      AddToken(TokenKind::AndAnd, start);
    } else {
      AddToken(Match('=') ? TokenKind::AmpersandEqual : TokenKind::Ampersand, start);
    }
  } else if (character == '|') {
    if (Match('|')) {
      AddToken(TokenKind::OrOr, start);
    } else {
      AddToken(Match('=') ? TokenKind::PipeEqual : TokenKind::Pipe, start);
    }
  } else if (character == '^') {
    AddToken(Match('=') ? TokenKind::CaretEqual : TokenKind::Caret, start);
  } else {
    AddToken(TokenKind::Tilde, start);
  }
}

bool Lexer::IsAtEnd() const {
  return current_ >= source_.size();
}

char Lexer::Peek() const {
  return IsAtEnd() ? '\0' : source_[current_];
}

char Lexer::PeekNext() const {
  return current_ + 1 >= source_.size() ? '\0' : source_[current_ + 1];
}

char Lexer::Advance() {
  const char character = source_[current_++];
  if (character == '\n') {
    ++location_.line;
    location_.column = 1;
  } else {
    ++location_.column;
  }
  return character;
}

bool Lexer::Match(char expected) {
  if (Peek() != expected) {
    return false;
  }
  Advance();
  return true;
}

void Lexer::SkipWhitespaceAndComments() {
  while (!IsAtEnd()) {
    const char character = Peek();
    if (std::isspace(static_cast<unsigned char>(character)) != 0) {
      Advance();
      continue;
    }
    if (character == '/' && PeekNext() == '/') {
      const auto start = current_;
      const auto opening = location_;
      while (!IsAtEnd() && Peek() != '\n') {
        Advance();
      }
      RecordComment(opening, start);
      continue;
    }
    if (character == '/' && PeekNext() == '*') {
      SkipBlockComment();
      continue;
    }
    break;
  }
}

void Lexer::RecordComment(SourceLocation location, std::size_t start) {
  if (comment_retention_ == CommentRetention::Preserve) {
    comments_.push_back({.location = location, .offset = start, .length = current_ - start});
  }
}

void Lexer::SkipBlockComment() {
  const auto start = current_;
  const auto opening = location_;
  Advance();
  Advance();
  while (!IsAtEnd()) {
    if (Peek() == '*' && PeekNext() == '/') {
      Advance();
      Advance();
      RecordComment(opening, start);
      return;
    }
    Advance();
  }
  AddDiagnostic(opening, "unterminated block comment");
  RecordComment(opening, start);
}

void Lexer::ScanIdentifier() {
  const std::size_t start = current_ - 1;
  while (IsIdentifierPart(Peek())) {
    Advance();
  }
  const std::string_view text = source_.substr(start, current_ - start);
  AddToken(text.front() == kPrivateNamePrefix ? TokenKind::PrivateIdentifier : IdentifierKind(text),
           start);
}

void Lexer::ScanNumber() {
  const std::size_t start = current_ - 1;
  const auto radix = IntegerLiteralRadix(source_.substr(start, 2));
  if (radix != IntegerRadix::Decimal) {
    Advance();
    ScanRadixInteger(start, radix);
    return;
  }
  while (IsDigit(Peek())) {
    Advance();
  }

  TokenKind kind = TokenKind::IntegerLiteral;
  if (Peek() == '.' && IsDigit(PeekNext())) {
    kind = TokenKind::DoubleLiteral;
    Advance();
    while (IsDigit(Peek())) {
      Advance();
    }
  }
  if (Peek() == 'e' || Peek() == 'E') {
    kind = TokenKind::DoubleLiteral;
    Advance();
    if (Peek() == '+' || Peek() == '-') {
      Advance();
    }
    if (!IsDigit(Peek())) {
      AddDiagnostic(token_location_, "double exponent requires digits");
      return;
    }
    while (IsDigit(Peek())) {
      Advance();
    }
  }
  AddToken(kind, start);
}

void Lexer::ScanRadixInteger(std::size_t start, IntegerRadix radix) {
  const auto digits_start = current_;
  const auto base = static_cast<std::uint32_t>(radix);
  bool valid = true;
  while (IsIdentifierPart(Peek())) {
    const char character = Advance();
    const auto digit = HexDigit(character);
    valid = valid && digit && *digit < base;
  }
  if (current_ == digits_start) {
    AddDiagnostic(token_location_, "integer radix prefix requires digits");
  } else if (!valid) {
    AddDiagnostic(token_location_, "invalid digit in integer literal");
  } else {
    AddToken(TokenKind::IntegerLiteral, start);
  }
}

void Lexer::ScanString(char quote) {
  const auto opening = token_location_;
  auto segment_location = opening;
  auto segment_start = current_ - 1;
  const bool multiline = Peek() == quote && PeekNext() == quote;
  const auto delimiter = multiline ? StringDelimiter::Triple : StringDelimiter::Single;
  const auto delimiter_length = static_cast<std::size_t>(delimiter);
  const auto spelling = source_.substr(segment_start, delimiter_length);
  if (multiline) {
    Advance();
    Advance();
    ++open_multiline_strings_;
  }
  std::string value;
  bool interpolated = false;
  while (!IsAtEnd()) {
    const auto character = Peek();
    if (character == quote && source_.substr(current_).starts_with(spelling)) {
      current_ += delimiter_length;
      location_.column += static_cast<std::uint32_t>(delimiter_length);
      open_multiline_strings_ -= static_cast<std::size_t>(multiline);
      tokens_.push_back({
          .lexeme = std::move(value),
          .offset = segment_start,
          .length = current_ - segment_start,
          .location = segment_location,
          .kind = interpolated ? TokenKind::StringTail : TokenKind::StringLiteral,
          .string_delimiter = delimiter,
      });
      return;
    }
    if (!multiline && IsLineBreak(character)) {
      AddDiagnostic(location_, "string literal cannot contain a raw newline");
      break;
    }
    if (character == '\\') {
      Advance();
      ScanEscape(value);
    } else if (character == '$' && PeekNext() == '{') {
      Advance();
      Advance();
      tokens_.push_back({
          .lexeme = std::move(value),
          .offset = segment_start,
          .length = current_ - segment_start,
          .location = segment_location,
          .kind = interpolated ? TokenKind::StringMiddle : TokenKind::StringHead,
          .string_delimiter = delimiter,
      });
      interpolated = true;
      value.clear();
      if (!ScanInterpolation()) {
        return;
      }
      segment_location = location_;
      segment_start = current_;
    } else {
      ScanStringRun(value, quote);
    }
  }
  AddDiagnostic(
      opening, multiline ? "unterminated multiline string literal" : "unterminated string literal");
}

void Lexer::ScanStringRun(std::string& value, char quote) {
  const auto first = Peek();
  if (IsLineBreak(first)) {
    if (first == '\r' && PeekNext() == '\n') {
      Advance();
    }
    value.push_back(Advance());
    return;
  }
  const auto start = current_;
  const auto start_location = location_;
  Advance();
  while (!IsAtEnd()) {
    const char character = Peek();
    if (character == quote || character == '\\' || IsLineBreak(character) ||
        (character == '$' && PeekNext() == '{')) {
      break;
    }
    Advance();
  }
  const auto run = source_.substr(start, current_ - start);
  if (const auto invalid = InvalidUtf8Offset(run)) {
    auto error_location = start_location;
    error_location.column += static_cast<std::uint32_t>(*invalid);
    AddDiagnostic(error_location, "invalid UTF-8 in string literal");
  } else {
    value.append(run);
  }
}

bool Lexer::ScanInterpolation() {
  const auto opening = location_;
  std::size_t depth = 0;
  while (!IsAtEnd()) {
    SkipWhitespaceAndComments();
    if (IsAtEnd()) {
      break;
    }
    if (Peek() == '}' && depth == 0) {
      Advance();
      return true;
    }
    if (Peek() == '{') {
      ++depth;
    } else if (Peek() == '}') {
      --depth;
    }
    token_location_ = location_;
    ScanToken(current_);
  }
  AddDiagnostic(opening, "unterminated string interpolation");
  return false;
}

void Lexer::ScanEscape(std::string& value) {
  const auto escape_location = location_;
  if (IsAtEnd()) {
    return;
  }
  const char escaped = Advance();
  switch (escaped) {
    case 'n':
      value.push_back('\n');
      return;
    case 'r':
      value.push_back('\r');
      return;
    case 't':
      value.push_back('\t');
      return;
    case 'b':
      value.push_back('\b');
      return;
    case 'f':
      value.push_back('\f');
      return;
    case 'v':
      value.push_back('\v');
      return;
    case '0':
      value.push_back('\0');
      return;
    case '\\':
      value.push_back('\\');
      return;
    case '"':
      value.push_back('"');
      return;
    case '\'':
      value.push_back('\'');
      return;
    case '$':
      value.push_back('$');
      return;
    case 'x': {
      const auto [point, digits] = ReadHexDigits(2);
      if (digits != 2) {
        AddDiagnostic(escape_location, "invalid hexadecimal escape");
      } else {
        AppendUtf8(point, value);
      }
      return;
    }
    case 'u':
      break;
    default:
      AddDiagnostic(escape_location, "invalid string escape");
      return;
  }
  ScanUnicodeEscape(value, escape_location);
}

std::pair<std::uint32_t, std::size_t> Lexer::ReadHexDigits(std::size_t limit) {
  std::uint32_t point = 0;
  std::size_t digits = 0;
  while (!IsAtEnd() && digits < limit) {
    const char character = Peek();
    const auto digit = HexDigit(character);
    if (!digit) {
      break;
    }
    Advance();
    point = (point << 4U) | *digit;
    ++digits;
  }
  return {point, digits};
}

void Lexer::ScanUnicodeEscape(std::string& value, SourceLocation escape_location) {
  const bool braced = Match('{');
  auto [point, digits] = ReadHexDigits(braced ? kBracedUnicodeDigits : 4);
  bool valid = braced ? digits != 0 && Match('}') : digits == 4;
  if (valid && !braced && point >= kHighSurrogateFirst && point <= kHighSurrogateLast) {
    valid = Match('\\') && Match('u');
    if (valid) {
      const auto [low, low_digits] = ReadHexDigits(4);
      valid = low_digits == 4 && low >= kLowSurrogateFirst && low <= kLowSurrogateLast;
      if (valid) {
        point = kSupplementaryFirst + ((point - kHighSurrogateFirst) << kSurrogatePayloadBits) +
                (low - kLowSurrogateFirst);
      }
    }
  }
  if (!valid || !IsUnicodeScalar(point)) {
    AddDiagnostic(escape_location, "invalid Unicode escape");
    return;
  }
  AppendUtf8(point, value);
}

void Lexer::AddToken(TokenKind kind, std::size_t start) {
  const auto length = current_ - start;
  const bool stores_text = IsMemberName(kind) || kind == TokenKind::Void ||
                           kind == TokenKind::Print || kind == TokenKind::Super ||
                           kind == TokenKind::IntegerLiteral || kind == TokenKind::DoubleLiteral;
  tokens_.push_back({
      .lexeme = stores_text ? std::string(source_.substr(start, length)) : std::string(),
      .offset = start,
      .length = length,
      .location = token_location_,
      .kind = kind,
  });
}

void Lexer::AddDiagnostic(SourceLocation location, std::string message) {
  diagnostics_.push_back({.location = location, .message = std::move(message), .source_path = {}});
}

}  // namespace vela::frontend
