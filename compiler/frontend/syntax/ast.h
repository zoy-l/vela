#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/functional/function_ref.h>

#include "base/builtin.h"
#include "base/declaration.h"
#include "base/reactivity.h"

#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/modules/source_file.h"
#include "compiler/frontend/syntax/token.h"

namespace vela::frontend {

// 类型参数以所属泛型声明的规范路径和参数序号标识；同名而作用域不同的参数不是同一类型。
struct TypeParameterId final {
  std::string owner;
  std::uint32_t index = 0;

  bool operator==(const TypeParameterId&) const = default;
  template <class H>
  friend H AbslHashValue(H state, const TypeParameterId& identity) {
    return H::combine(std::move(state), identity.owner, identity.index);
  }
};

struct TypeName final {
  enum class Kind : std::uint8_t {
    Inferred,
    Named,
    Array,
    Nullable,
    Function,
    Generic,
    Parameter,
    ReactiveList,
  };
  // 仅命名类型、泛型构造器和参数保留名字；结构类型从 arguments 渲染。
  std::string name;
  SourceLocation location;
  Kind kind = Kind::Inferred;
  // 数组和可空类型有一个子类型，函数按参数顺序保存子类型，最后一项为返回类型。
  std::vector<TypeName> arguments;
  // 仅 Parameter 使用：模块绑定按词法作用域确定身份，name 只用于显示。
  TypeParameterId parameter;

  [[nodiscard]] std::string ToString() const;
  void SetSourceId(std::uint32_t source_id);
};

enum class ReflectionMemberKind : std::uint8_t {
  Field,
  Getter,
  Setter,
  Method,
  Constructor,
  EnumMember,
};

struct ReflectionMemberSelection final {
  ReflectionMemberKind kind = ReflectionMemberKind::Field;
  std::string name;
  std::vector<TypeName> type_arguments;
  SourceLocation location;
};

// 编译输入保留登记位置；绑定后的类型名与普通声明使用相同的模块作用域和特化机制。
struct ReflectionSelection final {
  std::string module;
  TypeName type;
  std::vector<ReflectionMemberSelection> members;
  std::string source_path;
  SourceLocation location;
  std::shared_ptr<const SourceSnapshot> source;
};

template <class Selection, class Visit>
void ForEachReflectionType(Selection& selection, const Visit& visit) {
  visit(selection.type);
  for (auto& member : selection.members) {
    for (auto& argument : member.type_arguments) {
      visit(argument);
    }
  }
}

// 声明中的类型参数；上界与引用它的类型使用同一参数身份。
struct TypeParameter final {
  std::string name;
  SourceLocation location;
  std::optional<TypeName> bound;
  TypeParameterId identity;
};

using TypeSubstitutions = absl::flat_hash_map<TypeParameterId, TypeName>;

// 参数具体化为已有可空类型或 dynamic 时，T? 不形成第二层可空包装。
[[nodiscard]] TypeName SubstituteTypeName(TypeName type, const TypeSubstitutions& substitutions);
[[nodiscard]] bool SubstitutesNullableElement(const TypeName& type,
                                              const TypeSubstitutions& substitutions);
[[nodiscard]] bool IsNullableTypeName(const TypeName& type);
[[nodiscard]] TypeName ParameterTypeName(const TypeParameter& parameter, SourceLocation location);
[[nodiscard]] bool HasTypeParameters(const TypeName& type);
[[nodiscard]] bool IsSameTypeConstructor(const TypeName& left, const TypeName& right);
// 与 ToString 相同的结构文本，但类型参数附带身份，作为特化与类型表的唯一键。
[[nodiscard]] std::string CanonicalTypeText(const TypeName& type);

// 名称绑定前的声明来源；键使用绑定后的符号名，值不受导入别名或模块排序影响。
// 泛型具体化保留模板来源及规范化实参，不从生成名称反向解析身份。
struct DeclarationOrigin final {
  struct Member final {
    DeclarationKind kind = DeclarationKind::Field;
    std::string name;
    bool has_initializer = false;
    std::vector<std::string> type_parameters;
    std::optional<std::string> generic_signature;
  };
  std::string module_uri;
  std::string name;
  DeclarationKind kind = DeclarationKind::Function;
  std::vector<TypeName> arguments;
  // 模板离开 AST 后仍保留声明结构；具体特化暂时不可达不代表这些声明已删除。
  std::vector<TypeParameter> type_parameters;
  std::vector<Member> members;
  std::optional<std::string> generic_signature;
  [[nodiscard]] auto& SignatureFor(this auto& origin, std::optional<std::size_t> member) {
    return member ? origin.members.at(*member).generic_signature : origin.generic_signature;
  }
};

struct Expression;
struct Statement;
struct Function;
[[nodiscard]] ReflectionMemberKind ReflectedMethodKind(const Function& method);
[[nodiscard]] const std::string& ReflectedMethodName(const Function& method);

struct MatchArm final {
  enum class Kind : std::uint8_t { Constant, Binding, Wildcard };
  Kind kind = Kind::Constant;
  SourceLocation location;
  std::string binding;
  std::unique_ptr<Expression> pattern;
  std::unique_ptr<Expression> value;
};

enum class BindingKind : std::uint8_t {
  Mutable,
  Constant,
};

using ::vela::Visibility;
enum class MemberStorage : std::uint8_t { Instance, Static };
enum class ConstructorKind : std::uint8_t { Generated, Explicit, Unavailable };
enum class ExportKind : std::uint8_t { Local, Exported };

struct CallArgument final {
  std::string name;
  SourceLocation location;
  std::unique_ptr<Expression> value;
};

struct MapEntry final {
  // 未完成的编辑器输入允许缺少一侧；具有语法诊断的 AST 不能用于执行。
  std::unique_ptr<Expression> key;
  std::unique_ptr<Expression> value;
};

struct Expression final {
  enum class Kind : std::uint8_t {
    IntegerLiteral,
    DoubleLiteral,
    StringLiteral,
    StringInterpolation,
    BooleanLiteral,
    NullLiteral,
    Name,
    Unary,
    Binary,
    CompoundAssignment,
    Call,
    Member,
    NullSafeChain,
    GuardedReceiver,
    ArrayLiteral,
    MapLiteral,
    Index,
    Lambda,
    TypeTest,
    TypeCast,
    Match,
    Await,
    Conditional,
  };

