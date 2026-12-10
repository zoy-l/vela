#pragma once

#include <cstdint>

#include <cstddef>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>
#include <absl/container/node_hash_map.h>
#include "base/array_algorithm.h"
#include "base/builtin.h"
#include "base/declaration.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/capture_analysis.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/generics/specialization.h"
#include "compiler/frontend/modules/source_file.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_inference.h"
#include "compiler/frontend/typing/unused_parameters.h"

namespace vela::frontend {

struct TypeCheckResult final {
  Diagnostics diagnostics;
  std::size_t function_count = 0;
  SemanticModel model;
  [[nodiscard]] bool Succeeded() const { return !HasErrors(diagnostics); }
};

class TypeChecker final : private InferenceTypeRelations {
 public:
  explicit TypeChecker(DiagnosticOptions options = {}) : options_(options) {}
  // 每次检查消费独立上下文，结果转移后不再复用内部状态。
  [[nodiscard]] TypeCheckResult Check(Program& program) &&;
  // 声明准备后允许开发会话先比较契约；specializer 在本次检查期间持续拥有全部特化。
  [[nodiscard]] TypeCheckResult CheckPrepared(Program& program,
                                              Specializer& specializer,
                                              std::span<const GenericSpecialization> retained) &&;

 private:
  DiagnosticOptions options_;
  Specializer* specializer_ = nullptr;
  std::size_t registered_functions_ = 0;
  std::size_t registered_classes_ = 0;
  std::size_t registered_interfaces_ = 0;
  std::size_t registered_methods_ = 0;
  std::size_t checked_functions_ = 0;
  std::size_t checked_classes_ = 0;
  std::size_t checked_methods_ = 0;
  std::uint32_t next_interface_index_ = 0;
  absl::flat_hash_set<std::string> merged_classes_;
  absl::flat_hash_set<std::string> visiting_classes_;
  using Type = TypeDescriptor;
  using FunctionInfo = FunctionDescriptor;
  using ClassInfo = ClassDescriptor;
  struct BuiltinMethod final {
    Builtin operation = Builtin::Count;
    FunctionInfo signature;
  };
  struct LocalBinding final {
    Type type;
    BindingKind kind = BindingKind::Mutable;
    std::uint32_t id = 0;
    std::size_t scope = 0;
    Reactivity reactivity = Reactivity::None;
  };
  struct ValueBinding final {
    const LocalBinding* local = nullptr;
    const GlobalDescriptor* global = nullptr;

    [[nodiscard]] const Type* declared_type() const noexcept {
      if (local != nullptr) {
        return &local->type;
      }
      return global == nullptr ? nullptr : &global->type;
    }
  };
  using TypeRefinements = absl::flat_hash_map<std::uint32_t, std::optional<Type>>;
  struct ConditionRefinements final {
    TypeRefinements when_true;
    TypeRefinements when_false;
  };
  using ConditionFacts = std::shared_ptr<const ConditionRefinements>;
  struct RefinementDelta final {
    TypeRefinements types;
    absl::flat_hash_map<std::uint32_t, ConditionFacts> conditions;
    absl::flat_hash_set<std::uint32_t> invalidated;
  };
  struct AlternativeCompletions final {
    bool first;
    bool second;
  };
  class Refinements final {
   public:
    struct Checkpoint final {
      std::size_t offset;
      std::size_t condition_offset;
    };
    Refinements() = default;
    ~Refinements() = default;
    Refinements(const Refinements&) = delete;
    Refinements& operator=(const Refinements&) = delete;
    Refinements(Refinements&& other) noexcept;
    Refinements& operator=(Refinements&& other) noexcept;

    [[nodiscard]] const Type* Find(std::uint32_t binding) const;
    [[nodiscard]] ConditionFacts FindCondition(std::uint32_t binding) const;
    void SetCondition(std::uint32_t binding, const ConditionFacts& facts);
    void Invalidate(std::uint32_t binding);
    [[nodiscard]] bool IsEmpty() const;
    [[nodiscard]] Refinements Snapshot() const;
    void Set(std::uint32_t binding, const Type& type);
    void Erase(std::uint32_t binding);
    void Erase(const absl::flat_hash_set<std::uint32_t>& bindings);
    void Clear();
    [[nodiscard]] Checkpoint BeginBranch();
    void Discard(Checkpoint checkpoint);
    [[nodiscard]] RefinementDelta Capture(Checkpoint checkpoint);
    void Apply(const RefinementDelta& changes);
    void Intersect(RefinementDelta& target, const RefinementDelta& other) const;
    void MergeAlternatives(RefinementDelta& first,
                           const RefinementDelta& second,
                           AlternativeCompletions completes);

   private:
    enum class Effect : std::uint8_t { Refine, Invalidate };
    struct Change final {
      std::uint32_t binding{};
      std::optional<Type> previous;
      Effect effect = Effect::Refine;
    };
    void Save(std::uint32_t binding, const Type* previous, Effect effect);
    [[nodiscard]] std::optional<Type> CommonType(std::uint32_t binding,
                                                 const RefinementDelta& first,
                                                 const RefinementDelta& second) const;
    void AssignCondition(std::uint32_t binding, const ConditionFacts& facts);
    absl::flat_hash_map<std::uint32_t, Type> facts_;
    std::vector<Change> undo_;
    absl::flat_hash_map<std::uint32_t, ConditionFacts> conditions_;
    absl::flat_hash_map<std::uint32_t, absl::flat_hash_set<std::uint32_t>> dependents_;
    std::vector<std::pair<std::uint32_t, ConditionFacts>> condition_undo_;
    std::size_t branch_depth_ = 0;
  };

