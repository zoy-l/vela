#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "base/source_lines.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"

namespace vela::frontend {

struct ParseResult final {
  Program program;
  Diagnostics diagnostics;
};

struct LogicalExpressionSpan final {
  std::size_t begin;
  std::size_t end;
  std::vector<std::size_t> operators;
};

struct SourceSnapshot final {
  std::string text;
  SourceLines lines;
  std::vector<Token> tokens;
  std::vector<SourceComment> comments;
  std::vector<Program::Import> imports;
  std::vector<std::string> standard_names;
};

struct ParsedSource final {
  std::shared_ptr<const SourceSnapshot> source;
  Program program;
  Diagnostics diagnostics;
};

enum class SyntaxContext : std::uint8_t { Source, Standard };

[[nodiscard]] ParsedSource ParseSourceSnapshot(std::string source,
                                               std::uint32_t source_id = 0,
                                               SyntaxContext context = SyntaxContext::Source);

[[nodiscard]] ParseResult ParseSource(std::string_view source, std::uint32_t source_id = 0);
[[nodiscard]] std::expected<TypeName, Diagnostics> ParseTypeSource(std::string_view source);
void AppendProgram(Program& destination, Program source);

class Parser final {
 public:
  // token 流由 Lexer 产生并以 EOF 终止，存储覆盖 Parse；语法角色标注回同一 token 流。
  explicit Parser(std::span<Token> tokens, SyntaxContext context = SyntaxContext::Source)
      : tokens_(tokens), context_(context) {}

  // 可选输出为逻辑表达式的源码字节区间 [begin, end) 及其 &&、|| 的位置。
  [[nodiscard]] ParseResult Parse(
      std::vector<LogicalExpressionSpan>* logical_expressions = nullptr);
  [[nodiscard]] std::expected<TypeName, Diagnostics> ParseTypeExpression();

 private:
  [[nodiscard]] const Token& Peek() const;
  [[nodiscard]] const Token& Previous() const;
  const Token& Advance();
  [[nodiscard]] bool IsAtEnd() const;
  [[nodiscard]] bool Check(TokenKind kind) const;
  bool Match(TokenKind kind);
  enum class NameContext : std::uint8_t { Declaration, Member };
  const Token* TakeName(NameContext context = NameContext::Declaration);
  enum class SignatureContext : std::uint8_t { Function, Interface, NativeMember };
  std::optional<Function> ParseSignature(Function function, SignatureContext context);
  const Token* Expect(TokenKind kind, std::string_view message);
  void AnnotatePrevious(TokenRole role);
  void AddDiagnostic(SourceLocation location, std::string message);
  void Synchronize();
  void ParseDeclaration(Program& program);
  std::optional<std::vector<Attribute>> ParseAttributes();

  struct MemberModifiers final {
    Visibility visibility = Visibility::Public;
    MemberStorage storage = MemberStorage::Instance;
    BindingKind binding = BindingKind::Mutable;
    Reactivity reactivity = Reactivity::None;
    bool is_override = false;
    bool is_getter = false;
    bool is_setter = false;
    bool is_async = false;
  };
  MemberModifiers ParseMemberModifiers();
  std::optional<Function> ParseExternalMethod(MemberModifiers modifiers);
  std::optional<Function> ParseClassMethod(const Token& name, MemberModifiers modifiers);
  enum class MemberParseResult : std::uint8_t { Parsed, Failed };
  MemberParseResult ParseClassMember(Class& declaration);
  MemberParseResult ParseCallableMember(Class& declaration,
                                        const Token& member,
                                        MemberModifiers modifiers,
                                        std::vector<Attribute> attributes);
  MemberParseResult ParseNativeClassMember(Class& declaration, std::vector<Attribute> attributes);
  MemberParseResult ParseNativeConstructor(Class& declaration, std::vector<Attribute> attributes);
  std::unique_ptr<Function> ParseConstructor(Class& declaration, MemberModifiers modifiers);
  static std::unique_ptr<Function> CreateConstructor(SourceLocation location);
  std::optional<Field> ParseField(const Token& name, MemberModifiers modifiers);
  [[nodiscard]] Reactivity ReactiveDeclaration() const;
  std::unique_ptr<Expression> ParseComputedInitializer(const TypeName& type,
                                                       SourceLocation location);

