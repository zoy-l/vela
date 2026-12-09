#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/node_hash_map.h>

#include "base/array_algorithm.h"
#include "base/async_operation.h"
#include "base/builtin.h"
#include "base/declaration.h"
#include "base/reflection.h"
#include "base/type_kind.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/syntax/ast.h"

namespace vela::frontend {

using ConstantValue = std::variant<std::int64_t, bool, std::string, double, std::monostate>;

struct StructLayout;

struct TypeDescriptor final {
  using Kind = LanguageTypeKind;

  Kind kind = Kind::Invalid;
  std::string_view name;
  bool nullable = false;
  // 含抽象类型参数的类型只供定义检查与工具使用，不参与执行布局或内建成员登记。
  bool is_abstract = false;
  // 对抽象参数的流分析事实：非空检查不把参数身份替换成上界。
  bool known_non_null = false;
  // 抽象参数显式借用声明节点；消费者通过身份与上界表读取语义，不解析显示名字。
  const TypeParameter* parameter = nullptr;
  // struct 的规范值布局由类型检查阶段完成；类型副本共享同一份不可变布局。
  std::shared_ptr<StructLayout> value_layout = nullptr;
};

struct StructLayout final {
  std::vector<TypeDescriptor> fields;
  std::vector<std::uint32_t> offsets;
  std::vector<TypeDescriptor> slots;
};

[[nodiscard]] TypeDescriptor MakeArrayType(const TypeDescriptor& element);
[[nodiscard]] TypeDescriptor MakeReactiveListType(const TypeDescriptor& element);
[[nodiscard]] bool IsSameType(const TypeDescriptor& left, const TypeDescriptor& right) noexcept;
[[nodiscard]] TypeDescriptor MakeNullableType(TypeDescriptor type);
[[nodiscard]] std::string_view NonNullableTypeName(const TypeDescriptor& type) noexcept;

struct FunctionDescriptor final {
  enum class ParameterPresence : std::uint8_t { Required, Optional };
  struct Parameter final {
    std::string name;
    TypeDescriptor type;
    bool rest = false;
    bool has_default = false;
  };
  TypeDescriptor return_type;
  // bool 为 true 时对第一个实参的已证明约束；由函数体流分析产生。
  std::optional<TypeDescriptor> narrowed_parameter;
  // bool 为 false 时的独立证明，不能由 true 约束的补集自动推断。
  std::optional<TypeDescriptor> false_narrowed_parameter;
  // 函数体节点在特化声明移动到最终 Program 后仍保持身份。
  const Statement* declaration_body = nullptr;
  std::vector<Parameter> parameters;
  absl::flat_hash_map<std::string, std::uint32_t> parameter_indices;
  absl::flat_hash_set<std::string> optional_parameters;
  std::optional<Builtin> intrinsic;
  std::optional<std::uint32_t> intrinsic_operation;
  Visibility visibility = Visibility::Public;
  MemberStorage storage = MemberStorage::Instance;
  bool is_getter = false;
  bool is_setter = false;
  std::vector<TypeDescriptor> type_arguments;
  std::optional<TypeDescriptor> setter_parameter_type;
  std::optional<TypeDescriptor> setter_return_type;
  // 所属执行声明；继承签名保留原始所有者，调用与接口实现不再重新搜索 AST。
  std::string member_owner;
  std::string setter_owner;
  Visibility setter_visibility = Visibility::Public;

  [[nodiscard]] bool HasDefaults() const;