  [[nodiscard]] static Type InvalidType();
  void AddDiagnostic(SourceLocation location, std::string message, std::size_t length = 0);
  // 泛型参数登记与上界：参数类型按身份唯一，上界在所有声明登记后解析。
  struct TypeParameterInfo final {
    const TypeParameter* declaration = nullptr;
    TypeDescriptor type;
    // 上界是声明的惰性解析缓存，借用描述不改变声明身份。
    mutable std::optional<TypeDescriptor> bound;
    mutable bool resolved = false;
  };
  void RegisterTypeParameters(std::span<const TypeParameter> parameters);
  void RegisterMethodTemplates(std::span<const Function> methods);
  void CheckInterfaceMethodDefaults(const Function& method);
  void RegisterTemplateParameters(const Program& program);
  [[nodiscard]] const TypeParameterInfo* FindTypeParameter(const Type& type) const;
  const Type* ResolveParameterBound(const TypeParameterInfo& parameter);
  void ValidateTypeParameters(std::span<const TypeParameter> parameters);
  [[nodiscard]] Type ParameterCapability(const Type& type, SourceLocation location);
  [[nodiscard]] std::optional<Type> ParameterCapability(const Type& type);
  [[nodiscard]] bool IsPotentiallyNullable(const Type& type) const;
  void CheckDefinitions(Program& program);
  void CheckTemplateFunction(const Function& function, const ClassInfo* owner);
  void CheckTemplateClass(const Class& source);
  // 类型应用的上界验证在声明关系建立后统一执行；推导结果在调用点立即验证。
  struct BoundCheck final {
    std::string owner;
    std::span<const TypeParameter> parameters;
    std::vector<Type> arguments;
    SourceLocation location;
  };
  void QueueBoundCheck(std::string owner,
                       std::span<const TypeParameter> parameters,
                       std::vector<Type> arguments,
                       SourceLocation location);
  bool CheckTypeArguments(const BoundCheck& check);
  std::vector<Type> ResolveTypeArguments(std::span<const TypeName> arguments);
  struct PendingApplication final {
    std::string owner;
    std::span<const TypeParameter> parameters;
    std::vector<TypeName> arguments;
    SourceLocation location;
  };
  bool DrainBoundChecks();
  void RegisterApplications();
  void RegisterInterface(const Interface& source, bool abstract);
  void RegisterSpecializations();
  void CheckPendingSpecializations();
  Type ResolveClassInstantiation(const TypeName& type_name);
  void CheckClassImplementation(const Class& source);
  void CheckInterfaceImplementation(ClassInfo& owner, const std::string& name);
  void CheckClassBody(const Class& source, const ClassInfo& info);
  Type InstantiateGeneric(const Expression& callee, const Expression* call, const Type* expected);
  [[nodiscard]] TypeName DescribeType(const Type& type) const;
  struct InferenceSignature final {
    struct Parameter final {
      TypeName type;
      std::string name;
      SourceLocation location;
      bool has_default = false;
    };
    std::vector<TypeParameter> type_parameters;
    std::vector<Parameter> parameters;
    TypeName return_type;
    absl::flat_hash_set<std::string> optional_parameters;
  };
  struct InferredCall final {
    std::vector<TypeName> type_arguments;
    FunctionInfo signature;
    std::vector<std::optional<Type>> arguments;
  };
  FunctionInfo ResolveAppliedSignature(const InferenceSignature& source,
                                       std::span<const TypeName> arguments,
                                       const Expression& callee);
  Type CheckGenericApplication(const Expression& callee,
                               const Expression* call,
                               const Type* expected,
                               const InferenceSignature& source,
                               std::vector<TypeName> arguments,
                               std::span<const std::optional<Type>> checked_arguments);
  const InferenceSignature* GenericSignature(const Expression& callee);
  const InferenceSignature& FunctionInferenceSignature(const Function& function);
  void NormalizeInferenceSignature(InferenceSignature& source);
  enum class CheckStatus : std::uint8_t { Succeeded, Failed };
  enum class MethodAccess : std::uint8_t { Instance, Interface, Static, Super };
  using OverloadSet = std::span<const Function* const>;
  struct InferenceMember final {
    const Function* declaration = nullptr;
    OverloadSet overloads;
  };
  struct OverloadSelection final {
    const Function* declaration = nullptr;
    bool ambiguous = false;
  };
  struct BoundOverload final {
    const Function* declaration;
    const InferenceSignature* signature;
    std::vector<std::size_t> named_slots;

