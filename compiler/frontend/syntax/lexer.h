#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/integer_literal.h"
#include "compiler/frontend/syntax/token.h"

namespace vela::frontend {

enum class CommentRetention : std::uint8_t { Discard, Preserve };

[[nodiscard]] std::span<const std::pair<std::string_view, TokenKind>> Keywords() noexcept;
[[nodiscard]] TokenKind IdentifierKind(std::string_view name);
[[nodiscard]] std::string QuoteStringLiteral(std::string_view text);

struct LexResult final {
  std::vector<Token> tokens;
  Diagnostics diagnostics;
  std::vector<SourceComment> comments;
  // 到达 EOF 时仍处于三引号内，含尚未结束的插值。
  bool has_open_multiline_string = false;
};

class Lexer final {
 public:
  explicit Lexer(std::string_view source,
                 std::uint32_t source_id = 0,
                 CommentRetention comments = CommentRetention::Discard)
      : source_(source), comment_retention_(comments) {
    location_.source_id = source_id;
  }

  [[nodiscard]] LexResult Tokenize();

 private:
  [[nodiscard]] bool IsAtEnd() const;
  [[nodiscard]] char Peek() const;
  [[nodiscard]] char PeekNext() const;
  char Advance();
  bool Match(char expected);
  void SkipWhitespaceAndComments();
  void SkipBlockComment();
  void RecordComment(SourceLocation location, std::size_t start);
  void ScanToken(std::size_t start);
  [[nodiscard]] bool ScanPunctuation(char character, std::size_t start);
  struct PunctuationContext final {
    char character;
    std::size_t start;
  };
  void ScanQuestion(std::size_t start);
  void ScanArithmetic(PunctuationContext context);
  void ScanEquals(std::size_t start);
  void ScanLess(std::size_t start);
  void ScanGreater(std::size_t start);
  void ScanBitwise(PunctuationContext context);
  void ScanIdentifier();
  void ScanNumber();
  void ScanRadixInteger(std::size_t start, IntegerRadix radix);
  void ScanString(char quote);
  void ScanStringRun(std::string& value, char quote);
  bool ScanInterpolation();
  void ScanEscape(std::string& value);
  void ScanUnicodeEscape(std::string& value, SourceLocation escape_location);
  std::pair<std::uint32_t, std::size_t> ReadHexDigits(std::size_t limit);
  void AddToken(TokenKind kind, std::size_t start);
  void AddDiagnostic(SourceLocation location, std::string message);

  std::string_view source_;
  std::size_t current_ = 0;
  std::size_t open_multiline_strings_ = 0;
  SourceLocation location_;
  SourceLocation token_location_;
  std::vector<Token> tokens_;
  Diagnostics diagnostics_;
  CommentRetention comment_retention_;
  std::vector<SourceComment> comments_;
};

}  // namespace vela::frontend