  std::optional<Enum> ParseEnum();
  std::optional<Program::Import> ParseImport();
  enum class ClassKind : std::uint8_t { Script, Native, Value };
  std::optional<Class> ParseClassHeader(ClassKind kind);
  const Token* ParseNativeClassKey(SourceLocation location);
  std::optional<Class> ParseClass(ClassKind kind = ClassKind::Script);
  std::optional<Interface> ParseInterface();
  std::optional<Function> ParseInterfaceMethod(
      SignatureContext context = SignatureContext::Interface);
  std::optional<Function> ParseFunction(NameContext context = NameContext::Declaration);
  std::unique_ptr<Statement> ParseTry();
  std::unique_ptr<Statement> ParseThrow();
  std::optional<Function> ParseFunctionBody(const Token& name,
                                            std::string native_symbol = {},
                                            bool is_async = false);
  enum class ParameterTyping : std::uint8_t { Required, Defaulted, Inferred, Constructor };
  std::optional<Parameter::Binding> ParseParameterBinding(ParameterTyping typing);
  std::optional<Parameter> ParseParameter(ParameterTyping typing = ParameterTyping::Required);
  std::optional<std::vector<Parameter>> ParseParameters(
      ParameterTyping typing = ParameterTyping::Required);
  enum class TypeContext : std::uint8_t { Annotation, ExpressionOperand };
  std::optional<TypeName> ParseType(TypeContext context = TypeContext::Annotation);
  std::optional<TypeName> ParseTypeBody(TypeContext context);
  std::optional<TypeName> ParseTypeSuffixes(TypeName result,
                                            std::size_t depth,
                                            TypeContext context);
  [[nodiscard]] bool IsQuestionOperatorAfterType() const;
  std::optional<std::string> ParseQualifiedTypeName(std::string name);
  std::optional<TypeName> ParseParenthesizedType(TypeContext context);
  std::optional<Program::TypeAlias> ParseTypeAlias();
  std::optional<std::vector<TypeParameter>> ParseTypeParameters();
  std::vector<TypeName> ParseTypeArguments();
  [[nodiscard]] bool IsTypeApplication();
  [[nodiscard]] static bool IsTrailingClosure(const Token& opening, const Token& previous);
  void IndexTypeApplications();
  bool MatchTypeGreater();
  [[nodiscard]] bool IsVariableDeclaration() const;
  static std::unique_ptr<Statement> MakeBlockStatement(SourceLocation location);
  std::unique_ptr<Statement> ParseBlock();
  std::unique_ptr<Statement> ParseControlBody();
  std::unique_ptr<Statement> ParseStatement();
  std::unique_ptr<Statement> ParseVariableDeclaration();
  std::unique_ptr<Statement> ParseReturnStatement();
  std::unique_ptr<Statement> ParseExpressionStatement();
  std::unique_ptr<Statement> ParseIfStatement();
  std::unique_ptr<Statement> ParseWhileStatement();
  std::unique_ptr<Statement> ParseForStatement();
  std::unique_ptr<Statement> ParseForEachStatement();
  std::unique_ptr<Statement> ParseJumpStatement(Statement::Kind kind, std::string_view message);
  std::unique_ptr<Statement> ParseSwitchStatement();

  std::unique_ptr<Expression> ParseExpression();
  std::unique_ptr<Expression> ParseAssignment();
  std::unique_ptr<Expression> ParseConditional();
  std::unique_ptr<Expression> ParseBinary();
  std::unique_ptr<Expression> ParseBinary(std::uint8_t minimum_precedence,
                                          std::vector<std::size_t>* logical_operators = nullptr);
  std::unique_ptr<Expression> ParseRelational();
  std::unique_ptr<Expression> ParseUnary();
  enum class ExpressionStart : std::uint8_t {
    None,
    Prefix,
    Await,
    Async,
    Match,
    Null,
    Integer,
    Double,
    String,
    Collection,
    Lambda,
    Boolean,
    Name,
    Parenthesis,
  };
  [[nodiscard]] static ExpressionStart ClassifyExpressionStart(TokenKind kind);
  std::unique_ptr<Expression> ParsePostfix(ExpressionStart start);
  enum class PostfixStatus : std::uint8_t { Unmatched, Parsed, Failed };
  PostfixStatus ParsePostfixTypeApplication(std::unique_ptr<Expression>& expression);
  PostfixStatus ParsePostfixCall(std::unique_ptr<Expression>& expression);
  PostfixStatus ParsePostfixMember(std::unique_ptr<Expression>& expression);
  PostfixStatus ParsePostfixIndex(std::unique_ptr<Expression>& expression);
  enum class IndexAccess : std::uint8_t { Ordinary, NullSafe };
  PostfixStatus ParseBracketIndex(std::unique_ptr<Expression>& expression, IndexAccess access);
  PostfixStatus ParsePostfixIncrement(std::unique_ptr<Expression>& expression);
  std::unique_ptr<Expression> ParsePrimary(ExpressionStart start);
  [[nodiscard]] bool IsLambda() const;
  [[nodiscard]] bool IsLambdaReturnType(std::size_t begin) const;
  std::unique_ptr<Expression> ParseCollectionLiteral();
  std::unique_ptr<Expression> ParseMapValue();
  enum class LambdaSyntax : std::uint8_t { Parenthesized, Single, Block, TrailingBlock };
  std::unique_ptr<Expression> ParseLambda(LambdaSyntax syntax);
  std::unique_ptr<Expression> ParseMatch();
  std::unique_ptr<Expression> ParseDoubleLiteral();
  std::unique_ptr<Expression> ParseString();
  std::vector<CallArgument> ParseArguments();
  static std::unique_ptr<Expression> MakeExpression(Expression::Kind kind, SourceLocation location);

  std::span<Token> tokens_;
  SyntaxContext context_;
  std::size_t current_ = 0;
  std::size_t previous_index_ = 0;
  std::optional<Token> remainder_;
  std::optional<Token> previous_split_;
  std::vector<std::size_t> type_application_ends_;
  std::vector<LogicalExpressionSpan>* logical_expressions_ = nullptr;
  Diagnostics diagnostics_;
  std::size_t type_parse_depth_ = 0;
  std::size_t last_type_depth_ = 0;
  std::size_t last_type_arguments_depth_ = 0;
};

}  // namespace vela::frontend