  Kind kind = Kind::IntegerLiteral;
  // Unary/Binary 保留运算符；CompoundAssignment 保存基础运算符，kind 保留赋值语义。
  TokenKind operation = TokenKind::EndOfFile;
  SourceLocation location;
  std::string text;
  bool postfix = false;
  double double_value = 0.0;
  bool boolean_value = false;
  std::unique_ptr<Expression> left;
  std::unique_ptr<Expression> right;
  std::unique_ptr<Expression> operand;
  std::unique_ptr<Expression> callee;
  std::unique_ptr<Expression> object;
  std::unique_ptr<Expression> index;
  std::vector<std::unique_ptr<Expression>> elements;
  std::vector<MapEntry> entries;
  std::vector<CallArgument> arguments;
  std::unique_ptr<Function> function;
  std::vector<TypeName> type_arguments;
  TypeName type;
  std::vector<MatchArm> arms;

  // 文本语法由 lexer/parser 保证，各阶段共用有符号范围检查。
  [[nodiscard]] std::optional<std::int64_t> IntegerValue() const noexcept;
  // 空安全链的 left 是只求值一次的接收者，right 中的首个后缀使用它的非空值。
  [[nodiscard]] const Expression& GuardedAccess() const;
  [[nodiscard]] bool IsOmittedParameterLambda() const noexcept;
};

// 特性保留类型及有序具名实参；绑定、特化和工具共用这些源码节点。
struct Attribute final {
  TypeName type;
  std::vector<CallArgument> arguments;
  SourceLocation location;
};

inline constexpr std::array kExpressionOperandFields{
    &Expression::left,   &Expression::right,  &Expression::operand,
    &Expression::callee, &Expression::object, &Expression::index,
};

template <class Node>
[[nodiscard]] auto ExpressionOperands(Node& expression) noexcept {
  std::array<Expression*, kExpressionOperandFields.size()> operands{};
  for (std::size_t index = 0; index < operands.size(); ++index) {
    operands[index] = (expression.*kExpressionOperandFields[index]).get();
  }
  return operands;
}

// Match 和具名参数可有独立的绑定处理，普通表达式节点共用同一访问顺序。
template <typename Node, typename Visit, typename Arguments, typename Arm>
void VisitExpressionParts(Node& expression,
                          const Visit& visit,
                          const Arguments& visit_arguments,
                          const Arm& visit_arm) {
  for (auto* child : ExpressionOperands(expression)) {
    visit(child);
  }
  for (const auto& element : expression.elements) {
    visit(element.get());
  }
  for (const auto& entry : expression.entries) {
    visit(entry.key.get());
    visit(entry.value.get());
  }
  visit_arguments(expression.arguments);
  for (auto& arm : expression.arms) {
    visit_arm(arm);
  }
}

template <typename Visit>
void VisitCallArgumentValues(std::span<const CallArgument> arguments, const Visit& visit) {
  for (const auto& argument : arguments) {
    visit(argument.value.get());
  }
}

struct Parameter final {
  enum class Binding : std::uint8_t { Local, Field, Super };
  TypeName type;
  std::string name;
  SourceLocation location;
  std::unique_ptr<Expression> initializer;
  Binding binding = Binding::Local;
  std::string member_name;
  [[nodiscard]] bool HasInferredDefault() const {
    return binding == Binding::Local && type.kind == TypeName::Kind::Inferred && initializer;
  }
};

using ::vela::Reactivity;

[[nodiscard]] std::string_view ReactivityKeyword(Reactivity reactivity);

struct Field final {
  TypeName type;
  std::string name;
  SourceLocation location;
  Visibility visibility = Visibility::Public;
  MemberStorage storage = MemberStorage::Instance;
  BindingKind binding = BindingKind::Mutable;
  Reactivity reactivity = Reactivity::None;
  std::unique_ptr<Expression> initializer;
  std::vector<Attribute> attributes;
};

// 类型已知可空时，缺省初始化统一归一化为 null；显式表达式保持原样。
void InitializeNullableDefault(const TypeName& type, std::unique_ptr<Expression>& initializer);

struct Statement final {
  enum class Kind : std::uint8_t {
    VariableDeclaration,
    Return,
    Expression,
    Block,
    If,
    While,
    For,
    ForEach,
    Break,
    Continue,
    Switch,
    Try,
    Throw,
  };

