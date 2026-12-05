#include "compiler/tooling/format/formatter.h"

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/lexer.h"
#include "compiler/frontend/syntax/parser.h"
#include "compiler/frontend/syntax/token.h"

namespace vela::tooling {
namespace {

using frontend::IsDeclarationStart;
using frontend::StringDelimiter;
using frontend::TokenKind;
using frontend::TokenRole;

enum class ItemKind : std::uint8_t { Syntax, LineComment, BlockComment };
enum class SpellingContext : std::uint8_t { Syntax, String, Comment };

struct FormatItem final {
  TokenKind kind = TokenKind::EndOfFile;
  TokenRole role = TokenRole::Ordinary;
  ItemKind item = ItemKind::Syntax;
  std::string_view text;
  std::size_t offset = 0;
  std::optional<std::string> formatted = std::nullopt;

  [[nodiscard]] std::string_view spelling() const {
    return formatted ? std::string_view(*formatted) : text;
  }
};

void AppendWithLf(std::string& output,
                  std::string_view text,
                  SpellingContext context = SpellingContext::Syntax) {
  for (auto position = text.find('\r'); position != std::string_view::npos;
       position = text.find('\r')) {
    output.append(text.substr(0, position));
    text.remove_prefix(position + 1);
    if (!text.starts_with('\n') && context != SpellingContext::Comment) {
      output.append(context == SpellingContext::String ? "\\r" : " ");
    }
  }
  output.append(text);
}

void AppendSingleQuotedRun(std::string& output, std::string_view text) {
  for (std::size_t index = 0; index < text.size(); ++index) {
    const auto character = text.at(index);
    if (character == '\\') {
      const auto escaped = text.at(++index);
      if (escaped != '"') {
        output += '\\';
      }
      output += escaped;
    } else {
      if (character == '\'') {
        output += '\\';
      }
      output += character;
    }
  }
}

std::string StringSpelling(std::string_view source, std::span<const frontend::Token> tokens) {
  std::string output;
  const auto start = tokens.front().offset;
  auto copied = start;
  for (const auto& token : tokens) {
    const auto kind = token.kind;
    if (!frontend::IsStringToken(kind)) {
      continue;
    }
    AppendWithLf(output, source.substr(copied, token.offset - copied));
    auto run = source.substr(token.offset, token.length);
    copied = token.offset + token.length;
    if (token.string_delimiter == StringDelimiter::Triple) {
      // 独立的 CR 属于正文，转义后即使紧挨着 LF 也不会被当作 CRLF。
      AppendWithLf(output, run, SpellingContext::String);
      continue;
    }
    if (kind == TokenKind::StringLiteral || kind == TokenKind::StringHead) {
      output += '\'';
      run.remove_prefix(1);
    }
    const auto interpolates = kind == TokenKind::StringHead || kind == TokenKind::StringMiddle;
    run.remove_suffix(interpolates ? 2 : 1);
    AppendSingleQuotedRun(output, run);
    output.append(interpolates ? "${" : "'");
  }
  return output;
}

std::size_t StringTailIndex(std::span<const frontend::Token> tokens, std::size_t head) {
  std::size_t depth = 1;
  while (depth != 0) {
    const auto kind = tokens[++head].kind;
    if (kind == TokenKind::StringHead) {
      ++depth;
    }
    if (kind == TokenKind::StringTail) {
      --depth;
    }
  }
  return head;
}

void AppendTypeClosings(std::vector<FormatItem>& items,
                        std::string_view source,
                        const frontend::Token& token) {
  // 同一词法 token 中的多个类型闭括号分别进入布局栈，尾部赋值仍保留为独立 token。
  const auto closing = token.type_closing_length;
  for (std::size_t character = 0; character < closing; ++character) {
    items.push_back({
        .kind = TokenKind::Greater,
        .role = TokenRole::TypeDelimiter,
        .text = source.substr(token.offset + character, 1),
        .offset = token.offset + character,
    });
  }
  if (closing < token.length) {
    items.push_back({
        .kind = TokenKind::Equal,
        .text = source.substr(token.offset + closing, token.length - closing),
        .offset = token.offset + closing,
    });
  }
}

std::vector<FormatItem> Items(std::string_view source, const frontend::LexResult& lexed) {
  std::vector<FormatItem> items;
  std::size_t comment = 0;
  const auto& comments = lexed.comments;
  const auto& tokens = lexed.tokens;
  for (std::size_t index = 0; index < tokens.size(); ++index) {
    const auto first = index;
    const auto& token = tokens.at(index);
    while (comment < comments.size() && comments.at(comment).offset < token.offset) {
      const auto& trivia = comments.at(comment++);
      const auto text = source.substr(trivia.offset, trivia.length);
      items.push_back({
          .item = text.starts_with("//") ? ItemKind::LineComment : ItemKind::BlockComment,
          .text = text,
          .offset = trivia.offset,
      });
    }
    if (token.kind == TokenKind::EndOfFile) {
      break;
    }
    if (token.type_closing_length != 0) {
      AppendTypeClosings(items, source, token);
      continue;
    }
    auto end = token.offset + token.length;
    if (token.kind == TokenKind::StringHead) {
      index = StringTailIndex(tokens, index);
      const auto& tail = tokens.at(index);
      end = tail.offset + tail.length;
      while (comment < comments.size() && comments.at(comment).offset < end) {
        ++comment;
      }
    }
    items.push_back({
        .kind = token.kind,
        .role = token.role,
        .text = source.substr(token.offset, end - token.offset),
        .offset = token.offset,
        .formatted = token.kind == TokenKind::StringLiteral || token.kind == TokenKind::StringHead
                         ? std::optional(StringSpelling(
                               source, std::span(tokens).subspan(first, index - first + 1)))
                         : std::nullopt,
    });
  }
  return items;
}

bool IsControlParenthesis(TokenKind kind) {
  return kind == TokenKind::If || kind == TokenKind::While || kind == TokenKind::For ||
         kind == TokenKind::Switch || kind == TokenKind::Match || kind == TokenKind::Catch;
}

bool IsOpening(const FormatItem& item) {
  return item.kind == TokenKind::LeftBrace || item.kind == TokenKind::LeftParen ||
         item.kind == TokenKind::LeftBracket ||
         (item.kind == TokenKind::Less && item.role == TokenRole::TypeDelimiter);
}

bool IsClosing(const FormatItem& item) {
  return item.kind == TokenKind::RightBrace || item.kind == TokenKind::RightParen ||
         item.kind == TokenKind::RightBracket ||
         (item.kind == TokenKind::Greater && item.role == TokenRole::TypeDelimiter);
}

bool IsOperator(const FormatItem& item) {
  if (item.role != TokenRole::Ordinary) {
    return false;
  }
  switch (item.kind) {
    case TokenKind::Equal:
    case TokenKind::EqualEqual:
    case TokenKind::BangEqual:
    case TokenKind::Plus:
    case TokenKind::Minus:
    case TokenKind::Star:
    case TokenKind::Slash:
    case TokenKind::Percent:
    case TokenKind::PercentEqual:
    case TokenKind::PlusEqual:
    case TokenKind::MinusEqual:
    case TokenKind::StarEqual:
    case TokenKind::SlashEqual:
    case TokenKind::Ampersand:
    case TokenKind::AmpersandEqual:
    case TokenKind::Pipe:
    case TokenKind::PipeEqual:
    case TokenKind::Caret:
    case TokenKind::CaretEqual:
    case TokenKind::ShiftLeft:
    case TokenKind::ShiftLeftEqual:
    case TokenKind::ShiftRight:
    case TokenKind::ShiftRightEqual:
    case TokenKind::ShiftUnsignedRight:
    case TokenKind::ShiftUnsignedRightEqual:
    case TokenKind::QuestionQuestion:
    case TokenKind::Less:
    case TokenKind::LessEqual:
    case TokenKind::Greater:
    case TokenKind::GreaterEqual:
    case TokenKind::AndAnd:
    case TokenKind::OrOr:
    case TokenKind::Arrow:
      return true;
    default:
      return false;
  }
}

bool NeedsSpace(const FormatItem& left, const FormatItem& right) {
  const auto previous = left.kind;
  const auto current = right.kind;
  if (left.role == TokenRole::ConditionalOperator || right.role == TokenRole::ConditionalOperator) {
    return true;
  }
  if (current == TokenKind::Dot || current == TokenKind::QuestionDot ||
      (right.role == TokenRole::Ordinary &&
       (current == TokenKind::PlusPlus || current == TokenKind::MinusMinus)) ||
      current == TokenKind::Comma || current == TokenKind::Semicolon ||
      current == TokenKind::Colon || current == TokenKind::Question ||
      current == TokenKind::RightParen || current == TokenKind::RightBracket ||
      (current == TokenKind::RightBrace && right.role == TokenRole::MapDelimiter) ||
      right.role == TokenRole::TypeDelimiter) {
    return false;
  }
  if (left.role == TokenRole::PrefixOperator) {
    return right.role == TokenRole::PrefixOperator;
  }
  if (previous == TokenKind::Dot || previous == TokenKind::QuestionDot ||
      previous == TokenKind::LeftParen || previous == TokenKind::LeftBracket ||
      (previous == TokenKind::LeftBrace && left.role == TokenRole::MapDelimiter) ||
      (previous == TokenKind::Less && left.role == TokenRole::TypeDelimiter)) {
    return false;
  }
  if (previous == TokenKind::Colon) {
    return true;
  }
  if (IsOperator(left) || IsOperator(right)) {
    return true;
  }
  if (current == TokenKind::LeftParen) {
    return IsControlParenthesis(previous) || previous == TokenKind::Return ||
           previous == TokenKind::Throw;
  }
  if (current == TokenKind::LeftBracket) {
    return previous == TokenKind::Return || previous == TokenKind::Throw ||
           previous == TokenKind::Comma || previous == TokenKind::Colon;
  }
  return true;
}

struct Scope final {
  TokenKind opener = TokenKind::LeftBrace;
  TokenRole role = TokenRole::Ordinary;
  bool multiline = false;
  bool case_indented = false;
  std::size_t closing = 0;
};

struct DelimiterLayout final {
  std::size_t closing = 0;
  std::size_t flat_width = 0;
  bool force_break = false;
};

class Formatter final {
 public:
  Formatter(std::string_view source, std::span<const FormatItem> items)
      : source_(source), items_(items), layouts_(items.size()) {
    PlanDelimiters();
  }
  std::string Run();