    [[nodiscard]] const TypeName& InputAt(std::size_t index) const {
      const auto& parameters = signature->parameters;
      const auto positional = parameters.size() - named_slots.size();
      return parameters[index < positional ? index : named_slots[index - positional]].type;
    }
  };
  enum class OverloadContext : std::uint8_t { Independent, Reader, Callback };
  void RegisterStaticOverload(const ClassInfo& owner, const Function& declaration);
  [[nodiscard]] OverloadSet StaticOverloads(std::string_view owner, std::string_view name) const;
  [[nodiscard]] static OverloadSelection SelectOverload(OverloadSet overloads,
                                                        std::size_t type_argument_count);
  [[nodiscard]] bool CanCheckMemberValue(const Expression& member, const Type* expected);
  [[nodiscard]] static std::optional<std::size_t> OverloadArity(OverloadSet overloads,
                                                                std::size_t type_argument_count);
  [[nodiscard]] static bool AcceptsLambdaArity(const Function& lambda, std::size_t count);
  [[nodiscard]] static bool AcceptsDeclaredCallbackArity(const FunctionInfo& declaration,
                                                         std::size_t count);
  [[nodiscard]] const FunctionInfo* FindFunction(std::string_view name) const;
  [[nodiscard]] const FunctionInfo* DeclaredCallback(const Expression& expression) const;
  [[nodiscard]] Type CallbackTypeForArity(const FunctionInfo& declaration, std::size_t count);
  [[nodiscard]] bool AcceptsOverloadCallback(const Expression& expression, std::size_t count);
  std::optional<BoundOverload> BindOverloadCall(const Function& declaration,
                                                const Expression& call);
  [[nodiscard]] static OverloadContext ClassifyOverloadInput(const TypeName& pattern,
                                                             const Expression& expression,
                                                             const FunctionInfo* declared);
  [[nodiscard]] TypeName DescribeCallbackInput(const Expression& expression,
                                               const FunctionInfo* declared,
                                               std::size_t count);
  [[nodiscard]] bool MatchesOverloadEvidence(const BoundOverload& candidate,
                                             const Expression& call);
  CheckStatus FilterOverloadCall(std::vector<const Function*>& candidates, const Expression& call);
  CheckStatus FilterOverloadArguments(std::vector<BoundOverload>& candidates,
                                      const Expression& call);
  void FilterOverloadValue(std::vector<const Function*>& candidates, const Type& expected);
  Type CheckStaticOverload(const ClassInfo& owner,
                           OverloadSet overloads,
                           const Expression& member,
                           const Expression* call,
                           const Type* expected);
  std::optional<Type> CheckStaticMethod(const ClassInfo& owner,
                                        const Expression& member,
                                        const Expression* call,
                                        const Type* expected);
  std::optional<Type> CheckDeclaredMethod(
      const absl::flat_hash_map<std::string, MethodTemplate>& templates,
      const absl::node_hash_map<std::string, FunctionInfo>& methods,
      const Expression& member,
      const Expression* call,
      const Type* expected,
      MethodAccess access);
  std::optional<Type> CheckMethodApplication(
      const absl::flat_hash_map<std::string, MethodTemplate>& methods,
      const Expression& member,
      const Expression* call,
      const Type* expected,
      MethodAccess access);
  void RecordMethodReference(const Expression& member,
                             const Expression* call,
                             MethodAccess access,
                             MemberReference target);
  CheckStatus CheckMethodStorage(MemberStorage storage,
                                 MethodAccess access,
                                 SourceLocation location);
  Type CheckGenericMethod(const MethodTemplate& method,
                          const Expression& member,
                          const Expression* call,
                          const Type* expected,
                          MethodAccess access);
  std::expected<MemberReference, Diagnostic> MaterializeMethod(const MethodTemplate& method,
                                                               std::span<const TypeName> arguments,
                                                               SourceLocation location);
  std::optional<std::vector<Type>> ApplyMethod(const MethodTemplate& method,
                                               std::span<const TypeName> arguments,
                                               SourceLocation location);
  void RegisterMethodApplications();
  void QueueMethodBinding(const ClassInfo& owner,
                          const std::string& contract,
                          const Function& method);
  void DrainMethodBindings();
  void RegisterDispatchImplementer(ClassInfo& owner, const std::string& contract);
  void RegisterClassDispatch(ClassInfo& owner);
  void RestoreMethodSpecializations(std::span<const GenericSpecialization> retained);
  void CheckReflectionSelections(const Program& program);
  void CheckAttributes(const Program& program);
  void CheckClassAttributes(const Class& owner, const Type& type);
  void CheckInterfaceAttributes(const Interface& owner, const Type& type);
  void CheckMethodAttributes(
      std::span<const Function> methods,
      const Type& type,
      const absl::node_hash_map<std::string, FunctionDescriptor>& signatures);
  void CheckInterfaceTemplateAttributes(const Interface& owner, const Type& type);
  void CheckTopLevelFunctionAttributes(const Function& function);
  void CheckAttributeTarget(std::span<const Attribute> attributes,
                            const Type& type,
                            const void* target,
                            const std::optional<ReflectionMemberBinding>& member = std::nullopt);
  std::optional<AttributeBinding> BindAttribute(const Attribute& attribute);
  std::optional<AttributeBinding> ResolveAttribute(const Attribute& attribute);
  using AttributeArguments = absl::flat_hash_map<std::string_view, const Expression*>;
  void BindAttributeFields(const ClassInfo& owner,
                           const AttributeArguments& arguments,
                           SourceLocation location,
                           std::span<AttributeValue> values);
  void RegisterAttributeReflection(const Type& type,
                                   const std::optional<ReflectionMemberBinding>& member);
  enum class AttributeValueSource : std::uint8_t { Argument, Default };
  std::optional<AttributeValue> AttributeData(const Expression& expression,
                                              const Type& expected,
                                              AttributeValueSource source);
  [[nodiscard]] bool IsAttributeSubtype(const Type& type, std::string_view base) const;
  bool CanRepeatAttribute(const Type& type);
  void ResolveNominalArguments(const Program& program);
  struct ReflectionDeclarations;
  void BindReflectionMembers(ReflectionBinding& binding,
                             std::span<const ReflectionMemberSelection> members,
                             const ReflectionDeclarations& declarations);
  std::optional<ReflectionMemberBinding> BindReflectionMethod(
      const Type& owner,
      const ReflectionMemberSelection& selection,
      const Function& declaration);
  TypeInference MakeInference(std::span<const TypeParameter> parameters);
  void DiagnoseInferenceFailure(const TypeInference::Failure& failure, SourceLocation location);
  std::vector<TypeName> ProjectSupertypes(const Projection& projection) override;
  [[nodiscard]] bool IsStaticSubtype(const TypeName& subtype, const TypeName& supertype) override;
  [[nodiscard]] bool CanBindType(const TypeName& destination, const TypeName& source) override;
  void SetConstructorParameters(const Class& owner, InferenceSignature& source);
  absl::node_hash_map<const Class*, InferenceSignature> constructor_parameters_;
  std::optional<std::vector<TypeName>> InferFunctionValue(const InferenceSignature& source,
                                                          const Expression& callee,
                                                          const Type* expected);
  enum class CallbackArity : std::uint8_t { Exact, Prefix };
  enum class InferenceCallbacks : std::uint8_t { Exact, Prefix, AdaptDeclaredArity };
  enum class CallbackPresence : std::uint8_t { Required, Optional };
  enum class CallbackParameters : std::uint8_t { Assignable, ExceptionFilter };
  std::optional<InferredCall> InferInvocation(
      const InferenceSignature& source,
      const Expression& expression,
      const Type* expected,
      std::span<const TypeName> explicit_arguments = {},
      InferenceCallbacks callbacks = InferenceCallbacks::Exact);
  std::optional<TypeInference> CreateInference(const InferenceSignature& source,
                                               SourceLocation location,
                                               const Type* expected,
                                               std::span<const TypeName> explicit_arguments);
  void ConstrainInferenceContext(TypeInference& inference,
                                 const TypeName& result,
                                 const Type* expected);
  Type RecordDynamicOperands(const Expression& expression, const Type& left, const Type& right);
  [[nodiscard]] static bool IsThrowable(const Type& type);
  Type InferFutureResult(const Expression& expression,
                         TypeInference& inference,
                         const Type* actual);
  std::optional<TypeInference> CreateFutureInference(const Expression& expression,
                                                     const Type* expected);
  Type ResolveInferenceContext(const TypeName& pattern, const TypeInference& inference);
  enum class OmittedLambdaContext : std::uint8_t { Absent, Present, Inferred };
  OmittedLambdaContext VisitOmittedLambdaContexts(const Expression& expression,
                                                  const TypeName& pattern,
                                                  TypeInference* inference);
  OmittedLambdaContext VisitOmittedLambdaBranches(const Expression& expression,
                                                  const TypeName& pattern,
                                                  TypeInference* inference);
  OmittedLambdaContext VisitOmittedLambdaArray(const Expression& expression,
                                               const TypeName& pattern,
                                               TypeInference* inference);
  OmittedLambdaContext VisitOmittedLambdaMap(const Expression& expression,
                                             const TypeName& pattern,
                                             TypeInference* inference);
  void VisitOmittedLambdaChild(const Expression* child,
                               const TypeName& pattern,
                               TypeInference* inference,
                               OmittedLambdaContext& outcome);
  void ConstrainOmittedLambdaReturn(const Expression& expression,
                                    const TypeName& returned,
                                    TypeInference& inference);
  struct DeferredInferenceArgument final {
    Refinements snapshot;
    OmittedLambdaContext omitted = OmittedLambdaContext::Absent;
  };
  std::optional<Type> CheckDeferredInferenceArgument(const Expression& expression,
                                                     const TypeName& pattern,
                                                     TypeInference& inference,
                                                     InferenceCallbacks callbacks,
                                                     DeferredInferenceArgument& deferred);
  std::vector<std::optional<Type>> CheckInferenceArguments(
      std::span<const Expression* const> expressions,
      std::span<const TypeName> patterns,
      TypeInference& inference,
      InferenceCallbacks callbacks);
  Type CheckInferenceArgument(const Expression& expression,
                              const TypeName& pattern,
                              const Type& context,
                              TypeInference& inference,
                              InferenceCallbacks callbacks);
  Type InferContextualCallback(const Expression& expression,
                               const TypeName& pattern,
                               TypeInference& inference);
  Type InferConstruction(const Expression& expression,
                         const Type* expected,
                         std::string_view name,
                         std::span<const TypeParameter> parameters);
  [[nodiscard]] bool CanCheckExpression(const Expression& expression, const Type* expected);
  [[nodiscard]] bool CanInferGenericInvocation(const Expression& expression,
                                               const Type* expected,
                                               const InferenceSignature& source);
  [[nodiscard]] static bool HasReactiveReadPattern(const TypeName& pattern,
                                                   const TypeInference* inference);
  bool CanInferInvocation(const Expression& expression, const Type* expected);
  [[nodiscard]] InferenceMember InferenceMethod(const Expression& member);
  [[nodiscard]] Type InferenceReceiver(const Expression& expression);
  void PrepareInferenceReceiver(const Expression& expression);
  void PrepareInferenceMemberReceiver(const Expression& expression);
  enum class InferenceInput : std::uint8_t { Value, Reader };
  Type PrepareInferenceExpression(const Expression& expression,
                                  InferenceInput input = InferenceInput::Value);
  [[nodiscard]] std::optional<std::size_t> CallbackParameterCount(const Expression& expression);
  Type CheckCallback(const Expression& expression,
                     FunctionInfo context,
                     CallbackArity arity = CallbackArity::Exact,
                     CallbackPresence presence = CallbackPresence::Required,
                     CallbackParameters parameters = CallbackParameters::Assignable);
  void CheckCallbackContract(const Expression& expression,
                             const Type& actual,
                             const FunctionInfo& context,
                             CallbackArity arity,
                             CallbackParameters parameters);
  void CheckBooleanOperand(const Expression& expression,
                           const Type& type,
                           std::string_view message);
  void CollectTypes(const Program& program);
  void CollectClassType(const Program& program, const Class& declaration);
  void ResolveStructLayouts();
  void ResolveStructLayout(const ClassInfo& owner,
                           absl::flat_hash_set<std::string_view>& visiting,
                           absl::flat_hash_set<std::string_view>& complete);
  struct StructMemberField final {
    const ClassInfo::Field* field;
    const Type* receiver;
  };
  [[nodiscard]] std::optional<StructMemberField> FindStructMemberField(
      const Expression& expression) const;
  void CheckStructWriteTarget(const Expression& target);
  [[nodiscard]] bool IsMutableStructPlace(const Expression& expression) const;
  void ResolveDeclarations(const Program& program);
  void DeclareGlobals(const Program& program);
  void ResolveGlobals(const Program& program);
  Type ResolveGlobal(const std::string& name);
  Type CheckGlobalInitializer(const Global& declaration, const Type* expected);
  void ResolveClass(const Class& declaration, ClassInfo& info);
  void ResolveClassRelations(const Class& declaration, ClassInfo& info);
  void ResolveClassMembers(const Class& declaration, ClassInfo& info);
  void ResolveClassMethods(const Class& declaration, ClassInfo& info);
  void ResolveClassMethod(const Function& method, ClassInfo& info);
  void MergeAccessor(FunctionInfo& existing, const FunctionInfo& incoming, SourceLocation location);
  void CheckAccessor(const Function& method, const FunctionInfo& signature);
  void ResolveClassConstructor(const Class& declaration, ClassInfo& info);
  struct IncompleteConstructor final {
    ClassInfo* owner = nullptr;
    std::vector<const Expression*> calls;
    std::vector<ClassInfo*> derived;
    bool check_interfaces = false;
  };
  void FinishClassContracts(ClassInfo& info, const ClassInfo* base);
  absl::node_hash_map<const FunctionInfo*, IncompleteConstructor> incomplete_constructors_;
  void ResolveConstructorArgumentType(ClassInfo& owner, std::size_t index);
  Diagnostics ConstructorDiagnostics(const ClassInfo& receiver,
                                     const Class& source,
                                     const ClassInfo& owner);
  void CheckInheritedConstructorInitialization();
  FunctionInfo ResolveGeneratedConstructor(const Class& declaration,
                                           ClassInfo& info,
                                           const ClassInfo* base);
  FunctionInfo ResolveExplicitConstructor(const Class& declaration,
                                          ClassInfo& info,
                                          const ClassInfo* base);
  std::pair<FunctionInfo::Parameter, ClassInfo::ConstructorBinding> ResolveConstructorBinding(
      const Parameter& parameter,
      const ClassInfo& owner,
      const ClassInfo* base);
  void ResolveField(const Field& field, ClassInfo& info);
  Type InferFieldType(const ClassInfo& owner, const Field& field);
  Type FieldValueType(const ClassInfo::Field& field);
  Type CheckInferredDeclarationType(const Expression& initializer, const Type& type);
  Type CheckDeclarationValueType(const Expression& initializer, const Type& type);
  void RecordInferredDeclarationType(SourceLocation location, const Type& type);
  absl::flat_hash_map<SourceLocation, TypeName> inferred_declaration_types_;
  Type CheckFieldInitializer(const ClassInfo& owner, const Field& field, const Type* expected);
  absl::flat_hash_set<const Field*> resolving_fields_;
  absl::flat_hash_set<const Field*> inferred_fields_;
  absl::flat_hash_set<const Expression*> reactive_list_literals_;
  void ResolveInterfaces(const Program& program);
  void CheckImplementations(const Program& program);
  [[nodiscard]] static bool MatchesImplementationSignature(const FunctionInfo& implementation,
                                                           const FunctionInfo& signature);
  [[nodiscard]] bool IsMatchingGenericSignature(const Function& implementation,
                                                const Function& signature);
  void MergeInheritedMembers(ClassInfo& info, const ClassInfo& base);
  static FunctionInfo AccessorSignature(const FunctionInfo& method, DeclarationKind kind);
  void CheckOverrides(const ClassInfo& info);
  void CheckOverride(const Function& method, const ClassInfo* base);
  void CheckGenericOverride(const Function& method, const ClassInfo* base);
  void MergeBaseClass(std::string_view name);
  void CheckFunction(const Function& function, const ClassInfo* owner);
  void CheckFunctionBody(const Function& function,
                         const FunctionInfo& function_info,
                         const ClassInfo* owner);
  void CheckGeneratedFunction(std::size_t index, const ClassInfo* access_owner = nullptr);
  Type CheckConstructorValue(const Expression& expression,
                             const ClassInfo& constructor,
                             const Type* expected);
  void DeclareFunctionParameters(const Function& function,
                                 const FunctionInfo& signature,
                                 BindingKind kind);
  void CheckFieldInitializers(const Class& owner, const ClassInfo& info);
  void CheckAccess(Visibility visibility, std::string_view owner, SourceLocation location);
  [[nodiscard]] const ClassInfo* StaticOwner(const Expression& member) const;
  StatementFlow CheckStatement(const Statement& statement, const Type& return_type);
  enum class ConditionEvaluation : std::uint8_t { Source, Specialized };
  [[nodiscard]] ConditionTruth EvaluateCondition(
      const Expression& expression,
      ConditionEvaluation evaluation = ConditionEvaluation::Source) const;
  [[nodiscard]] ConditionTruth EvaluateTypeTest(const Type& source, const Type& target) const;
  [[nodiscard]] ConditionTruth EvaluateNonNullTypeTest(const Type& source,
                                                       const Type& target) const;
  [[nodiscard]] bool ExpressionCanComplete(const Expression& expression) const;
  [[nodiscard]] bool BinaryExpressionCanComplete(const Expression& expression) const;
  void RecordExpressionType(const Expression& expression, const Type& type);
  static StatementFlow MergeBranches(StatementFlow left, StatementFlow right);
  StatementFlow CheckBlock(const Statement& statement, const Type& return_type);
  StatementFlow CheckSequence(const Statement& statement, const Type& return_type);
  StatementFlow CheckScopedStatement(const Statement& statement, const Type& return_type);
  StatementFlow CheckTry(const Statement& statement, const Type& return_type);
  Type CheckArrayMethod(const Expression& expression, const Type& receiver, const Type* expected);
  Type CheckArrayAlgorithm(const Expression& expression,
                           const Type& receiver,
                           ArrayAlgorithm algorithm,
                           const Type* expected);
  Type CheckArrayAlgorithmResult(ArrayAlgorithm algorithm,
                                 const Type& method_result,
                                 SourceLocation location,
                                 const Type& callback_result);
  Type CheckArrayAlgorithmCallback(const Expression& expression,
                                   const Type& actual,
                                   const FunctionInfo& context,
                                   const Type& element,
                                   ArrayAlgorithm algorithm,
                                   const Type& result);
  Type CheckExpression(const Expression& expression, const Type* expected);
  Type CheckValueExpression(const Expression& expression, const Type* expected = nullptr);
  Type CheckOperandCapability(const Expression& operand, const Type* expected = nullptr);
  [[nodiscard]] std::optional<Type> ReactiveReadCapability(const Type& type);
  Type ReadReactiveValue(const Expression& expression, const Type& type);
  Type RecordReactiveLoad(const Expression& expression, const Type& reader);
  struct ReactiveReadExpectation final {
    const Type* type;
    const Type* payload;
  };
  Type CheckExpressionCore(const Expression& expression,
                           const Type* expected,
                           ReactiveReadExpectation read = {});
  Type CheckReactiveRead(const Expression& expression, ReactiveReadExpectation read);
  Type ReactiveReadType(const Type& payload);
  [[nodiscard]] const Type& ReactiveReadPayload(const Type& type) const;
  [[nodiscard]] ReactiveReadExpectation MakeReactiveReadExpectation(const Type& expected) const;
  [[nodiscard]] static bool IsReactiveReadPattern(const TypeName& pattern);
  [[nodiscard]] bool IsForwardedReader(const Type& actual, const Type* expected);
  [[nodiscard]] bool HasKnownReaderResult(const Expression& expression, const Type* expected);
  [[nodiscard]] const Type* FindReaderReceiver(const Expression& expression) const;
  [[nodiscard]] static const Type* ProjectReactiveReadContext(ReactiveReadExpectation read,
                                                              const InferenceSignature* source);
  void RegisterReactiveRead(const Expression& expression,
                            const Type& type,
                            std::vector<Capture> captures);
  void RegisterReactiveGetter(const Expression& expression,
                              const Type& type,
                              Type::Kind actual_kind,
                              const Type& payload,
                              std::vector<Capture> captures);
  Type CheckExpressionType(const Expression& expression,
                           const Type* expected,
                           ReactiveReadExpectation read);
  Type CompleteExpressionCheck(const Expression& expression, Type type);
  Type CheckLambda(const Expression& expression, const Type* expected);
  Type CheckLambdaWithSignature(const Expression& expression, const FunctionInfo* context);
  ClosureDescriptor& CheckLambdaBody(const Expression& expression, const FunctionInfo* context);
  void InferLambdaReturn(const Statement& statement);
  struct PredicateScope final {
    std::uint32_t binding;
    Type original;
    std::optional<Type> matched;
    std::optional<Type> unmatched;
    bool assigned = false;
  };
  void BeginPredicate(const Function& function, const FunctionInfo& signature);
  [[nodiscard]] static bool CanInferPredicate(const Function& function,
                                              const FunctionInfo& signature);
  void RecordPredicateReturn(const Expression& expression);
  [[nodiscard]] std::optional<Type> PredicateUpperBound(const Type& first,
                                                        const Type& second) const;
  struct PredicateResult final {
    std::optional<Type> matched;
    std::optional<Type> unmatched;
  };
  PredicateResult FinishPredicate();
  std::optional<Type> ResolvePredicate(const FunctionInfo& signature, ConditionTruth outcome);
  std::optional<PredicateScope> predicate_scope_;
  absl::flat_hash_set<const Statement*> checking_function_bodies_;
  absl::flat_hash_map<const Statement*, const Function*> predicate_declarations_;
  absl::flat_hash_map<const Statement*, PredicateResult> function_predicates_;
  Type CheckTypeOperation(const Expression& expression);
  std::optional<Type> CheckGenericTypeTest(const Expression& expression,
                                           Type& source,
                                           Type& target);
  enum class MatchPhase : std::uint8_t { Prepare, Complete };
  void EnsurePreparedMatch(const Expression& expression);
  Type CheckMatch(const Expression& expression,
                  const Type* expected,
                  MatchPhase phase = MatchPhase::Complete,
                  ReactiveReadExpectation read = {});
  std::vector<std::size_t> MatchResultOrder(const Expression& expression,
                                            const Type* expected,
                                            MatchPhase phase);
  struct MatchCoverage final {
    absl::flat_hash_set<std::string> labels;
    bool null = false;
    bool values = false;
  };
  [[nodiscard]] static bool IsMatchComplete(const Type& selector, const MatchCoverage& coverage);
  Type CheckMatchPattern(const MatchArm& arm, const Type& selector, MatchCoverage& coverage);
  void CheckMatchConstant(const MatchArm& arm, const Type& base, MatchCoverage& coverage);
  struct MatchResults final {
    Type type;
    std::vector<std::pair<const Expression*, Type>> deferred;
    const Type* expected;
    ReactiveReadExpectation read;
  };
  void CheckMatchResult(const Expression& expression, MatchResults& results);
  void MergeMatchResult(SourceLocation location,
                        const Type& arm_type,
                        const Type* expected,
                        Type& result);
  Type CompleteMatchResults(MatchResults& results);
  struct PreparedMatchArm;
  Type EnterPreparedMatchArm(const Expression& selector, PreparedMatchArm prepared);
  Type EnterMatchArm(const Expression& selector_expression,
                     const MatchArm& arm,
                     const Type& selector,
                     MatchCoverage& coverage,
                     PreparedMatchArm* prepared);
  void RefineMatchOperand(const Expression& selector, const Type& narrowed);
  Type CheckCollectionConstruction(const Expression& expression, const Type* expected);
  Type CheckCollectionMethod(const Expression& expression, const Type& receiver);
  std::optional<BuiltinMethod> ResolveCollectionMethod(const Type& receiver, std::string_view name);
  Type ResolveGenericType(const TypeName& source);
  Type NullableType(Type type);
  Type FunctionType(const FunctionInfo& signature);
  Type FunctionType(std::span<const FunctionInfo::Parameter> parameters,
                    const Type& return_type,
                    const std::optional<Type>& narrowed_parameter,
                    const std::optional<Type>& false_narrowed_parameter);
  Type RegisterFunctionType(Type type,
                            std::span<const FunctionInfo::Parameter> parameters,
                            const Type& return_type,
                            const std::optional<Type>& narrowed_parameter = std::nullopt,
                            const std::optional<Type>& false_narrowed_parameter = std::nullopt);
  Type FunctionValueType(const FunctionInfo& signature, const Type* expected);
  Type FunctionValueType(const FunctionInfo& signature,
                         const FunctionInfo& context,
                         const std::optional<Type>& narrowed_parameter,
                         const std::optional<Type>& false_narrowed_parameter);
  static void ApplyIntrinsicDefaults(const Function& function, FunctionInfo& info);
  void CaptureLocal(const Expression& expression, const LocalBinding& binding);
  void TrackMutableCapture(std::uint32_t binding, const Type& type, Reactivity reactivity);
  Type CheckCall(const Expression& expression, const Type* expected);
  Type CheckNamedCall(const Expression& expression, const Type* expected);
  Type CheckFutureCall(const Expression& expression, const Type* expected);
  Type AwaitedType(const Type& operand);
  Type MakeFutureType(const Expression& expression, const Type& element);
  Type CheckFutureAggregation(const Expression& expression, const Type* expected);
  Type ProjectFutureAggregationContext(const Expression& expression, const Type* expected);
  Type ProjectFutureArrayElement(const Expression& expression, const Type& values);
  Type CheckFutureComputation(const Expression& expression, const Type* expected);
  Type CheckFutureValueFactory(const Expression& expression, const Type* expected);
  Type CheckAsyncConstruction(const Expression& expression, const Type* expected);
  Type CheckAsyncMethod(const Expression& expression, const Type& receiver);
  Type CheckCompleterMethod(const Expression& expression, const Type& receiver);
  Type CheckFutureCallback(const Expression& expression, const Type& receiver);
  Type CheckFutureTimeout(const Expression& expression, const Type& receiver);
  Type AddThenError(const Expression& expression,
                    FunctionInfo& signature,
                    const Type& on_value,
                    std::vector<std::optional<Type>>& checked);
  void AddFutureCleanup(const Expression& expression,
                        FunctionInfo& signature,
                        const Type& element,
                        std::vector<std::optional<Type>>& checked);
  Type CheckTimerFactory(const Expression& expression);
  Type CheckAsyncProperty(const Expression& expression, const Type& receiver);
  [[nodiscard]] bool IsVoidCallbackResult(const Type& type) const;
  Type CheckAsyncCallback(const Expression& expression,
                          std::span<const Type> parameters,
                          CallbackPresence presence = CallbackPresence::Required,
                          CallbackParameters contract = CallbackParameters::Assignable);
  std::optional<Type> CheckOptionalAsyncCallback(
      const Expression& expression,
      std::string_view name,
      std::size_t position,
      std::span<const Type> parameters,
      std::vector<std::optional<Type>>& checked,
      CallbackParameters contract = CallbackParameters::Assignable);
  Type RegisterAsyncCall(const Expression& expression,
                         AsyncCallDescriptor descriptor,
                         std::span<const std::optional<Type>> checked = {});
  Type CheckSleepCall(const Expression& expression);
  Type CheckIndirectCall(const Expression& expression, const Type& type);
  Type CheckDynamicCall(const Expression& expression);
  Type CheckStaticCall(const Expression& expression, const ClassInfo& owner, const Type* expected);
  Type CheckSuperMethodCall(const Expression& expression, const Type* expected);
  Type CheckSuperMember(const Expression& expression, const Type* expected);
  Type CheckClassMember(const Expression& expression, const ClassInfo& owner, const Type* expected);
  const ClassInfo* CheckSuperClass(SourceLocation location);
  Type CheckMethodReceiver(const Expression& expression,
                           const Type& receiver,
                           const Type* expected);
  Type CheckInstanceCall(const Expression& expression, const Type& object, const Type* expected);
  enum class MemberWrite : std::uint8_t { Assignment, Mutation };
  void CheckMemberAssignment(const Expression& member, MemberWrite mode = MemberWrite::Mutation);
  void CheckInstanceMemberAssignment(const Expression& member,
                                     const ClassInfo& owner,
                                     MemberWrite mode);
  CheckStatus CheckConstFieldAssignment(const Expression& member,
                                        const ClassInfo::Field& field,
                                        MemberWrite mode);
  Type CheckFunctionCall(const FunctionInfo& function,
                         const Expression& expression,
                         std::span<const std::optional<Type>> checked_arguments = {},
                         CallArgumentNames argument_names = CallArgumentNames::Declared);
  Type CheckCallArgument(const CallArgument& argument,
                         const FunctionInfo::Parameter& parameter,
                         std::optional<Type> checked);
  std::optional<std::size_t> CallParameterIndex(const FunctionInfo& function,
                                                const CallArgument& argument,
                                                std::size_t positional);
  Type CheckClassConstruction(const ClassInfo& class_info,
                              const Expression& expression,
                              std::span<const std::optional<Type>> checked_arguments = {});
  Type CheckMemberAccess(const Expression& expression, const Type* expected);
  Type CheckStaticMember(const Expression& expression,
                         const ClassInfo& owner,
                         const Type* expected);
  Type CheckObjectMember(const Expression& expression, const Type& object, const Type* expected);
  Type CheckMemberReceiver(const Expression& member);
  Type CheckAccessReceiver(const Expression& receiver, const Expression& access);
  Type CheckNullSafeChain(const Expression& expression, const Type* expected);
  [[nodiscard]] Refinements::Checkpoint BeginGuardedAccess(const Expression& receiver,
                                                           Type type,
                                                           const Expression& access);
  Type ResolvePrivateReceiver(const Expression& member, Type receiver);
  Type CheckBuiltinMethodValue(const Expression& expression,
                               const Type& receiver,
                               const Type* expected);
  std::optional<FunctionInfo> InferAsyncMethod(const Type& receiver, std::string_view name);
  std::optional<FunctionInfo> InferBuiltinMethod(const Type& receiver, std::string_view name);
  Type GenerateBuiltinMethod(const Expression& expression,
                             const Type& receiver,
                             const FunctionInfo& signature);
  enum class VoidTypePolicy : std::uint8_t { Allowed, Forbidden };
  Type ResolveType(const TypeName& type_name, VoidTypePolicy void_type);
  Type ResolveType(std::string_view name, SourceLocation location, VoidTypePolicy void_type);
  Type ResolveWrappedValueType(const TypeName& type_name);
  Type ResolveNamedType(const TypeName& type_name);
  Type ResolveFunctionType(const TypeName& type_name);
  Type ArrayType(const Type& element);
  Type ReactiveListType(const Type& element);
  void PreferReactiveListLiterals(const Expression& expression);
  Type LookupName(const Expression& expression, const Type* expected);
  std::optional<Type> ResolveConstructibleAlias(std::string_view name, SourceLocation location);
  [[nodiscard]] const LocalBinding* LookupLocal(std::string_view name) const;
  [[nodiscard]] ValueBinding LookupValueBinding(std::string_view name) const;
  void BeginScope();
  void EndScope();
  const LocalBinding* DeclareLocal(std::string_view name,
                                   const Type& type,
                                   SourceLocation location,
                                   BindingKind kind = BindingKind::Mutable,
                                   const void* declaration = nullptr,
                                   Reactivity reactivity = Reactivity::None);
  [[nodiscard]] static bool IsAssignable(const Expression& expression);
  // 静态可证明的类型关系：身份、可空提升、class 继承、显式 implements、参数上界与 Future 载荷契约。
  // 不含 dynamic 边界；约束证明只使用此关系，普通赋值另外接受受检查的 dynamic 转换。
  [[nodiscard]] bool IsSubtype(const Type& subtype, const Type& supertype) const;
  [[nodiscard]] bool IsFunctionSubtype(const Type& subtype, const Type& supertype) const;
  [[nodiscard]] bool IsSubtypeThroughParents(Type current, const Type& supertype) const;
  [[nodiscard]] bool IsClassSubtype(std::string_view subtype, const Type& supertype) const;
  enum class ParentNullability : std::uint8_t { Declared, Nullable, NonNullable };
  [[nodiscard]] static ParentNullability ParentNullabilityFor(const Type& subtype);
  [[nodiscard]] static Type ParentType(Type parent, ParentNullability nullability);
  void AppendDirectSupertypes(const Type& type, std::vector<Type>& result) const;
  [[nodiscard]] bool CanAssign(const Type& target, const Type& value) const;
  void RecordConversion(const Expression& expression, const Type& target, const Type& actual);
  void DiagnoseDynamicConversion(const Expression& expression,
                                 const Type& target,
                                 const Type& actual);
  [[nodiscard]] static Type NonNullable(Type type);
  void RefineCondition(const Expression& condition, ConditionTruth outcome);
  Refinements::Checkpoint BeginClosureRefinements();
  Refinements::Checkpoint BeginRefinedBranch(const Expression& condition, ConditionTruth truth);
  template <typename Check>
  auto CaptureRefinedBranch(const Expression& condition, ConditionTruth truth, const Check& check) {
    const auto checkpoint = BeginRefinedBranch(condition, truth);
    if constexpr (std::is_void_v<std::invoke_result_t<Check>>) {
      check();
      return refinements_.Capture(checkpoint);
    } else {
      auto result = check();
      return std::pair{std::move(result), refinements_.Capture(checkpoint)};
    }
  }
  [[nodiscard]] ConditionFacts CaptureCondition(const Expression& expression);
  void RefineNullComparison(const Expression& condition, ConditionTruth outcome);
  void RefinePredicateCall(const Expression& condition, ConditionTruth outcome);
  void RefineAlternatives(const Expression& condition, ConditionTruth outcome);
  void RefineTypeTest(const Expression& condition, ConditionTruth outcome);
  void RefineAssignedLocal(const LocalBinding& binding, const Type& value);
  void DiagnoseOperandMismatch(const Expression& operand,
                               const Type& type,
                               std::string_view message);
  void DiagnoseBinaryOperandMismatch(const Expression& expression,
                                     const Type& left,
                                     const Type& right,
                                     std::string_view message);
  void InvalidateAssignments(const Statement& statement);
  void InvalidateAssignments(const Expression& expression);
  struct AssignmentEffects final {
    explicit AssignmentEffects(const TypeChecker& source) : checker(&source) {}
    [[nodiscard]] bool MayReadReactive(const Expression& expression) const;
    const TypeChecker* checker;
    absl::flat_hash_set<std::string_view> names;
    bool may_call = false;
    bool may_compute = false;
    bool changes_reactive = false;
  };
  class LoopAssignments final {
   public:
    LoopAssignments(const Statement& statement, const TypeChecker& checker)
        : statement_(&statement), checker_(&checker) {}
    const AssignmentEffects& Body();
    const AssignmentEffects& Whole();