  Kind kind = Kind::Expression;
  SourceLocation location;
  TypeName type;
  BindingKind binding = BindingKind::Mutable;
  Reactivity reactivity = Reactivity::None;
  std::string name;
  std::unique_ptr<Expression> expression;
  std::unique_ptr<Expression> condition;
  std::unique_ptr<Statement> then_branch;
  std::unique_ptr<Statement> else_branch;
  std::unique_ptr<Statement> initializer;
  std::unique_ptr<Expression> increment;
  std::vector<std::unique_ptr<Statement>> statements;
  // switch 使用有序分支，空分支代表与后续分支共享入口；空标签代表 default。
  struct Case final {
    SourceLocation location;
    std::unique_ptr<Expression> label;
    std::unique_ptr<Statement> body;
  };
  std::vector<Case> cases;
  struct Catch final {
    SourceLocation location;
    std::string name;
    TypeName type;
    std::unique_ptr<Statement> body;
  };
  std::vector<Catch> catches;
  std::unique_ptr<Statement> finally_branch;
  // 仅交互入口的末尾表达式回显；普通语法不产生此标记。
  bool echo = false;
  std::unique_ptr<Expression> iterable;

  [[nodiscard]] bool IntroducesScope() const noexcept {
    return kind == Kind::Block || kind == Kind::For || kind == Kind::ForEach;
  }
};

inline constexpr std::array kScopedStatementFields{
    &Statement::then_branch,
    &Statement::else_branch,
    &Statement::finally_branch,
};

// ForEach 在求值 iterable 之后绑定循环变量。catch 和 switch 的局部声明由访问者决定。
template <typename Node,
          typename ExpressionField,
          typename StatementField,
          typename Binding,
          typename Catch,
          typename Child,
          typename Case>
void VisitStatementParts(Node& statement,
                         const ExpressionField& expression,
                         const StatementField& child_field,
                         const Binding& bind_iteration,
                         const Catch& caught,
                         const Child& child,
                         const Case& branch) {
  child_field(&Statement::initializer);
  expression(&Statement::expression);
  expression(&Statement::condition);
  expression(&Statement::iterable);
  if (statement.kind == Statement::Kind::ForEach) {
    bind_iteration();
  }
  for (const auto field : kScopedStatementFields) {
    child_field(field);
  }
  for (auto& clause : statement.catches) {
    caught(clause);
  }
  expression(&Statement::increment);
  for (auto& node : statement.statements) {
    child(node.get());
  }
  for (auto& node : statement.cases) {
    branch(node);
  }
}

struct Function final {
  struct Application final {
    std::string name;
    std::vector<TypeName> arguments;
  };
  std::string name;
  TypeName return_type;
  std::vector<Parameter> parameters;
  // 裸闭包未声明形参；检查器从预期函数类型取得完整签名，但不建立形参绑定。
  bool omits_parameters = false;
  std::unique_ptr<Statement> body;
  SourceLocation location;
  std::vector<TypeParameter> type_parameters;
  // 具体函数应用保留模板名及已验证实参；身份、intrinsic 和工具直接读取结构化事实。
  std::optional<Application> application;
  Visibility visibility = Visibility::Public;
  MemberStorage storage = MemberStorage::Instance;
  ExportKind export_kind = ExportKind::Local;
  std::string native_symbol;
  // 标准库同名候选保留源码名；name 仍是绑定和特化使用的唯一名称。
  std::optional<std::string> overload_name;
  bool requires_explicit_type_arguments = false;
  // 仅标准声明生产者设置；源码不能声明或覆盖 intrinsic。
  std::optional<Builtin> intrinsic;
  // SDK 的具名类型化桥在 IR 中绑定操作码，不把分派返回值暴露为 dynamic。
  std::optional<std::uint32_t> intrinsic_operation;
  // SDK 声明生产者登记可省略的参数；省略值沿现有调用契约以 null 传递。
  std::vector<std::string> optional_parameters;
  bool is_async = false;
  bool is_override = false;
  bool is_getter = false;
  bool is_setter = false;
  // 构造签名在检查函数体之前解析；保留源码是否接管父类调用。
  bool has_super_call = false;
  std::vector<Attribute> attributes;

