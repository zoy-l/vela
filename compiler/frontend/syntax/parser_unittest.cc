#include "compiler/frontend/syntax/parser.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include <gtest/gtest.h>

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/ast_clone.h"
#include "compiler/frontend/syntax/lexer.h"
#include "compiler/frontend/syntax/token.h"

namespace vela::frontend {
namespace {

TEST(ParserTest, BlockClosuresPreserveOmittedParametersAndTrailingArgumentsWhenCloned) {
  const auto parsed = ParseSource(R"(
func main(): void {
  const action = { print('clicked'); };
  apply(42) { return 7; };
  Reactive.update { print('updated'); };
  if (true) { action(); } else { action(); }
  while (false) { action(); }
  for (let i = 0; i < 1; i++) { action(); }
  for (const item in [1]) { print(item); }
}
)");
  ASSERT_TRUE(parsed.diagnostics.empty()) << DiagnosticsText(parsed.diagnostics);
  const auto cloned = CloneProgram(parsed.program, {});
  const auto& statements = cloned.functions.front().body->statements;
  ASSERT_EQ(statements.size(), 7U);
  const auto& closure = *statements[0]->expression;
  EXPECT_EQ(closure.kind, Expression::Kind::Lambda);
  EXPECT_TRUE(closure.function->omits_parameters);
  const auto& call = *statements[1]->expression;
  EXPECT_EQ(call.kind, Expression::Kind::Call);
  EXPECT_EQ(call.callee->kind, Expression::Kind::Name);
  ASSERT_EQ(call.arguments.size(), 2U);
  EXPECT_EQ(call.arguments[0].value->text, "42");
  EXPECT_TRUE(call.arguments[1].value->function->omits_parameters);
  const auto& update = *statements[2]->expression;
  EXPECT_EQ(update.callee->kind, Expression::Kind::Member);
  ASSERT_EQ(update.arguments.size(), 1U);
  EXPECT_TRUE(update.arguments[0].value->function->omits_parameters);
  EXPECT_EQ(statements[3]->then_branch->kind, Statement::Kind::Block);
}

TEST(ParserTest, BlockClosuresRequireSemicolonsAndTrailingClosuresStartOnTheSameLine) {
  for (const auto* source : {
           "func main(): void { const f = { print(1) }; }",
           "func main(): void { const f = { return 1 }; }",
           "func main(): void { const f = { let x = 1 }; }",
           "func main(): void { update\n{ print(1); }; }",
           "func main(): void { update()\n{ print(1); }; }",
           "func main(): void { { print(1); } }",
           "func main(): void { const m = {'a': 1}; }",
       }) {
    SCOPED_TRACE(source);
    EXPECT_FALSE(ParseSource(source).diagnostics.empty());
  }
  EXPECT_TRUE(ParseSource("func main(): void { const f = {}; {}; update {\nprint(1);\n}; }")
                  .diagnostics.empty());
}

TEST(ParserTest, ReactiveDeclarationsKeepTheirStorageAndDeferredBodiesWhenCloned) {
  const auto parsed = ParseSource(R"(
export signal sharedCount: int = 0;
export computed sharedTotal = sharedCount + 1;
class Counter {
  signal #count: int = 1;
  computed twice = this.#count * 2;
  computed label: string { return 'count'; }
}
func main(): void {
  signal count = 1;
  computed twice = count * 2;
  computed total: int { let sum = 0; sum += count; return sum; }
}
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  const auto copy = CloneProgram(parsed.program, SourceLocation{});
  ASSERT_EQ(copy.globals.size(), 2U);
  const auto& signal = copy.globals[0];
  EXPECT_EQ(signal.reactivity, Reactivity::Signal);
  EXPECT_EQ(signal.binding, BindingKind::Mutable);
  EXPECT_EQ(signal.export_kind, ExportKind::Exported);
  const auto& computed = copy.globals[1];
  EXPECT_EQ(computed.reactivity, Reactivity::Computed);
  EXPECT_EQ(computed.binding, BindingKind::Constant);
  EXPECT_EQ(computed.export_kind, ExportKind::Exported);
  ASSERT_NE(computed.initializer, nullptr);
  EXPECT_EQ(computed.initializer->kind, Expression::Kind::Lambda);
  const auto& fields = copy.classes.front().fields;
  ASSERT_EQ(fields.size(), 3U);
  EXPECT_EQ(fields[0].reactivity, Reactivity::Signal);
  EXPECT_EQ(fields[0].visibility, Visibility::Private);
  EXPECT_EQ(fields[1].reactivity, Reactivity::Computed);
  EXPECT_EQ(fields[1].binding, BindingKind::Constant);
  EXPECT_FALSE(copy.classes.front().IsConstructorField(fields[1]));
  const auto& expression = *fields[1].initializer;
  ASSERT_EQ(expression.kind, Expression::Kind::Lambda);
  ASSERT_NE(expression.function, nullptr);
  EXPECT_TRUE(expression.function->parameters.empty());
  EXPECT_FALSE(expression.function->is_async);
  ASSERT_EQ(expression.function->body->statements.size(), 1U);
  EXPECT_EQ(expression.function->body->statements.front()->kind, Statement::Kind::Return);
  const auto& locals = copy.functions.front().body->statements;
  ASSERT_EQ(locals.size(), 3U);
  EXPECT_EQ(locals[0]->reactivity, Reactivity::Signal);
  EXPECT_EQ(locals[1]->reactivity, Reactivity::Computed);
  EXPECT_EQ(locals[2]->expression->function->return_type.ToString(), "int");
  EXPECT_EQ(locals[2]->expression->function->body->statements.size(), 3U);
}

TEST(ParserTest, ReactiveKeywordsRemainOrdinaryNamesOutsideDeclarationPositions) {
  const auto parsed = ParseSource(R"(
class Names { signal: int; computed: int; }
func signal(computed: int): int { return computed; }
func main(): void { const computed = signal(1); print(computed); }
)");
  EXPECT_TRUE(parsed.diagnostics.empty());
}

TEST(ParserTest, ReactiveDeclarationsRejectUnsupportedScopesAndStorageCombinations) {
  for (const auto* const source : {
           "struct S { signal value: int = 1; }",
           "class C { static signal value: int = 1; }",
           "class C { signal static value: int = 1; }",
           "class C { const signal value: int = 1; }",
           "class C { signal const value: int = 1; }",
           "class C { computed signal value: int = 1; }",
           "class C { signal method(): int { return 1; } }",
           "func main(): void { computed value { return 1; } }",
           "class C { computed value { return 1; } }",
       }) {
    SCOPED_TRACE(source);
    EXPECT_FALSE(ParseSource(source).diagnostics.empty());
  }
}

TEST(ParserTest, StructDeclarationsAndClonesKeepValueSemanticsAndMembers) {
  const auto parsed = ParseSource(R"(
export struct Pair<T> {
  first: T;
  second: T;
  constructor(this.first, this.second);
  read(): T { return this.first; }
}
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  ASSERT_EQ(parsed.program.classes.size(), 1U);
  const auto& declaration = parsed.program.classes.front();
  EXPECT_EQ(declaration.kind, Class::Kind::Value);
  EXPECT_EQ(declaration.export_kind, ExportKind::Exported);
  EXPECT_EQ(declaration.fields.size(), 2U);
  const auto copy = CloneProgramDeclaration(parsed.program);
  ASSERT_EQ(copy.classes.size(), 1U);
  EXPECT_EQ(copy.classes.front().kind, Class::Kind::Value);
  EXPECT_EQ(copy.classes.front().constructor_kind, ConstructorKind::Explicit);
}

TEST(ParserTest, DeclarationClonesKeepDefaultsAndSourceBodiesRemainOwnedByTheOriginal) {
  const auto parsed = ParseSource(R"(
export class Box<T> {
  value: T;
  count: int = 1;
  constructor(this.value) { this.count = 2; }
  read(offset: int = 3): int { return this.count + offset; }
}
export func read(value: int = 42): int { return value; }
export const callback = (): int => 42;
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  const auto copied = CloneProgramDeclaration(parsed.program);
  ASSERT_EQ(copied.classes.size(), 1U);
  const auto& original = parsed.program.classes.front();
  const auto& owner = copied.classes.front();
  EXPECT_EQ(owner.name, original.name);
  EXPECT_EQ(owner.type_parameters.front().name, "T");
  ASSERT_NE(owner.constructor, nullptr);
  EXPECT_EQ(owner.constructor->body, nullptr);
  EXPECT_EQ(owner.constructor->parameters.front().binding, Parameter::Binding::Field);
  ASSERT_NE(owner.fields[1].initializer, nullptr);
  EXPECT_EQ(owner.fields[1].initializer->text, "1");
  EXPECT_EQ(owner.methods.front().body, nullptr);
  ASSERT_NE(owner.methods.front().parameters.front().initializer, nullptr);
  EXPECT_EQ(owner.methods.front().parameters.front().initializer->text, "3");
  ASSERT_EQ(copied.functions.size(), 1U);
  EXPECT_EQ(copied.functions.front().body, nullptr);
  ASSERT_NE(copied.functions.front().parameters.front().initializer, nullptr);
  EXPECT_EQ(copied.functions.front().parameters.front().initializer->text, "42");
  ASSERT_EQ(copied.globals.size(), 1U);
  ASSERT_NE(copied.globals.front().initializer->function, nullptr);
  EXPECT_EQ(copied.globals.front().initializer->function->body, nullptr);
  EXPECT_NE(original.constructor->body, nullptr);
  EXPECT_NE(original.methods.front().body, nullptr);
  EXPECT_NE(parsed.program.functions.front().body, nullptr);
  EXPECT_NE(parsed.program.globals.front().initializer->function->body, nullptr);
}

TEST(ParserTest, ConstNonFieldsShareTheDiagnosticAtTheMemberName) {
  for (const auto& [source, name] : std::to_array<std::pair<std::string_view, std::string_view>>({
           {"class C { const constructor() {} }", "constructor"},
           {"class C { const #constructor() {} }", "#constructor"},
           {"class C { const external func read(): int; }", "external"},
           {"class C { const read(): int { return 42; } }", "read"},
       })) {
    SCOPED_TRACE(source);
    const auto parsed = ParseSource(source);
    ASSERT_FALSE(parsed.diagnostics.empty());
    const auto& diagnostic = parsed.diagnostics.front();
    EXPECT_EQ(diagnostic.message, "const applies only to fields");
    EXPECT_EQ(diagnostic.location.column, source.find(name) + 1);
  }
}

TEST(LexerTest, PrivateNamesConsumeTheSameIdentifierPartsWithoutBecomingKeywords) {
  constexpr std::string_view kSource = "#constructor #class #_field42 ordinary42 class";
  const auto lexed = Lexer(kSource).Tokenize();
  ASSERT_TRUE(lexed.diagnostics.empty());
  ASSERT_EQ(lexed.tokens.size(), 6U);
  const auto names = std::to_array<std::string_view>({"#constructor", "#class", "#_field42"});
  for (std::size_t index = 0; index < names.size(); ++index) {
    const auto& token = lexed.tokens[index];
    EXPECT_EQ(token.kind, TokenKind::PrivateIdentifier);
    EXPECT_EQ(token.lexeme, names[index]);
    EXPECT_EQ(token.offset, kSource.find(names[index]));
    EXPECT_EQ(token.length, names[index].size());
  }
  EXPECT_EQ(lexed.tokens[3].kind, TokenKind::Identifier);
  EXPECT_EQ(lexed.tokens[3].lexeme, "ordinary42");
  EXPECT_EQ(lexed.tokens[4].kind, TokenKind::Class);
  for (const auto* const source : {"#", "#1"}) {
    EXPECT_FALSE(Lexer(source).Tokenize().diagnostics.empty());
  }
}

TEST(ParserTest, ParsesStandaloneTypesWithTheLanguageGrammar) {
  for (const std::string_view source : {"int", "Box<int?>[]", "Map<string, Future<int>>", "void"}) {
    const auto parsed = ParseTypeSource(source);
    ASSERT_TRUE(parsed) << source;
    EXPECT_EQ(parsed->ToString(), source);
  }
  for (const std::string_view source : {
           "",
           "int;",
           "Box<",
           "Box<int",
           "Map<string, int",
           "Box<Map<string, int>",
           "int trailing",
           "int = 1",
       }) {
    const auto parsed = ParseTypeSource(source);
    ASSERT_FALSE(parsed) << source;
    EXPECT_FALSE(parsed.error().empty());
  }
}

TEST(ParserTest, ConstructorSuperDetectionStopsAtLambdaBoundaries) {
  const auto parsed = ParseSource(R"(
class Child extends Base {
  constructor { const f = () => { super(value: 1); }; }
}
class Direct extends Base {
  constructor { if (true) { super(value: 1); } }
}
class Nested extends Base {
  constructor { try { super(value: 1); } finally {} }
}
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  ASSERT_EQ(parsed.program.classes.size(), 3U);
  EXPECT_FALSE(parsed.program.classes[0].constructor->has_super_call);
  EXPECT_TRUE(parsed.program.classes[1].constructor->has_super_call);
  EXPECT_TRUE(parsed.program.classes[2].constructor->has_super_call);
}

TEST(ParserTest, PrivateNamesAndConstFieldsRetainIndependentClassScopes) {
  const auto parsed = ParseSource(R"(
class Example {
  const value: int;

  const #hidden: string;
  #read(): string { return this.#hidden; }

  static const version: int = 1;
  constructor(this.value, this.#hidden);
}
class Other { value: int; }
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  ASSERT_EQ(parsed.program.classes.size(), 2U);
  const auto& owner = parsed.program.classes.front();
  ASSERT_EQ(owner.fields.size(), 3U);
  EXPECT_EQ(owner.fields[0].binding, BindingKind::Constant);
  EXPECT_EQ(owner.fields[0].visibility, Visibility::Public);
  EXPECT_EQ(owner.fields[1].visibility, Visibility::Private);
  EXPECT_EQ(owner.methods[0].visibility, Visibility::Private);
  EXPECT_EQ(owner.constructor->visibility, Visibility::Public);
  EXPECT_EQ(owner.fields[2].storage, MemberStorage::Static);
  EXPECT_EQ(parsed.program.classes[1].fields[0].visibility, Visibility::Public);
}

TEST(ParserTest, ForwardingParameterDiagnosticsExplainInheritedTypesAndDefaults) {
  for (const auto* const parameter :
       {"this.value: int", "super.value: int", "this.value = 1", "super.value = 1"}) {
    const auto parsed = ParseSource("class C { constructor(" + std::string(parameter) + "); }");
    ASSERT_FALSE(parsed.diagnostics.empty());
    EXPECT_TRUE(parsed.diagnostics.front().message.contains("inherited from its target"));
  }
}

TEST(ParserTest, RejectsConstructorAccessorAsyncAndOverrideModifiers) {
  for (const auto* const modifier : {"get", "set", "async", "override"}) {
    for (const auto* const name : {"constructor", "#constructor"}) {
      const auto source = "class C { " + std::string(modifier) + " " + name + "() {} }";
      const auto parsed = ParseSource(source);
      EXPECT_FALSE(parsed.diagnostics.empty()) << source;
    }
  }
}

TEST(LexerTest, QuotesSourceTextWithoutInterpolationOrControlByteLoss) {
  std::string value = "quote'\\$\n\r\t";
  value.push_back('\0');
  value.push_back('\x1b');
  const auto quoted = QuoteStringLiteral(value);
  const auto lexed = Lexer(quoted).Tokenize();
  ASSERT_TRUE(lexed.diagnostics.empty());
  ASSERT_EQ(lexed.tokens.size(), 2U);
  EXPECT_EQ(lexed.tokens.front().kind, TokenKind::StringLiteral);
  EXPECT_EQ(lexed.tokens.front().lexeme, value);
}

TEST(LexerTest, MultilineStringsPreserveWhitespaceAndSourceRanges) {
  constexpr std::string_view kLiteral = "'''\r\n  can't'' wait \t\n\n 中\r\n  '''";
  const auto lexed = Lexer(std::string(kLiteral) + "; 42", 7).Tokenize();
  ASSERT_TRUE(lexed.diagnostics.empty());
  EXPECT_FALSE(lexed.has_open_multiline_string);
  ASSERT_EQ(lexed.tokens.size(), 4U);
  const auto& literal = lexed.tokens.front();
  EXPECT_EQ(literal.kind, TokenKind::StringLiteral);
  EXPECT_EQ(literal.string_delimiter, StringDelimiter::Triple);
  EXPECT_EQ(literal.lexeme, "\n  can't'' wait \t\n\n 中\n  ");
  EXPECT_EQ(literal.offset, 0U);
  EXPECT_EQ(literal.length, kLiteral.size());
  EXPECT_EQ(lexed.tokens[2].location, (SourceLocation{.line = 5, .column = 8, .source_id = 7}));
}

TEST(LexerTest, MultilineStringErrorsPointToTheOriginalSource) {
  const auto unclosed = Lexer("  \"\"\"first\nsecond").Tokenize();
  ASSERT_EQ(unclosed.diagnostics.size(), 1U);
  EXPECT_TRUE(unclosed.has_open_multiline_string);
  EXPECT_EQ(unclosed.diagnostics.front().message, "unterminated multiline string literal");
  EXPECT_EQ(unclosed.diagnostics.front().location, (SourceLocation{.line = 1, .column = 3}));

  const auto invalid = Lexer("'''中\r\n  \xff'''").Tokenize();
  ASSERT_EQ(invalid.diagnostics.size(), 1U);
  EXPECT_EQ(invalid.diagnostics.front().message, "invalid UTF-8 in string literal");
  EXPECT_EQ(invalid.diagnostics.front().location, (SourceLocation{.line = 2, .column = 3}));

  const auto single_line = Lexer("'first\nsecond'").Tokenize();
  ASSERT_FALSE(single_line.diagnostics.empty());
  EXPECT_FALSE(single_line.has_open_multiline_string);
  EXPECT_EQ(single_line.diagnostics.front().message, "string literal cannot contain a raw newline");
}

TEST(ParserTest, RejectsDestructuredCollectionBindings) {
  for (const std::string_view binding : {"[key, value]", "[key]", "[key,", "["}) {
    SCOPED_TRACE(binding);
    const auto parsed =
        ParseSource("func f(): void { for (const " + std::string(binding) + " in values) {} }");
    ASSERT_FALSE(parsed.diagnostics.empty());
    EXPECT_EQ(parsed.diagnostics.front().message, "expected name after 'const' in collection loop");
  }
}

TEST(ParserTest, PreservesSoftKeywordNamesAndVoidSignatures) {
  const auto parsed = ParseSource(R"(
external class Host = 'test.Host' {
  constructor();
  get(): void;
  set(value: int): void;
  match(): int;
}

func get(): void { print(1); }
func use(host: Host): void { host.get(); host.set(-1); print(host.match()); }
)");
  ASSERT_TRUE(parsed.diagnostics.empty());
  const auto& host = parsed.program.classes.front();
  ASSERT_NE(host.constructor, nullptr);
  EXPECT_EQ(host.constructor->return_type.ToString(), "void");
  EXPECT_EQ(CanonicalTypeText(host.constructor->return_type), "void");
  ASSERT_EQ(host.methods.size(), 3U);
  EXPECT_EQ(host.methods[0].name, "get");
  EXPECT_EQ(host.methods[1].name, "set");
  EXPECT_EQ(host.methods[2].name, "match");
  EXPECT_EQ(parsed.program.functions.front().name, "get");
  EXPECT_EQ(parsed.program.functions.front().return_type.ToString(), "void");
}

TEST(ParserTest, ReportsMissingNativeStringsAtTheTokenBoundary) {
  const auto host = ParseSource("external class Host = 42;");
  ASSERT_EQ(host.diagnostics.size(), 1U);
  EXPECT_EQ(host.diagnostics.front().message, "expected native class key string");
  const auto function = ParseSource("external func invoke(): void = 42;");
  ASSERT_EQ(function.diagnostics.size(), 1U);
  EXPECT_EQ(function.diagnostics.front().message, "expected native symbol string");
}

TEST(ParserTest, ParsesRadixIntegersWithSignedBoundsAndPreservesSpelling) {
  constexpr auto kLiterals = std::to_array<std::pair<std::string_view, std::int64_t>>({
      {"0x2a", 42},
      {"0X2A", 42},
      {"0x1e2", 482},
      {"0b101010", 42},
      {"0B101010", 42},
      {"0o52", 42},
      {"0O52", 42},
      {"-0x2a", -42},
      {"-0b101010", -42},
      {"-0o52", -42},
      {"0x0000", 0},
      {"-0b0", 0},
      {"0o000", 0},
      {"052", 52},
      {"0x7fffffffffffffff", std::numeric_limits<std::int64_t>::max()},
      {"-0x8000000000000000", std::numeric_limits<std::int64_t>::min()},
      {"0o777777777777777777777", std::numeric_limits<std::int64_t>::max()},
      {"-0o1000000000000000000000", std::numeric_limits<std::int64_t>::min()},
      {
          "0b111111111111111111111111111111111111111111111111111111111111111",
          std::numeric_limits<std::int64_t>::max(),
      },
      {
          "-0b1000000000000000000000000000000000000000000000000000000000000000",
          std::numeric_limits<std::int64_t>::min(),
      },
  });
  for (const auto& [literal, expected] : kLiterals) {
    SCOPED_TRACE(literal);
    const auto parsed = ParseSource("func f(): int { return " + std::string(literal) + "; }");
    ASSERT_TRUE(parsed.diagnostics.empty());
    const auto& expression = *parsed.program.functions.front().body->statements.front()->expression;
    EXPECT_EQ(expression.kind, Expression::Kind::IntegerLiteral);
    EXPECT_EQ(expression.text, literal);
    EXPECT_EQ(expression.IntegerValue(), expected);
  }
}

TEST(LexerTest, DiagnosesMalformedRadixIntegersAndRecoversAtNextToken) {
  for (const std::string_view literal : {
           "0x",
           "0X",
           "0b",
           "0B",
           "0o",
           "0O",
           "0xg",
           "0x12g",
           "0b2",
           "0b102",
           "0o8",
           "0o789",
           "0x_1",
           "0b1_0",
           "0o7_0",
           "0x1p2",
           "0b1e2",
           "0o7foo",
       }) {
    SCOPED_TRACE(literal);
    const auto lexed = Lexer("\n " + std::string(literal) + "; 42").Tokenize();
    ASSERT_EQ(lexed.diagnostics.size(), 1U);
    const auto& diagnostic = lexed.diagnostics.front();
    EXPECT_EQ(diagnostic.location.line, 2U);
    EXPECT_EQ(diagnostic.location.column, 2U);
    EXPECT_EQ(diagnostic.message, literal.size() == 2 ? "integer radix prefix requires digits"
                                                      : "invalid digit in integer literal");
    ASSERT_EQ(lexed.tokens.size(), 3U);
    EXPECT_EQ(lexed.tokens.front().kind, TokenKind::Semicolon);
    EXPECT_EQ(lexed.tokens.at(1).lexeme, "42");
  }
}

TEST(LexerTest, SeparatesRadixIntegersFromOperatorsAndMemberAccess) {
  const auto lexed = Lexer("0xFe+0b10-0o7;0x2a.toString();1.5e+2").Tokenize();
  ASSERT_TRUE(lexed.diagnostics.empty());
  ASSERT_EQ(lexed.tokens.size(), 14U);
  EXPECT_EQ(lexed.tokens.front().lexeme, "0xFe");
  EXPECT_EQ(lexed.tokens.at(2).lexeme, "0b10");
  EXPECT_EQ(lexed.tokens.at(4).lexeme, "0o7");
  EXPECT_EQ(lexed.tokens.at(6).lexeme, "0x2a");
  EXPECT_EQ(lexed.tokens.at(7).kind, TokenKind::Dot);
  EXPECT_EQ(lexed.tokens.at(12).kind, TokenKind::DoubleLiteral);
}

TEST(ParserTest, PreservesBinaryPrecedenceAndLeftAssociativity) {
  constexpr auto kOperators = std::to_array<std::pair<std::string_view, TokenKind>>({
      {"||", TokenKind::OrOr},
      {"&&", TokenKind::AndAnd},
      {"|", TokenKind::Pipe},
      {"^", TokenKind::Caret},
      {"&", TokenKind::Ampersand},
      {"==", TokenKind::EqualEqual},
      {"<", TokenKind::Less},
      {"<<", TokenKind::ShiftLeft},
      {"+", TokenKind::Plus},
      {"%", TokenKind::Percent},
  });
  for (std::size_t lower = 0; lower < kOperators.size(); ++lower) {
    for (std::size_t higher = lower; higher < kOperators.size(); ++higher) {
      const auto& [left_text, left_op] = kOperators.at(lower);
      const auto& [right_text, right_op] = kOperators.at(higher);
      const std::string source = "func f(): int { return a " + std::string(left_text) + " b " +
                                 std::string(right_text) + " c; }";
      SCOPED_TRACE(source);
      const auto parsed = ParseSource(source);
      ASSERT_TRUE(parsed.diagnostics.empty());
      const auto& expression =
          *parsed.program.functions.front().body->statements.front()->expression;
      EXPECT_EQ(expression.kind, Expression::Kind::Binary);
      EXPECT_EQ(expression.operation, left_op);
      if (lower == higher) {
        ASSERT_NE(expression.left, nullptr);
        EXPECT_EQ(expression.left->operation, left_op);
      } else {
        ASSERT_NE(expression.right, nullptr);
        EXPECT_EQ(expression.right->operation, right_op);
      }
    }
  }
}

TEST(ParserTest, MultiplicationDivisionAndRemainderShareLeftAssociativePrecedence) {
  constexpr auto kOperators = std::to_array<std::pair<std::string_view, TokenKind>>({
      {"*", TokenKind::Star},
      {"/", TokenKind::Slash},
      {"%", TokenKind::Percent},
  });
  for (const auto& [left_text, left_op] : kOperators) {
    for (const auto& [right_text, right_op] : kOperators) {
      const std::string source = "func f(): int { return a " + std::string(left_text) + " b " +
                                 std::string(right_text) + " c; }";
      SCOPED_TRACE(source);
      const auto parsed = ParseSource(source);
      ASSERT_TRUE(parsed.diagnostics.empty());
      const auto& expression =
          *parsed.program.functions.front().body->statements.front()->expression;
      EXPECT_EQ(expression.kind, Expression::Kind::Binary);
      EXPECT_EQ(expression.operation, right_op);
      ASSERT_NE(expression.left, nullptr);
      EXPECT_EQ(expression.left->operation, left_op);
    }
  }
}

TEST(ParserTest, SplitsTypeClosingsFromAdjacentAssignmentWithoutConsumingOuterCommas) {
  for (const std::string_view source : {
           "type Identity<T>=T;",
           "type Bounded<T extends Box<int>>=T;",
           "type Bounded<T extends Box<Box<int>>>=T;",
           "type Bounded<T extends Box<Box<Box<int>>>>=T;",
           "func use():void{const value:Box<int>=Box<int>();}",
           "func use():void{const value:Box<Box<int>>=Box<Box<int>>();}",
           "func use():void{const value:Box<Box<Box<int>>>=Box<Box<Box<int>>>();}",
       }) {
    SCOPED_TRACE(source);
    const auto parsed = ParseSource(source);
    EXPECT_TRUE(parsed.diagnostics.empty());
  }
  const auto parsed = ParseSource(
      "func use<T extends Map<string,Map<int,int>>,U>(value:Map<string,Map<int,int>>,other:U):U"
      "{return other;}");
  ASSERT_TRUE(parsed.diagnostics.empty());
  const auto& function = parsed.program.functions.front();
  ASSERT_EQ(function.type_parameters.size(), 2U);
  EXPECT_EQ(function.type_parameters.back().name, "U");
  ASSERT_EQ(function.parameters.size(), 2U);
  EXPECT_EQ(function.parameters.back().type.name, "U");
  EXPECT_EQ(function.parameters.front().type.arguments.size(), 2U);
  EXPECT_EQ(function.parameters.front().type.arguments.back().arguments.size(), 2U);
}

TEST(ParserTest, TypeOperandsDistinguishNullableSuffixesAndConditionalBranches) {
  for (const auto* const expression : {
           "value is Box<int?>?x:y",
           "value is Box<int?>? ? x : y",
           "(value is Box<int?>?) ? x : y",
           "value is (int) => int ? -1 : 2",
           "value is T?[] ? [] : [1]",
           "value is T ? [1] : []",
           "value as bool ? (x ? 1 : 2) : 3",
       }) {
    SCOPED_TRACE(expression);
    const auto parsed = ParseSource("func f(): int { return " + std::string(expression) + "; }");
    ASSERT_TRUE(parsed.diagnostics.empty()) << DiagnosticsText(parsed.diagnostics);
    const auto& result = *parsed.program.functions.front().body->statements.front()->expression;
    EXPECT_EQ(result.kind, Expression::Kind::Conditional);
  }
  constexpr std::string_view source = "func f(): int { return value is T ? 1; }";
  const auto invalid = ParseSource(source);
  ASSERT_FALSE(invalid.diagnostics.empty());
  const auto& diagnostic = invalid.diagnostics.front();
  EXPECT_EQ(diagnostic.location.column, source.find('?') + 1);
  EXPECT_TRUE(diagnostic.message.contains("':'"));
}

TEST(ParserTest, PreservesTypeOperatorGrammarAndAssignmentAssociativity) {
  const auto typed = ParseSource("func f(): bool { return (a + b as int) < c << d; }");
  ASSERT_TRUE(typed.diagnostics.empty());
  const auto& comparison = *typed.program.functions.front().body->statements.front()->expression;
  EXPECT_EQ(comparison.operation, TokenKind::Less);
  ASSERT_NE(comparison.left, nullptr);
  EXPECT_EQ(comparison.left->kind, Expression::Kind::TypeCast);
  ASSERT_NE(comparison.left->operand, nullptr);
  EXPECT_EQ(comparison.left->operand->operation, TokenKind::Plus);
  ASSERT_NE(comparison.right, nullptr);
  EXPECT_EQ(comparison.right->operation, TokenKind::ShiftLeft);
  EXPECT_TRUE(ParseSource("func f(): bool { return a == b is int; }").diagnostics.empty());

  const auto assigned = ParseSource("func f(): void { a = b = c; }");
  ASSERT_TRUE(assigned.diagnostics.empty());
  const auto& assignment = *assigned.program.functions.front().body->statements.front()->expression;
  EXPECT_EQ(assignment.operation, TokenKind::Equal);
  ASSERT_NE(assignment.right, nullptr);
  EXPECT_EQ(assignment.right->operation, TokenKind::Equal);

  const auto coalesced = ParseSource("func f(): bool { return a ?? b || c; }");
  ASSERT_TRUE(coalesced.diagnostics.empty());
  const auto& logical = *coalesced.program.functions.front().body->statements.front()->expression;
  EXPECT_EQ(logical.operation, TokenKind::OrOr);
  ASSERT_NE(logical.left, nullptr);
  EXPECT_EQ(logical.left->operation, TokenKind::QuestionQuestion);

  for (const auto* const expression : {"a < b is int", "a is int + b", "a +", "a <", "a *"}) {
    SCOPED_TRACE(expression);
    EXPECT_FALSE(ParseSource("func f(): int { return " + std::string(expression) + "; }")
                     .diagnostics.empty());
  }
}

}  // namespace
}  // namespace vela::frontend