   private:
    const Statement* statement_;
    const TypeChecker* checker_;
    std::optional<AssignmentEffects> body_;
    std::optional<AssignmentEffects> whole_;
  };
  static void CollectAssignments(const Statement& statement, AssignmentEffects& effects);
  static void CollectAssignments(const Expression& expression, AssignmentEffects& effects);
  void InvalidateAssignments(const AssignmentEffects& effects);
  void InvalidateCapturedRefinements();
  [[nodiscard]] bool CanInvalidateComputed(const Expression& target) const;
  void InvalidateReactiveWrite(const Expression& target);
  [[nodiscard]] static bool IsNumeric(const Type& type);
  [[nodiscard]] static bool IsValid(const Type& type);
  // 诊断中的类型文本；类型参数显示源码名字，不暴露规范身份。
  [[nodiscard]] std::string TypeNameFor(const Type& type) const;

  Type CheckBindingInitializer(const Expression& expression,
                               Reactivity reactivity,
                               const Type* expected);
  void CheckVariableDeclaration(const Statement& statement);

  void CheckReturn(const Statement& statement, const Type& return_type);
  void CheckVoidReturn(const Statement& statement, const Type& return_type);

  StatementFlow CheckIf(const Statement& statement, const Type& return_type);

  StatementFlow CheckWhile(const Statement& statement, const Type& return_type);
  StatementFlow CheckLoopExit(const Statement& statement,
                              ConditionTruth condition,
                              StatementFlow body);