  enum class ParameterDefault : std::uint8_t { Required, Null, Expression };
  [[nodiscard]] const std::string& binding_name() const noexcept;
  [[nodiscard]] ParameterDefault DefaultFor(const Parameter& parameter) const;
  [[nodiscard]] bool HasInferredDefaults() const;
  [[nodiscard]] const Statement* SingleStatement() const;

  [[nodiscard]] bool IsVirtualMethod() const {
    return storage == MemberStorage::Instance && visibility == Visibility::Public &&
           native_symbol.empty() && !intrinsic;
  }
};

[[nodiscard]] bool HasSuperConstructorCall(const Statement& body);
// 只枚举直接子节点；lambda 函数体及递归、短路和作用域策略由调用者控制。
void VisitExpressionChildren(const Expression& expression,
                             absl::FunctionRef<void(const Expression*)> visit);
void VisitStatementChildren(const Statement& statement,
                            absl::FunctionRef<void(const Expression*)> expression,
                            absl::FunctionRef<void(const Statement*)> child);
void VisitFunctionChildren(const Function& function,
                           absl::FunctionRef<void(const Expression*)> expression,
                           absl::FunctionRef<void(const Statement*)> statement);

struct Enum final {
  std::string name;
  struct Member final {
    std::string name;
    SourceLocation location;
    std::vector<Attribute> attributes;
  };
  std::vector<Member> members;
  SourceLocation location;
  ExportKind export_kind = ExportKind::Local;
  std::vector<Attribute> attributes;
};

struct Class final {
  enum class Kind : std::uint8_t { Reference, Value };
  enum class ReflectionRole : std::uint8_t { None, Metadata, Identity };
  Kind kind = Kind::Reference;
  std::string name;
  std::string native_key;
  std::vector<Field> fields;
  std::vector<Function> methods;
  // 声明了自身类型参数的方法不进入执行用方法表；调用点的具体应用在检查结束时追加到 methods。
  std::vector<Function> method_templates;
  SourceLocation location;
  std::vector<TypeParameter> type_parameters;
  std::unique_ptr<Function> constructor;
  ConstructorKind constructor_kind = ConstructorKind::Generated;
  ReflectionRole reflection_role = ReflectionRole::None;
  std::vector<TypeName> interfaces;
  std::optional<TypeName> base_class;
  ExportKind export_kind = ExportKind::Local;
  std::vector<Attribute> attributes;