  void AddParameter(std::string name,
                    TypeDescriptor type,
                    ParameterPresence presence = ParameterPresence::Required);
};

[[nodiscard]] TypeDescriptor MakeFunctionType(
    std::span<const FunctionDescriptor::Parameter> parameters,
    const TypeDescriptor& return_type,
    std::optional<TypeDescriptor> narrowed_parameter,
    std::optional<TypeDescriptor> false_narrowed_parameter);

struct GeneratedFunction final {
  std::unique_ptr<Function> declaration;
  FunctionDescriptor signature;
};

struct AsyncCallDescriptor final {
  AsyncOperation operation = AsyncOperation::Count;
  FunctionDescriptor signature;
  bool receiver = false;
  std::optional<TypeDescriptor> runtime_type = std::nullopt;
};

struct MemberReference final {
  std::string owner;
  std::string member;
};

enum class CallArgumentNames : std::uint8_t { Declared, Positional };

struct CallDescriptor final {
  FunctionDescriptor signature;
  CallArgumentNames argument_names = CallArgumentNames::Declared;
};

struct MethodTemplate final {
  std::string owner;
  const Function* declaration = nullptr;
};

struct ClassDescriptor final {
  struct Field final {
    TypeDescriptor type;
    std::uint32_t index = 0;
    Visibility visibility = Visibility::Public;
    BindingKind binding = BindingKind::Mutable;
    std::string_view owner;
    // 借用字段所属 AST；继承和抽象应用保留各自声明的生命周期。
    const frontend::Field* declaration = nullptr;
  };
  TypeDescriptor type;
  std::vector<std::string> field_order;
  absl::flat_hash_map<std::string, Field> fields;
  absl::node_hash_map<std::string, FunctionDescriptor> methods;
  // 方法模板按名字借用所属声明中的节点；调用点按接收者和推导实参特化具体方法。
  absl::flat_hash_map<std::string, MethodTemplate> method_templates;
  std::optional<std::string> base_class;
  FunctionDescriptor constructor;
  struct ConstructorBinding final {
    // 字段合并完成后绑定目标；类表节点及字段表在模型存活期间保持地址稳定。
    const Field* field = nullptr;
    std::optional<std::uint32_t> base_parameter;
    // 显式参数借用原始声明；错误恢复去重后不能再用紧凑下标访问源码列表。
    const Parameter* declaration = nullptr;
  };
  std::vector<ConstructorBinding> constructor_bindings;
  // 语法决定调用形式，父类构造种类不改变子类的参数绑定契约。
  ConstructorKind constructor_kind = ConstructorKind::Generated;
  const Class* declaration = nullptr;
  absl::flat_hash_map<std::string, Field> static_fields;
  absl::flat_hash_set<std::string> interfaces;
  absl::flat_hash_map<std::tuple<std::string, std::string, DeclarationKind>, MemberReference>
      virtual_targets;

  [[nodiscard]] bool UsesFieldConstructor() const;
  [[nodiscard]] std::string FieldKey(std::string_view name) const;
  [[nodiscard]] const Field* FindField(std::string_view name,
                                       MemberStorage storage = MemberStorage::Instance) const;
};

[[nodiscard]] std::string ClassFieldKey(std::string_view owner, std::string_view name);

struct InterfaceDescriptor final {
  TypeDescriptor type;
  const Interface* declaration = nullptr;
  absl::node_hash_map<std::string, FunctionDescriptor> methods;
  absl::flat_hash_map<std::string, MethodTemplate> method_templates;
  std::uint32_t index = 0;
};

struct GlobalDescriptor final {
  TypeDescriptor type;
  const Global* declaration = nullptr;
};

struct Capture final {
  std::string name;
  TypeDescriptor type;
  std::uint32_t binding = 0;
  BindingKind kind = BindingKind::Constant;
  Reactivity reactivity = Reactivity::None;