  StatementFlow CheckFor(const Statement& statement, const Type& return_type);
  StatementFlow CheckForEach(const Statement& statement, const Type& return_type);
  StatementFlow CheckSwitch(const Statement& statement, const Type& return_type);
  [[nodiscard]] std::optional<ConstantValue> EvaluateConstant(const Expression& expression) const;
  [[nodiscard]] std::optional<ConstantValue> EvaluateUnaryConstant(
      const Expression& expression) const;
  [[nodiscard]] std::optional<ConstantValue> EvaluateBinaryConstant(
      const Expression& expression) const;
  [[nodiscard]] static std::string ConstantKey(const ConstantValue& value);
  struct EnumMember final {
    Type type;
    std::optional<std::int64_t> constant;
  };
  [[nodiscard]] std::optional<EnumMember> ResolveUnqualifiedEnumMember(
      const Expression& expression) const;
  enum class ConstantLabelKind : std::uint8_t { Switch, Match };
  CheckStatus CheckConstantLabel(const Expression& label,
                                 const Type& selector_type,
                                 absl::flat_hash_set<std::string>& labels,
                                 SourceLocation location,
                                 ConstantLabelKind kind);

  Type CheckIntegerLiteral(const Expression& expression);

  Type CheckIndex(const Expression& expression);
  Type CheckArrayLiteral(const Expression& expression, const Type* expected);
  Type CheckArrayElements(const Expression& expression, Type element_type);
  enum class LiteralContext : std::uint8_t { Inferred, Expected };
  struct LiteralElementLabels final {
    std::string_view subject;
    std::string_view void_error;
  };
  void CheckLiteralElement(const Expression& element,
                           Type& target,
                           LiteralContext context,
                           LiteralElementLabels labels);
  Type CheckMapLiteral(const Expression& expression, const Type* expected);