  [[nodiscard]] bool IsConstructorField(const Field& field) const {
    return constructor_kind == ConstructorKind::Generated &&
           field.storage == MemberStorage::Instance && field.visibility == Visibility::Public &&
           field.reactivity != Reactivity::Computed;
  }

  [[nodiscard]] bool HasExplicitSuperCall() const {
    return constructor != nullptr && constructor->has_super_call;
  }
};

struct Interface final {
  std::string name;
  std::vector<Function> methods;
  std::vector<Function> method_templates;
  SourceLocation location;
  std::vector<TypeParameter> type_parameters;
  ExportKind export_kind = ExportKind::Local;
  std::vector<Attribute> attributes;
};

struct Global final {
  std::string name;
  TypeName type;
  std::unique_ptr<Expression> initializer;
  SourceLocation location;
  BindingKind binding = BindingKind::Mutable;
  Reactivity reactivity = Reactivity::None;
  ExportKind export_kind = ExportKind::Local;
};

struct Program final {
  struct TypeAlias final {
    std::string name;
    TypeName target;
    SourceLocation location;
    std::vector<TypeParameter> type_parameters;
    ExportKind export_kind = ExportKind::Local;
  };
  struct Import final {
    std::string path;
    SourceLocation location;
    std::string alias;
    SourceLocation diagnostic_location;
    std::size_t diagnostic_length = 0;
  };
  std::vector<Import> imports;
  // 模块绑定按实际解析结果标记未使用的导入；checker 成功后统一发布诊断。
  std::vector<Import> unused_imports;
  std::vector<SourceFile> sources;
  // 加载器解析后的导入目标，按 source_id 和原始 import 顺序索引；不完整图可缺少目标。
  std::vector<std::vector<std::uint32_t>> import_sources;
  std::vector<FileResolution> file_resolutions;
  std::vector<std::string> standard_names;
  std::vector<Enum> enums;
  std::vector<Class> classes;
  std::vector<Function> functions;
  std::vector<TypeAlias> aliases;
  std::vector<Interface> interfaces;
  std::vector<Global> globals;
  absl::flat_hash_map<std::string, DeclarationOrigin> origins;
  std::vector<ReflectionSelection> reflection;
  // 特化把泛型模板移出执行用声明；模板在特化初始化后不再增删，定义检查事实与工具共用这些节点。
  struct Templates final {
    std::vector<Function> functions;
    std::vector<Class> classes;
    std::vector<Interface> interfaces;
    std::vector<TypeAlias> aliases;
    // 实参含类型参数的抽象应用只提供成员签名，不进入执行用声明；检查期间按需追加。
    std::vector<std::unique_ptr<Class>> class_applications;
    std::vector<std::unique_ptr<Interface>> interface_applications;
  };
  Templates templates;
};

}  // namespace vela::frontend