  [[nodiscard]] bool UsesCell() const noexcept {
    return kind == BindingKind::Mutable || reactivity != Reactivity::None;
  }
};

struct ClosureDescriptor final {
  std::variant<const Function*, const Expression*> body;
  FunctionDescriptor signature;
  std::vector<Capture> captures;
  TypeDescriptor type;
  std::optional<ConstantValue> reader_constant = std::nullopt;
};

struct JSONDecodeParameter final {
  std::string name;
  std::uint32_t node = 0;
  bool optional = false;
};

// 规范类型身份对应唯一节点；递归边只保存节点编号，不展开或复制构造契约。
struct JSONDecodePlan final {
  TypeDescriptor type;
  std::optional<std::uint32_t> element;
  std::vector<JSONDecodeParameter> parameters;
};

struct JSONDecodeRequest final {
  TypeDescriptor type;
  SourceLocation location;
};

struct ReflectionMemberBinding final {
  ReflectionMemberKind kind = ReflectionMemberKind::Field;
  std::string name;
  std::vector<TypeDescriptor> type_arguments;
};

struct ReflectionBinding final {
  TypeDescriptor type;
  std::vector<ReflectionMemberBinding> members;
};

using reflection::AttributeScalar;

struct AttributeValue final {
  TypeDescriptor type;
  AttributeScalar value;
};

struct AttributeBinding final {
  const void* target = nullptr;
  TypeDescriptor type;
  std::vector<AttributeValue> fields;
};

// 以 AST 节点为键的检查事实。泛型模板按抽象参数检查时写入独立的一组，执行降级只读取具体声明的事实。
struct NodeFacts {
  [[nodiscard]] const ClosureDescriptor* FindClosure(const Expression& expression) const;
  [[nodiscard]] const TypeDescriptor* FindValueType(const Expression& expression) const;
  [[nodiscard]] ConditionTruth LoweringCondition(const Expression& expression) const;
  // 执行下沉专用的静态结果，不参与源码的不可达诊断与返回路径证明。
  absl::flat_hash_map<const Expression*, ConditionTruth> lowering_conditions;
  // 确定初始化分析证明的 signal 首次赋值；后端不得按构造调用深度扩大豁免。
  absl::flat_hash_set<const Expression*> initializing_signal_fields;
  absl::flat_hash_map<std::uint32_t, Reactivity> reactive_bindings;
  absl::flat_hash_map<const Attribute*, TypeDescriptor> attribute_types;
  absl::node_hash_map<const Expression*, CallDescriptor> call_targets;
  std::vector<ClosureDescriptor> closures;
  absl::flat_hash_map<const Expression*, std::size_t> lambda_indices;
  absl::flat_hash_map<const Expression*, std::size_t> reactive_reads;
  // 源表达式仍保留句柄类型。只有在消费该表达式的位置才执行读取。
  absl::flat_hash_map<const Expression*, TypeDescriptor> reactive_loads;
  absl::flat_hash_map<const void*, std::uint32_t> bindings;
  absl::flat_hash_map<const Expression*, TypeDescriptor> expression_types;
  // 表达式可具有普通值类型，但求值过程的所有路径都不能正常完成。
  absl::flat_hash_set<const Expression*> non_completing_expressions;
  absl::flat_hash_map<const Expression*, std::string> generic_applications;
  absl::flat_hash_map<const Expression*, TypeDescriptor> checked_conversions;
  absl::flat_hash_map<const Expression*, ConstantValue> case_values;
  absl::flat_hash_map<const Expression*, Builtin> builtin_calls;
  absl::flat_hash_map<const Expression*, AsyncCallDescriptor> async_calls;
  std::vector<GeneratedFunction> generated_functions;
  absl::flat_hash_map<const Expression*, std::size_t> constructor_values;
  absl::flat_hash_map<const Expression*, std::size_t> builtin_method_values;
  absl::flat_hash_map<const Expression*, ArrayAlgorithm> array_algorithms;
  absl::flat_hash_map<const Statement*, TypeDescriptor> local_types;
  absl::flat_hash_map<const Statement*, StatementFlow> control_flow;
  absl::flat_hash_map<const Expression*, MemberReference> static_members;
  absl::flat_hash_map<const Expression*, MemberReference> instance_members;
  absl::flat_hash_map<const Expression*, MemberReference> interface_members;
  absl::flat_hash_map<const Expression*, MemberReference> super_members;
  absl::flat_hash_map<const Expression*, std::string> private_members;
  absl::flat_hash_map<const Expression*, TypeDescriptor> type_operands;
  absl::flat_hash_map<const MatchArm*, TypeDescriptor> match_bindings;
  absl::flat_hash_map<const Statement::Catch*, TypeDescriptor> catch_types;
  absl::flat_hash_map<const Expression*, std::vector<std::uint32_t>> argument_order;
  absl::flat_hash_set<const Expression*> collection_constructions;
  // 只有这些表达式可借给同步值方法；const、属性结果和临时值保持独立副本。
  absl::flat_hash_set<const Expression*> mutable_struct_places;
};

struct SemanticModel final : NodeFacts {
  // 工具读取未特化的源码声明时，以原位置取得推导出的类型并保留显式别名。
  absl::flat_hash_map<SourceLocation, TypeName> inferred_declaration_types;
  [[nodiscard]] const TypeName& DeclarationType(const TypeName& written
                                                [[clang::lifetimebound]]) const;
  [[nodiscard]] const ClassDescriptor* FindClassDescriptor(const Class& declaration) const;
  absl::flat_hash_map<std::string, GlobalDescriptor> globals;
  absl::flat_hash_map<std::string, TypeDescriptor> types;
  absl::flat_hash_map<std::string, TypeDescriptor> array_elements;
  absl::node_hash_map<std::string, FunctionDescriptor> function_types;
  absl::flat_hash_set<std::uint32_t> captured_mutables;
  absl::flat_hash_map<std::string, std::int64_t> enum_values;
  absl::node_hash_map<std::string, ClassDescriptor> classes;
  absl::node_hash_map<std::string, FunctionDescriptor> functions;
  absl::node_hash_map<std::string, InterfaceDescriptor> interfaces;
  absl::flat_hash_map<std::string, std::vector<TypeDescriptor>> generic_arguments;
  absl::flat_hash_map<TypeParameterId, TypeDescriptor> parameter_bounds;
  absl::flat_hash_map<std::string, TypeName> type_applications;
  absl::flat_hash_map<std::string, JSONDecodeRequest> json_decode_requests;
  std::vector<JSONDecodePlan> json_decode_plans;
  absl::flat_hash_map<std::string, std::uint32_t> json_decode_entries;
  std::vector<ReflectionBinding> reflection;
  std::vector<AttributeBinding> attributes;
  // 泛型模板定义检查的节点事实；节点属于 Program::templates 与 class/interface 的方法模板。
  NodeFacts definitions;
};

[[nodiscard]] Diagnostics BuildJSONDecodePlans(SemanticModel& model);

}  // namespace vela::frontend