  Type CheckUnary(const Expression& expression);
  Type CheckConditional(const Expression& expression,
                        const Type* expected,
                        ReactiveReadExpectation read);
  void ReadMixedConditionalBranch(std::span<const Expression* const, 2> branches,
                                  std::span<std::pair<Type, RefinementDelta>, 2> checked,
                                  std::size_t branch);
  Type MergeConditionalTypes(const Expression& expression,
                             const Type& when_true,
                             const Type& when_false,
                             const Type* expected);

  Type CheckBinary(const Expression& expression, const Type* expected);
  Type CheckCoalesce(const Expression& expression, const Type* expected);
  Type CheckEqualityOperands(const Expression& expression);
  [[nodiscard]] std::optional<Type> NullableReaderType(const LocalBinding* binding);
  Type CheckBinaryTypes(const Expression& expression, const Type& left, const Type& right);
  Type CheckBoundBinaryTypes(const Expression& expression, const Type& left, const Type& right);
  Type CheckLogicalTypes(const Expression& expression, const Type& left, const Type& right);
  Type CheckCoalesceTypes(const Expression& expression, const Type& left, const Type& right);
  Type CheckIntegerTypes(const Expression& expression, const Type& left, const Type& right);
  Type CheckRelationalTypes(const Expression& expression, const Type& left, const Type& right);
  Type CheckEqualityTypes(const Expression& expression, const Type& left, const Type& right);

