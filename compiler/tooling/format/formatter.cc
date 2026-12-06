#include "compiler/tooling/format/formatter.h"

#include <algorithm>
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
enum class GroupMode : std::uint8_t { Inline, Multiline, ExpandedArgument };

constexpr std::size_t kPrintWidth = 100;

struct FormatItem final {
  TokenKind kind = TokenKind::EndOfFile;
  TokenRole role = TokenRole::Ordinary;
  ItemKind item = ItemKind::Syntax;
  std::string_view text;
  std::size_t offset = 0;
  std::optional<std::string> formatted = std::nullopt;
  bool starts_lambda_argument = false;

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
        .starts_lambda_argument = token.starts_lambda_argument,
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

bool IsBlock(const FormatItem& item) {
  return item.kind == TokenKind::LeftBrace && item.role != TokenRole::MapDelimiter;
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
  if (previous == TokenKind::Colon || previous == TokenKind::Comma) {
    return true;
  }
  if (IsOperator(left) || IsOperator(right)) {
    return true;
  }
  if (current == TokenKind::LeftParen) {
    return IsControlParenthesis(previous) || previous == TokenKind::Return ||
           previous == TokenKind::Throw || previous == TokenKind::Async;
  }
  if (current == TokenKind::LeftBracket) {
    return previous == TokenKind::Return || previous == TokenKind::Throw;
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

struct ItemLayout final {
  std::size_t closing = 0;
  std::size_t expanded_argument = 0;
  bool force_break = false;
  bool has_hard_break = false;
  bool numeric_array = false;
  bool break_after = false;
};

struct ArgumentLayout final {
  std::size_t end;
  std::size_t expandable_group = 0;
  bool lambda = false;
  bool has_hard_break = false;
  bool has_comment = false;
};

struct LogicalLayout final {
  std::size_t begin;
  std::size_t end;
  std::size_t inline_width;
  std::size_t first_operand_width;
  std::span<const std::size_t> operators;
};

class Formatter final {
 public:
  Formatter(std::string_view source,
            std::span<const FormatItem> items,
            std::span<const frontend::LogicalExpressionSpan> logical_expressions)
      : source_(source), items_(items), layouts_(items.size()), widths_(items.size() + 1) {
    PlanLayouts(logical_expressions);
  }
  std::string Run();

 private:
  void Newline();
  void Blankline();
  void Space();
  void Text(std::string_view text);
  void PlanLayouts(std::span<const frontend::LogicalExpressionSpan> logical_expressions);
  void PlanGroup(std::size_t opening, std::size_t closing, std::vector<ArgumentLayout>& arguments);
  void PlanCall(std::size_t opening, ItemLayout& layout, std::vector<ArgumentLayout>& arguments);
  void PlanLogicalExpressions(std::span<const frontend::LogicalExpressionSpan> expressions);
  void StartLogicalExpression(std::size_t index);
  [[nodiscard]] ArgumentLayout ScanArgument(std::size_t begin, std::size_t closing) const;
  [[nodiscard]] bool IsNumericArray(std::size_t opening, std::size_t closing) const;
  [[nodiscard]] std::size_t InlineWidth(std::size_t begin, std::size_t end) const;
  [[nodiscard]] std::size_t ItemAtOffset(std::size_t offset) const;
  [[nodiscard]] std::string_view GapBefore(std::size_t index) const;
  [[nodiscard]] bool IsLineStart() const;
  [[nodiscard]] std::size_t Column() const;
  [[nodiscard]] std::size_t NextSyntax(std::size_t index) const;
  [[nodiscard]] bool HasFollowingSeparator(std::size_t end) const;
  [[nodiscard]] bool CanExpandCall(std::size_t opening,
                                   std::size_t column,
                                   std::size_t separator_width) const;
  [[nodiscard]] GroupMode SelectGroupMode(std::size_t opening) const;
  [[nodiscard]] bool IsLeadingArgumentComment(std::size_t index) const;
  void TrailingComma(std::size_t index);
  void Open(const FormatItem& item, std::size_t index);
  void Close(const FormatItem& item, TokenKind next);
  void Comment(const FormatItem& item, std::size_t index);
  void Separate(std::size_t index);
  void EmitSeparator(const FormatItem& item);
  void Emit(std::size_t index);

  std::string_view source_;
  std::span<const FormatItem> items_;
  std::vector<ItemLayout> layouts_;
  std::vector<std::size_t> widths_;
  std::vector<LogicalLayout> logical_layouts_;
  std::vector<std::size_t> continuation_ends_;
  std::vector<Scope> scopes_;
  std::string output_;
  std::size_t indent_ = 0;
  std::size_t next_logical_ = 0;
  bool break_before_operand_ = false;
  bool case_label_ = false;
  TokenKind top_level_kind_ = TokenKind::EndOfFile;
};

bool CanHaveTrailingComma(TokenRole role) {
  return role == TokenRole::ParameterDelimiter || role == TokenRole::ArgumentDelimiter ||
         role == TokenRole::ArrayDelimiter || role == TokenRole::MapDelimiter ||
         role == TokenRole::EnumDelimiter || role == TokenRole::MatchDelimiter;
}

bool IsTrailingCommaPosition(const Scope& scope, std::size_t next) {
  return next == scope.closing && CanHaveTrailingComma(scope.role);
}

ArgumentLayout Formatter::ScanArgument(std::size_t begin, std::size_t closing) const {
  const auto first = NextSyntax(begin);
  ArgumentLayout argument{.end = closing, .lambda = items_[first].starts_lambda_argument};
  auto value = first;
  if (items_[first].kind == TokenKind::Identifier) {
    const auto next = NextSyntax(first + 1);
    if (items_[next].kind == TokenKind::Colon) {
      value = NextSyntax(next + 1);
    }
  }
  for (auto index = begin; index < closing; ++index) {
    const auto& item = items_[index];
    if (item.kind == TokenKind::Comma) {
      argument.end = index;
      break;
    }
    argument.has_comment |= item.item != ItemKind::Syntax;
    if (!IsOpening(item)) {
      argument.has_hard_break |= item.spelling().contains('\n');
      continue;
    }
    const auto& group = layouts_[index];
    const auto after = group.closing + 1;
    const bool completes_argument = after == closing || items_[after].kind == TokenKind::Comma;
    const bool lambda_body = argument.lambda && item.role == TokenRole::LambdaBodyStart;
    const bool literal = index == value && (item.role == TokenRole::ArrayDelimiter ||
                                            item.role == TokenRole::MapDelimiter);
    if (completes_argument && (lambda_body || literal) && !argument.has_hard_break) {
      argument.expandable_group = index;
    }
    argument.has_hard_break |= group.has_hard_break;
    index = group.closing;
  }
  return argument;
}

bool Formatter::IsNumericArray(std::size_t opening, std::size_t closing) const {
  for (auto index = opening + 1; index < closing; ++index) {
    if (items_[index].kind == TokenKind::Minus) {
      ++index;
    }
    const auto kind = items_[index].kind;
    if (kind != TokenKind::IntegerLiteral && kind != TokenKind::DoubleLiteral) {
      return false;
    }
    ++index;
    if (index != closing && items_[index].kind != TokenKind::Comma) {
      return false;
    }
  }
  return closing != opening + 1;
}

void Formatter::PlanCall(std::size_t opening,
                         ItemLayout& layout,
                         std::vector<ArgumentLayout>& arguments) {
  arguments.clear();
  for (auto begin = opening + 1; begin < layout.closing;) {
    const auto& argument = arguments.emplace_back(ScanArgument(begin, layout.closing));
    begin = argument.end + 1;
  }
  if (arguments.empty()) {
    return;
  }
  layout.force_break |= std::ranges::count(arguments, true, &ArgumentLayout::lambda) > 1;
  if (layout.force_break || std::ranges::any_of(arguments, &ArgumentLayout::has_comment)) {
    return;
  }
  // 最后一个实参可使用自己的换行和缩进，前面的实参仍须能同行。
  const auto prefix = std::span(arguments).first(arguments.size() - 1);
  const auto last_group = arguments.back().expandable_group;
  if (last_group != 0 && layouts_[last_group].closing != last_group + 1 &&
      (prefix.empty() || !layouts_[last_group].numeric_array) &&
      (prefix.empty() || prefix.back().expandable_group == 0 ||
       items_[prefix.back().expandable_group].role != items_[last_group].role) &&
      std::ranges::none_of(prefix, &ArgumentLayout::has_hard_break)) {
    layout.expanded_argument = last_group;
    return;
  }
  const auto& first = arguments.front();
  if (arguments.size() == 2 && first.lambda && first.has_hard_break &&
      !arguments.back().has_hard_break) {
    layout.expanded_argument = first.expandable_group;
  }
}

void Formatter::PlanGroup(std::size_t opening,
                          std::size_t closing,
                          std::vector<ArgumentLayout>& arguments) {
  const auto& start = items_[opening];
  auto& layout = layouts_[opening];
  layout.closing = closing;
  if (start.role == TokenRole::MapDelimiter &&
      source_.substr(start.offset, items_[closing].offset - start.offset).contains('\n')) {
    layout.force_break = true;
  }
  if (start.role == TokenRole::ArgumentDelimiter) {
    PlanCall(opening, layout, arguments);
  } else if (start.role == TokenRole::ArrayDelimiter) {
    layout.numeric_array = IsNumericArray(opening, closing);
  }
  layout.has_hard_break |= layout.force_break || (IsBlock(start) && closing != opening + 1);
}

void Formatter::PlanLayouts(std::span<const frontend::LogicalExpressionSpan> logical_expressions) {
  std::vector<std::size_t> openers;
  std::vector<ArgumentLayout> arguments;
  for (std::size_t index = 0; index < items_.size(); ++index) {
    const auto& item = items_[index];
    const auto spelling = item.spelling();
    const bool space = index != 0 && NeedsSpace(items_[index - 1], item);
    const bool trailing_comma = item.kind == TokenKind::Comma && !openers.empty() &&
                                CanHaveTrailingComma(items_[openers.back()].role) &&
                                IsClosing(items_[NextSyntax(index + 1)]);
    widths_[index + 1] = widths_[index] + (trailing_comma ? 0 : spelling.size()) + (space ? 1 : 0);
    const bool spans_lines = spelling.contains('\n');
    if (item.item != ItemKind::Syntax) {
      if (!openers.empty()) {
        auto& parent = layouts_[openers.back()];
        parent.force_break |= item.item == ItemKind::LineComment || spans_lines;
        parent.has_hard_break |= GapBefore(index).contains('\n');
      }
      continue;
    }
    if (IsOpening(item)) {
      openers.push_back(index);
    } else if (IsClosing(item)) {
      const auto opening = openers.back();
      openers.pop_back();
      PlanGroup(opening, index, arguments);
      if (!openers.empty()) {
        layouts_[openers.back()].has_hard_break |= layouts_[opening].has_hard_break;
      }
    }
  }
  PlanLogicalExpressions(logical_expressions);
}

void Formatter::PlanLogicalExpressions(
    std::span<const frontend::LogicalExpressionSpan> expressions) {
  logical_layouts_.reserve(expressions.size());
  for (const auto& expression : expressions) {
    const auto begin = ItemAtOffset(expression.begin);
    // 插值字符串作为一个布局单元，内部表达式仍保留原有换行。
    if (begin == items_.size() || items_[begin].offset != expression.begin) {
      continue;
    }
    const auto end = ItemAtOffset(expression.end);
    const auto first_operator = ItemAtOffset(expression.operators.front());
    logical_layouts_.push_back({
        .begin = begin,
        .end = end,
        .inline_width = InlineWidth(begin, end),
        .first_operand_width = InlineWidth(begin, first_operator + 1),
        .operators = expression.operators,
    });
  }
  std::ranges::sort(logical_layouts_, {}, &LogicalLayout::begin);
}

std::size_t Formatter::InlineWidth(std::size_t begin, std::size_t end) const {
  const bool leading_space = begin != 0 && NeedsSpace(items_[begin - 1], items_[begin]);
  return widths_[end] - widths_[begin] - (leading_space ? 1 : 0);
}

std::size_t Formatter::ItemAtOffset(std::size_t offset) const {
  const auto item = std::ranges::lower_bound(items_, offset, {}, &FormatItem::offset);
  return static_cast<std::size_t>(item - items_.begin());
}

std::string_view Formatter::GapBefore(std::size_t index) const {
  const auto& previous = items_[index - 1];
  const auto end = previous.offset + previous.text.size();
  return source_.substr(end, items_[index].offset - end);
}

void Formatter::StartLogicalExpression(std::size_t index) {
  if (next_logical_ == logical_layouts_.size() || logical_layouts_[next_logical_].begin != index) {
    return;
  }
  const auto& layout = logical_layouts_[next_logical_++];
  const bool line_start = IsLineStart();
  const bool leading_space =
      !line_start && !output_.ends_with(' ') && NeedsSpace(items_[index - 1], items_[index]);
  const auto column = Column() + (leading_space ? 1U : 0U);
  const std::size_t separator_width = HasFollowingSeparator(layout.end) ? 1U : 0U;
  if (column + layout.inline_width + separator_width <= kPrintWidth) {
    return;
  }
  for (const auto offset : layout.operators) {
    layouts_[ItemAtOffset(offset)].break_after = true;
  }
  if (!line_start) {
    continuation_ends_.push_back(layout.end);
    ++indent_;
    if (items_[index - 1].kind == TokenKind::Equal ||
        column + layout.first_operand_width > kPrintWidth) {
      Newline();
    }
  }
}

bool Formatter::IsLineStart() const {
  return output_.empty() || output_.ends_with('\n');
}

std::size_t Formatter::Column() const {
  if (IsLineStart()) {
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

bool Formatter::HasFollowingSeparator(std::size_t end) const {
  const auto next = NextSyntax(end);
  if (next == items_.size()) {
    return false;
  }
  const auto kind = items_[next].kind;
  if (kind == TokenKind::Semicolon) {
    return true;
  }
  if (scopes_.empty()) {
    return kind == TokenKind::Comma;
  }
  const auto& scope = scopes_.back();
  return kind == TokenKind::Comma
             ? scope.multiline || !IsTrailingCommaPosition(scope, NextSyntax(next + 1))
             : scope.multiline && IsTrailingCommaPosition(scope, next);
}

void Formatter::TrailingComma(std::size_t index) {
  const auto& item = items_[index];
  if (item.item != ItemKind::Syntax || item.kind == TokenKind::Comma || IsOpening(item) ||
      scopes_.empty()) {
    return;
  }
  const auto& scope = scopes_.back();
  if (scope.multiline && IsTrailingCommaPosition(scope, NextSyntax(index + 1))) {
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
  if (IsLineStart()) {
    output_.append(indent_ * 2, ' ');
  }
  output_.append(text);
}

bool Formatter::CanExpandCall(std::size_t opening,
                              std::size_t column,
                              std::size_t separator_width) const {
  const auto& layout = layouts_[opening];
  const auto expanded = layout.expanded_argument;
  if (expanded == 0) {
    return false;
  }
  const auto close = layouts_[expanded].closing;
  const auto indent_width = indent_ * 2;
  return column + InlineWidth(opening, expanded + 1) <= kPrintWidth &&
         indent_width + InlineWidth(close, layout.closing + 1) + separator_width <= kPrintWidth;
}

GroupMode Formatter::SelectGroupMode(std::size_t opening) const {
  const auto& layout = layouts_[opening];
  if (layout.closing == opening + 1) {
    return GroupMode::Inline;
  }
  const auto& item = items_[opening];
  if (layout.force_break || IsBlock(item)) {
    return GroupMode::Multiline;
  }
  const auto column = Column();
  const auto width = column + InlineWidth(opening, layout.closing + 1);
  if (item.role != TokenRole::ArgumentDelimiter) {
    return width > kPrintWidth ? GroupMode::Multiline : GroupMode::Inline;
  }
  const std::size_t separator_width = HasFollowingSeparator(layout.closing + 1) ? 1U : 0U;
  if (!layout.has_hard_break && width + separator_width <= kPrintWidth) {
    return GroupMode::Inline;
  }
  return CanExpandCall(opening, column, separator_width) ? GroupMode::ExpandedArgument
                                                         : GroupMode::Multiline;
}

void Formatter::Open(const FormatItem& item, std::size_t index) {
  const auto& layout = layouts_[index];
  const auto mode = SelectGroupMode(index);
  const bool multiline = mode == GroupMode::Multiline;
  if (mode == GroupMode::ExpandedArgument) {
    layouts_[layout.expanded_argument].force_break = true;
  }
  if (IsBlock(item)) {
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

bool Formatter::IsLeadingArgumentComment(std::size_t index) const {
  if (scopes_.empty() || items_[index].item != ItemKind::BlockComment ||
      items_[index - 1].kind != TokenKind::Comma) {
    return false;
  }
  const auto& scope = scopes_.back();
  return scope.role == TokenRole::ArgumentDelimiter && scope.multiline &&
         NextSyntax(index + 1) < scope.closing && !GapBefore(index + 1).contains('\n');
}

void Formatter::Comment(const FormatItem& item, std::size_t index) {
  const bool starts_line = index == 0 || GapBefore(index).contains('\n');
  if (index != 0) {
    const auto& previous = items_[index - 1];
    if (starts_line) {
      if (scopes_.empty() && previous.item == ItemKind::Syntax &&
          (previous.kind == TokenKind::Semicolon || previous.kind == TokenKind::RightBrace)) {
        Blankline();
      } else {
        Newline();
      }
    } else if (output_.ends_with('\n') && !IsOpening(previous) &&
               !IsLeadingArgumentComment(index)) {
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
  const bool ends_line = index + 1 == items_.size() || GapBefore(index + 1).contains('\n');
  if (item.item == ItemKind::LineComment || text.contains('\n') || (starts_line && ends_line)) {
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
    const auto gap = GapBefore(index);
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
  if (std::exchange(break_before_operand_, false)) {
    Newline();
  }
  StartLogicalExpression(index);
  Separate(index);
  const auto kind = item.kind;
  const auto next_index = NextSyntax(index + 1);
  const auto next = next_index < items_.size() ? items_[next_index].kind : TokenKind::EndOfFile;
  if (kind == TokenKind::Comma && !scopes_.empty()) {
    const auto& scope = scopes_.back();
    if (!scope.multiline && IsTrailingCommaPosition(scope, next_index)) {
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
  break_before_operand_ = layouts_[index].break_after && !IsLineStart();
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
    while (!continuation_ends_.empty() && continuation_ends_.back() == index) {
      --indent_;
      continuation_ends_.pop_back();
    }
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
  std::vector<frontend::LogicalExpressionSpan> logical_expressions;
  auto parsed = frontend::Parser(lexed.tokens).Parse(&logical_expressions);
  if (!parsed.diagnostics.empty()) {
    return std::unexpected(std::move(parsed.diagnostics));
  }
  const auto items = Items(source, lexed);
  return Formatter(source, items, logical_expressions).Run();
}

}  // namespace vela::tooling