 private:
  void Newline();
  void Blankline();
  void Space();
  void Text(std::string_view text);
  void PlanDelimiters();
  [[nodiscard]] std::size_t Column() const;
  [[nodiscard]] std::size_t NextSyntax(std::size_t index) const;
  void TrailingComma(std::size_t index);
  void Open(const FormatItem& item, std::size_t index);
  void Close(const FormatItem& item, TokenKind next);
  void Comment(const FormatItem& item, std::size_t index);
  void Separate(std::size_t index);
  void EmitSeparator(const FormatItem& item);
  void Emit(std::size_t index);

  std::string_view source_;
  std::span<const FormatItem> items_;
  std::vector<DelimiterLayout> layouts_;
  std::vector<Scope> scopes_;
  std::string output_;
  std::size_t indent_ = 0;
  bool case_label_ = false;
  TokenKind top_level_kind_ = TokenKind::EndOfFile;
};

bool CanHaveTrailingComma(TokenRole role) {
  return role == TokenRole::ParameterDelimiter || role == TokenRole::ArgumentDelimiter ||
         role == TokenRole::ArrayDelimiter || role == TokenRole::MapDelimiter ||
         role == TokenRole::EnumDelimiter || role == TokenRole::MatchDelimiter;
}

void Formatter::PlanDelimiters() {
  std::vector<std::size_t> openers;
  std::vector<std::size_t> widths(items_.size() + 1);
  for (std::size_t index = 0; index < items_.size(); ++index) {
    const auto& item = items_[index];
    const bool space = index != 0 && NeedsSpace(items_[index - 1], item);
    widths[index + 1] = widths[index] + item.spelling().size() + (space ? 1 : 0);
    if (item.item != ItemKind::Syntax) {
      if (!openers.empty() && (item.item == ItemKind::LineComment || item.text.contains('\n'))) {
        layouts_[openers.back()].force_break = true;
      }
      continue;
    }
    if (IsOpening(item)) {
      openers.push_back(index);
    } else if (IsClosing(item)) {
      const auto opening = openers.back();
      openers.pop_back();
      const auto& start = items_[opening];
      auto& layout = layouts_[opening];
      layout.closing = index;
      const bool leading_space = opening != 0 && NeedsSpace(items_[opening - 1], start);
      layout.flat_width = widths[index + 1] - widths[opening] - (leading_space ? 1 : 0);
      if (start.role == TokenRole::MapDelimiter &&
          source_.substr(start.offset, item.offset - start.offset).contains('\n')) {
        layout.force_break = true;
      }
    }
  }
}

std::size_t Formatter::Column() const {
  if (output_.empty() || output_.ends_with('\n')) {
    return indent_ * 2;
  }
  const auto newline = output_.rfind('\n');
  return newline == std::string::npos ? output_.size() : output_.size() - newline - 1;
}

std::size_t Formatter::NextSyntax(std::size_t index) const {
  while (index < items_.size() && items_[index].item != ItemKind::Syntax) {
    ++index;
  }
  return index;
}

void Formatter::TrailingComma(std::size_t index) {
  const auto& item = items_[index];
  if (item.item != ItemKind::Syntax || item.kind == TokenKind::Comma || IsOpening(item) ||
      scopes_.empty()) {
    return;
  }
  const auto& scope = scopes_.back();
  if (scope.multiline && CanHaveTrailingComma(scope.role) &&
      NextSyntax(index + 1) == scope.closing) {
    Text(",");
  }
}

void Formatter::Newline() {
  while (!output_.empty() && output_.back() == ' ') {
    output_.pop_back();
  }
  if (!output_.empty() && output_.back() != '\n') {
    output_.push_back('\n');
  }
}

void Formatter::Space() {
  if (!output_.empty() && output_.back() != '\n' && output_.back() != ' ') {
    output_.push_back(' ');
  }
}

void Formatter::Blankline() {
  Newline();
  if (!output_.empty() && !output_.ends_with("\n\n")) {
    output_ += '\n';
  }
}

void Formatter::Text(std::string_view text) {
  if (output_.empty() || output_.back() == '\n') {
    output_.append(indent_ * 2, ' ');
  }
  output_.append(text);
}

void Formatter::Open(const FormatItem& item, std::size_t index) {
  const auto brace = item.kind == TokenKind::LeftBrace && item.role != TokenRole::MapDelimiter;
  const auto& layout = layouts_[index];
  constexpr std::size_t kPrintWidth = 100;
  const bool empty = layout.closing == index + 1;
  const auto multiline =
      !empty && (brace || layout.force_break || Column() + layout.flat_width > kPrintWidth);
  if (brace) {
    Space();
  }
  Text(item.text);
  scopes_.push_back({
      .opener = item.kind,
      .role = item.role,
      .multiline = multiline,
      .closing = layout.closing,
  });
  if (multiline) {
    ++indent_;
    Newline();
  }
}

void Formatter::Close(const FormatItem& item, TokenKind next) {
  const auto scope = scopes_.back();
  scopes_.pop_back();
  if (scope.case_indented) {
    --indent_;
  }
  if (scope.multiline) {
    --indent_;
    Newline();
  }
  Text(item.text);
  if (item.role == TokenRole::AttributeDelimiter) {
    Newline();
    return;
  }
  if (item.kind != TokenKind::RightBrace || scope.role == TokenRole::MapDelimiter) {
    return;
  }
  switch (next) {
    case TokenKind::Else:
    case TokenKind::Catch:
    case TokenKind::Finally:
      Space();
      return;
    case TokenKind::Semicolon:
    case TokenKind::Comma:
    case TokenKind::RightParen:
    case TokenKind::RightBracket:
    case TokenKind::Dot:
    case TokenKind::LeftParen:
      return;
    case TokenKind::RightBrace:
      if (!scopes_.empty() && CanHaveTrailingComma(scopes_.back().role)) {
        return;
      }
      Newline();
      return;
    default:
      Newline();
  }
}

void Formatter::Comment(const FormatItem& item, std::size_t index) {
  if (index != 0) {
    const auto& previous = items_[index - 1];
    const auto end = previous.offset + previous.text.size();
    const auto gap = source_.substr(end, item.offset - end);
    if (gap.contains('\n')) {
      if (scopes_.empty() && previous.item == ItemKind::Syntax &&
          (previous.kind == TokenKind::Semicolon || previous.kind == TokenKind::RightBrace)) {
        Blankline();
      } else {
        Newline();
      }
    } else if (output_.ends_with('\n')) {
      output_.pop_back();
    }
  }
  Space();
  const auto text = item.text;
  // 跨行注释也使用 LF。
  if (text.contains('\r')) {
    std::string normalized;
    AppendWithLf(normalized, text, SpellingContext::Comment);
    Text(normalized);
  } else {
    Text(text);
  }
  if (item.item == ItemKind::LineComment || text.contains('\n')) {
    Newline();
  } else {
    Space();
  }
}

void Formatter::Separate(std::size_t index) {
  const auto& item = items_[index];
  const auto kind = item.kind;
  const auto declaration = IsDeclarationStart(kind) || (kind == TokenKind::LeftBracket &&
                                                        item.role == TokenRole::AttributeDelimiter);
  if (index != 0 && output_.ends_with('\n') && !IsClosing(item)) {
    const auto& previous = items_[index - 1];
    const auto previous_end = previous.offset + previous.text.size();
    const auto gap = source_.substr(previous_end, item.offset - previous_end);
    if (gap.find('\n') != gap.rfind('\n')) {
      Blankline();
    }
    if (scopes_.empty() && previous.item == ItemKind::Syntax && declaration &&
        (previous.kind == TokenKind::Semicolon || previous.kind == TokenKind::RightBrace) &&
        (kind != TokenKind::Import || top_level_kind_ != TokenKind::Import)) {
      Blankline();
    }
  }
  if (scopes_.empty() && declaration) {
    top_level_kind_ = kind;
  }
}

void Formatter::Emit(std::size_t index) {
  const auto& item = items_[index];
  if (item.item != ItemKind::Syntax) {
    Comment(item, index);
    return;
  }
  Separate(index);
  const auto kind = item.kind;
  const auto next_index = NextSyntax(index + 1);
  const auto next = next_index < items_.size() ? items_[next_index].kind : TokenKind::EndOfFile;
  if (kind == TokenKind::Comma && !scopes_.empty()) {
    const auto& scope = scopes_.back();
    if (!scope.multiline && CanHaveTrailingComma(scope.role) && next_index == scope.closing) {
      return;
    }
  }
  if (kind == TokenKind::Case || kind == TokenKind::Default) {
    Newline();
    auto& scope = scopes_.back();
    if (scope.case_indented) {
      --indent_;
      scope.case_indented = false;
    }
    case_label_ = true;
  }
  if (IsClosing(item)) {
    Close(item, next);
    return;
  }
  if (index != 0 && NeedsSpace(items_[index - 1], item)) {
    Space();
  }
  if (IsOpening(item)) {
    Open(item, index);
    return;
  }
  Text(item.spelling());
  EmitSeparator(item);
}

void Formatter::EmitSeparator(const FormatItem& item) {
  const auto kind = item.kind;
  if (kind == TokenKind::Colon && item.role != TokenRole::ConditionalOperator && case_label_) {
    case_label_ = false;
    scopes_.back().case_indented = true;
    ++indent_;
    Newline();
  } else if (kind == TokenKind::Semicolon) {
    if (!scopes_.empty() && scopes_.back().opener == TokenKind::LeftParen) {
      if (scopes_.back().multiline) {
        Newline();
      } else {
        Space();
      }
    } else {
      Newline();
    }
  } else if (kind == TokenKind::Comma) {
    if (!scopes_.empty() && scopes_.back().multiline) {
      Newline();
    } else {
      Space();
    }
  }
}

std::string Formatter::Run() {
  for (std::size_t index = 0; index < items_.size(); ++index) {
    Emit(index);
    TrailingComma(index);
  }
  Newline();
  return std::move(output_);
}

}  // namespace

std::expected<std::string, frontend::Diagnostics> FormatSource(std::string_view source) {
  auto lexed = frontend::Lexer(source, 0, frontend::CommentRetention::Preserve).Tokenize();
  if (!lexed.diagnostics.empty()) {
    return std::unexpected(std::move(lexed.diagnostics));
  }
  auto parsed = frontend::Parser(lexed.tokens).Parse();
  if (!parsed.diagnostics.empty()) {
    return std::unexpected(std::move(parsed.diagnostics));
  }
  const auto items = Items(source, lexed);
  return Formatter(source, items).Run();
}

}  // namespace vela::tooling