  FunctionInfo ResolveSignature(const Function& function, const FunctionInfo* context = nullptr);
  FunctionInfo ResolveSignatureWithDefaults(const Function& function,
                                            const ClassInfo* owner = nullptr);
  Type ResolveParameterType(const Parameter& parameter,
                            std::size_t index,
                            const FunctionInfo* context);
  void QueueParameterInference(const Function& function,
                               FunctionInfo& signature,
                               const ClassInfo* owner = nullptr);
  void CompleteParameterInference(const FunctionInfo& signature);
  void InferDefaultParameters(const Function& function,
                              FunctionInfo& signature,
                              const ClassInfo* owner = nullptr);
  Type InferDefaultType(const Parameter& parameter);
  Type CheckParameterDefault(const Expression& initializer, const Type* expected);
  void DeclareReceiver(const Function& function, const ClassInfo& owner);
  std::uint32_t BindingIdentity(const void* declaration);
  void BindFunctionParameter(const Function& function,
                             const Parameter& parameter,
                             const Type& type,
                             BindingKind kind);
  struct PendingParameters final {
    const Function* function = nullptr;
    const ClassInfo* owner = nullptr;
  };
  absl::flat_hash_map<FunctionInfo*, PendingParameters> pending_parameters_;
  absl::flat_hash_map<const Parameter*, Type> inferred_parameters_;
  absl::flat_hash_map<const Function*, const ClassInfo*> method_default_owners_;
  absl::flat_hash_set<const Parameter*> inferring_parameters_;
  [[nodiscard]] bool CanFallThrough(const Function& function, const Type& return_type) const;
  Type CheckMethodCall(const Expression& expression, const Type* expected);
  Type CheckBuiltinCall(const Expression& expression, Builtin builtin);
  Type CheckAssignment(const Expression& expression);
  CheckStatus CheckAssignmentTarget(const Expression& target);
  void CheckBuiltinAssignment(const Expression& target);
  CheckStatus CheckReceiverNullability(const Expression& access, const Type& receiver);
  std::optional<LocalBinding> CheckAssignedBinding(const Expression& target);
  Type CheckCompoundAssignment(const Expression& expression);
  Type CheckCompoundAssignmentTypes(const Expression& expression,
                                    const Type& left,
                                    const Type& right);
  Type CheckAwait(const Expression& expression, const Type* expected);
  void RecordDeferredAwait(SourceLocation location);

  Diagnostics diagnostics_;
  ParameterUsage parameter_usage_;
  void ReportUnused(const Program& program);
  absl::flat_hash_set<std::tuple<std::uint32_t, std::uint32_t, std::uint32_t, std::string>>
      dynamic_diagnostics_;
  absl::flat_hash_map<std::string, Type> types_;
  absl::flat_hash_map<std::string, Type> array_elements_;
  absl::node_hash_map<std::string, FunctionInfo> function_types_;
  absl::flat_hash_map<std::string_view, Type> reactive_read_types_;
  absl::flat_hash_map<std::string, const Program::TypeAlias*> aliases_;
  struct LambdaScope final {
    std::size_t scope = 0;
    enum class Kind : std::uint8_t { Lambda, ReactiveRead };
    Kind kind = Kind::Lambda;
    std::optional<Type> inferred_return = std::nullopt;
    absl::flat_hash_set<std::uint32_t> captured_bindings;
    std::vector<Capture> captures;
    std::optional<SourceLocation> await_location = std::nullopt;
  };
  std::vector<LambdaScope> lambda_scopes_;
  absl::flat_hash_set<std::uint32_t> captured_mutables_;
  absl::flat_hash_set<std::uint32_t> assigned_bindings_;
  absl::flat_hash_set<std::uint32_t> unstable_captures_;
  absl::flat_hash_set<std::uint32_t> signal_bindings_;
  absl::flat_hash_set<std::uint32_t> computed_bindings_;
  CapturedDeclarations captured_declarations_;
  struct PreparedExpression final {
    Type type;
    RefinementDelta refinements;
  };
  absl::flat_hash_map<const Expression*, PreparedExpression> prepared_expressions_;
  struct PreparedMatchArm final {
    Type narrowed;
    absl::flat_hash_map<std::string, LocalBinding> scope;
  };
  absl::flat_hash_map<const Expression*, std::vector<PreparedMatchArm>> prepared_matches_;
  absl::flat_hash_map<std::uint32_t, ConstantValue> constant_bindings_;
  absl::flat_hash_map<std::string, std::int64_t> enum_values_;
  absl::flat_hash_map<std::string, std::size_t> function_value_ids_;
  absl::node_hash_map<std::string, ClassInfo> classes_;
  // 抽象应用借用完整模板体；签名声明不承担构造期间的接收者观察证明。
  absl::flat_hash_map<std::string_view, const Class*> class_definitions_;
  absl::flat_hash_set<const Class*> initialized_definitions_;
  absl::flat_hash_set<const Class*> deferred_definitions_;
  std::vector<std::string_view> initialization_receivers_;
  absl::node_hash_map<std::string, FunctionInfo> functions_;
  std::vector<absl::flat_hash_map<std::string, LocalBinding>> scopes_;
  std::size_t loop_depth_ = 0;
  std::size_t switch_depth_ = 0;
  std::uint32_t next_binding_id_ = 0;
  Refinements refinements_;
  std::span<const SourceFile> sources_;
  const ClassInfo* owner_ = nullptr;
  bool in_constructor_ = false;
  bool in_async_function_ = false;
  bool checking_definitions_ = false;
  // 名称借用规范类型名和已由 method applications 保活的 AST，覆盖整个检查过程。
  struct MethodBinding final {
    std::string_view owner;
    std::string_view contract;
    std::string_view method;
    const Function::Application* application;
    SourceLocation location;
  };
  std::vector<MethodBinding> method_bindings_;
  absl::flat_hash_set<std::tuple<std::string_view, std::string_view, std::string_view>>
      queued_method_bindings_;
  absl::flat_hash_map<std::string, std::vector<std::string>> dispatch_implementers_;
  absl::flat_hash_set<std::pair<std::string, std::string>> registered_implementers_;
  absl::flat_hash_map<std::string, GlobalDescriptor> globals_;
  absl::flat_hash_set<std::string> checking_globals_;
  absl::flat_hash_set<std::string> checked_globals_;
  absl::node_hash_map<std::string, InterfaceDescriptor> interfaces_;
  absl::node_hash_map<std::string, absl::flat_hash_map<std::string, const Function*>>
      method_applications_;
  absl::flat_hash_map<std::string, std::vector<TypeDescriptor>> generic_arguments_;
  absl::flat_hash_map<std::string, std::size_t> enum_sizes_;
  // 解析上界可能登记新的参数；节点容器保持已有条目地址稳定。
  absl::node_hash_map<TypeParameterId, TypeParameterInfo> type_parameters_;
  std::vector<BoundCheck> bound_checks_;
  std::vector<PendingApplication> pending_applications_;
  // 定义检查失败的模板不再检查其具体特化的函数体，避免同一错误以不同形式重复报告。
  absl::flat_hash_set<std::variant<const Function*, const Class*>> failed_templates_;
  // 模板声明在检查期间地址稳定；构造签名保留调用位置，按表达式缓存。
  // 推断可递归登记其它签名，节点容器保持正在使用的签名引用有效。
  absl::node_hash_map<const Function*, InferenceSignature> function_inference_signatures_;
  // 仅在检查期间借用标准声明，具体方法发布后不再访问候选表。
  absl::flat_hash_map<std::pair<std::string_view, std::string_view>, std::vector<const Function*>>
      static_overloads_;
  absl::node_hash_map<const Expression*, InferenceSignature> constructor_inference_signatures_;
  NodeFacts facts_;
  // 只缓存已完成类型检查的节点；推断期间可能只记录节点类型而未检查整棵表达式。
  struct ExpressionFlow final {
    bool can_complete;
    ConditionTruth condition;
  };
  absl::flat_hash_map<const Expression*, ExpressionFlow> expression_flows_;
  NodeFacts definitions_;
  absl::flat_hash_map<std::string, JSONDecodeRequest> json_decode_requests_;
  std::vector<ReflectionBinding> reflection_;
  std::vector<AttributeBinding> attributes_;
  // 每阶段每个特性只绑定一次；模板定义结束后清空，具体声明重新产生其事实。
  absl::flat_hash_map<const Attribute*, std::optional<AttributeBinding>> attribute_bindings_;

  // 独立函数检查借用检查器，离开时恢复调用方的词法、流分析和控制上下文。
  class FunctionContext final {
   public:
    explicit FunctionContext(TypeChecker& checker);
    ~FunctionContext();
    FunctionContext(const FunctionContext&) = delete;
    FunctionContext& operator=(const FunctionContext&) = delete;
    FunctionContext(FunctionContext&&) = delete;
    FunctionContext& operator=(FunctionContext&&) = delete;

   private:
    TypeChecker* checker_;
    decltype(TypeChecker::scopes_) scopes_;
    Refinements refinements_;
    decltype(TypeChecker::lambda_scopes_) lambdas_;
    decltype(TypeChecker::constant_bindings_) constants_;
    decltype(TypeChecker::signal_bindings_) signals_;
    decltype(TypeChecker::computed_bindings_) computations_;
    std::optional<PredicateScope> predicate_;
    const ClassInfo* owner_;
    bool constructor_;
    bool asynchronous_;
    std::size_t loop_;
    std::size_t switching_;
  };
};

}  // namespace vela::frontend
