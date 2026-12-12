#pragma once

#include <memory>

#include "base/array_algorithm.h"
#include "base/async_operation.h"
#include "base/builtin.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/node_hash_map.h>

#include "base/callable.h"
#include "base/declaration.h"
#include "base/member.h"
#include "base/native_program_mode.h"
#include "base/reflection.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/ir/declaration_bindings.h"
#include "compiler/ir/ir.h"

namespace vela::ir {

struct LoweringResult final {
  Program program;
  frontend::Diagnostics diagnostics;

  [[nodiscard]] bool Succeeded() const noexcept { return !frontend::HasErrors(diagnostics); }
};

enum class ArrayReductionOptimization : std::uint8_t { Disabled, Enabled };

class Lowerer final {
 public:
  Lowerer(const frontend::Program& source,
          const frontend::SemanticModel& model,
          const DeclarationBindings& declarations,
          NativeProgramMode native_mode,
          ArrayReductionOptimization array_reductions) noexcept
      : source_(source),
        model_(model),
        declarations_(&declarations),
        native_mode_(native_mode),
        array_reductions_(array_reductions) {}

  // lowering 状态借用固定的 AST 和语义模型；执行上下文不允许复制或迁移。
  ~Lowerer() = default;
  Lowerer(const Lowerer&) = delete;
  Lowerer& operator=(const Lowerer&) = delete;
  Lowerer(Lowerer&&) = delete;
  Lowerer& operator=(Lowerer&&) = delete;

  [[nodiscard]] LoweringResult Lower() &&;

 private:
  struct Local final {
    RegisterId reg = 0;
    frontend::TypeDescriptor type;
    bool cell = false;
    frontend::Reactivity reactivity = frontend::Reactivity::None;
  };

  struct LoweredValue final {
    RegisterId reg = 0;
    frontend::TypeDescriptor type;
  };

  struct FunctionValuePlan final {
    std::uint32_t target = 0;
    CallableMode mode = CallableMode::Plain;
    std::span<const frontend::Capture> captures;
    std::optional<LoweredValue> receiver;
    std::optional<DeclarationId> binding_receiver;
    bool shared_callable = false;
  };

  struct MethodCallTarget final {
    Opcode opcode = Opcode::Call;
    std::uint32_t index = 0;
  };
  [[nodiscard]] MethodCallTarget ResolveMethodCall(const frontend::Expression& member,
                                                   const std::string& key) const;
  [[nodiscard]] LoweredValue LowerMemberReceiver(const frontend::Expression& member);
  [[nodiscard]] LoweredValue LowerMutableMemberReceiver(const frontend::Expression& member,
                                                        std::optional<StructReceiver>& place);
  [[nodiscard]] const frontend::ClassDescriptor& MemberClass(
      const frontend::Expression& member,
      const frontend::TypeDescriptor& receiver) const;

  using ClassMap = absl::flat_hash_map<std::string, ClassId>;
  using FunctionMap = absl::flat_hash_map<std::string, std::uint32_t>;
  using LocalMap = absl::flat_hash_map<std::string, Local>;
  struct ControlTargets final {
    enum class Kind : std::uint8_t { Loop, Switch };
    Kind kind = Kind::Loop;
    std::vector<std::size_t> break_jumps;
    std::vector<std::size_t> continue_jumps;
    std::size_t finally_depth = 0;
  };
  struct Finally final {
    const frontend::Statement* body = nullptr;
    std::size_t scope_depth = 0;
    std::size_t control_depth = 0;
    std::optional<std::uint32_t> outer_handler;
  };
  enum class Completion : std::uint8_t { Continue, Terminated };

  void AddDiagnostic(frontend::SourceLocation location, std::string message);
  void BuildClassTable();
  [[nodiscard]] Class BuildClass(const frontend::Class& source_class,
                                 const frontend::ClassDescriptor& class_info);
  void BuildNativeClassContracts();
  void BuildMethodSelectors();
  void BuildFunctionTable();
  std::uint32_t AddFunctionId(const std::string& name);
  void AddGlobalId(const std::string& name, InitializerKind kind);
  std::uint32_t ConstructorTarget(const frontend::ClassDescriptor& owner);
  void StoreFunction(Function function);
  void RecordParameterValueTypes(Function& function);
  void BeginFunctionBody(Function& function, const frontend::Class* owner = nullptr);
  void LowerInitializer(std::string name,
                        const frontend::Expression& initializer,
                        const frontend::TypeDescriptor& type,
                        frontend::SourceLocation location);
  void LowerFieldDefaultInitializers(const frontend::Class& owner);
  void LowerComputedFieldInitializer(const frontend::Class& owner, const frontend::Field& field);
  LoweredValue LowerComputedCell(const frontend::Expression& initializer);
  [[nodiscard]] static frontend::TypeDescriptor CaptureCellType(frontend::Reactivity reactivity);
  [[nodiscard]] static std::uint32_t CaptureCellPayloadField(frontend::Reactivity reactivity);
  [[nodiscard]] Function PrepareFunction(const frontend::Function& source,
                                         const frontend::FunctionDescriptor& function_info,
                                         const frontend::Class* owner,
                                         std::optional<std::size_t> closure_index);
  void LowerFunction(const frontend::Function& source,
                     const frontend::FunctionDescriptor& function_info,
                     const frontend::Class* owner = nullptr,
                     std::optional<std::size_t> closure_index = std::nullopt);
  void LowerClosure(std::size_t index);
  [[nodiscard]] static std::string ClosureName(std::uint32_t target);
  [[nodiscard]] static const frontend::ClassDescriptor* ScriptConstructorOwner(
      const frontend::Function& source,
      const frontend::ClassDescriptor* owner);
  void LowerIntrinsicFunction(Function function,
                              const frontend::Function& source,
                              const frontend::Class* owner,
                              Builtin builtin);
  RegisterId EmitReflectionCall(const frontend::FunctionDescriptor& signature,
                                RegisterId arguments,
                                frontend::SourceLocation location,
                                std::size_t count);
  RegisterId EmitIntrinsicOperationArguments(Builtin builtin,
                                             std::uint32_t operation,
                                             std::span<const std::uint32_t> prefix,
                                             RegisterId argument_start,
                                             frontend::SourceLocation location,
                                             std::size_t argument_count,
                                             const frontend::TypeDescriptor& return_type);
  std::optional<LoweredValue> LowerReflectedInvocation(const frontend::Expression& expression,
                                                       const frontend::FunctionDescriptor& function,
                                                       const LoweredValue& descriptor);
  void LowerFunctionParameters(const frontend::Function& source,
                               const frontend::FunctionDescriptor& function_info,
                               const frontend::Class* owner,
                               const frontend::ClosureDescriptor* closure);
  RegisterId LowerDefaultValue(const frontend::Expression& initializer,
                               LoweredValue input,
                               RegisterId supplied,
                               const frontend::TypeDescriptor& type,
                               frontend::SourceLocation location);
  void InitializeArgumentPresence(const frontend::FunctionDescriptor& signature,
                                  std::span<const std::uint32_t> supplied,
                                  RegisterId base,
                                  frontend::SourceLocation location);
  std::vector<RegisterId> PrepareConstructorArguments(const frontend::FunctionDescriptor& signature,
                                                      std::span<const std::uint32_t> supplied,
                                                      frontend::SourceLocation location);
  [[nodiscard]] bool HasInstanceInitialization(const frontend::ClassDescriptor& owner);
  [[nodiscard]] bool NeedsConstructorInitialization(const frontend::ClassDescriptor& owner);
  [[nodiscard]] bool IsReloadableClass(const frontend::ClassDescriptor& owner) const;
  [[nodiscard]] static bool CanSkipStructInitialization(const frontend::ClassDescriptor& owner);
  [[nodiscard]] std::uint32_t ConstructorMaskCount(const frontend::ClassDescriptor& owner) const;
  struct ConstructorFieldMask final {
    std::uint32_t index;
    std::uint64_t bit;
  };
  struct ConstructorArgument final {
    // 无 value 表示静态缺席；有值但无 supplied 表示静态存在。
    std::optional<RegisterId> value;
    std::optional<RegisterId> supplied;
  };
  [[nodiscard]] static ConstructorFieldMask ConstructorMask(FieldId field);
  void LowerBaseConstructor(const frontend::ClassDescriptor& owner);
  void LowerConstructorInitializers(const frontend::ClassDescriptor& owner);
  void LowerDefaultFieldInitializer(const frontend::ClassDescriptor& owner,
                                    const frontend::Field& field,
                                    const frontend::ClassDescriptor::Field& descriptor);
  [[nodiscard]] Construction DescribeConstruction(const frontend::ClassDescriptor& owner,
                                                  std::span<const std::uint32_t> supplied) const;
  void LowerConstructorField(const frontend::ClassDescriptor& owner,
                             const frontend::Field& field,
                             const frontend::ClassDescriptor::Field& descriptor,
                             std::uint32_t parameter);
  void LowerBoundConstructorCall(const frontend::ClassDescriptor& owner,
                                 RegisterId object,
                                 std::span<const ConstructorArgument> parameters,
                                 frontend::SourceLocation location);
  std::vector<RegisterId> LowerFieldConstructorArguments(
      const frontend::ClassDescriptor& owner,
      RegisterId object,
      std::span<const ConstructorArgument> parameters,
      frontend::SourceLocation location);
  std::optional<LoweredValue> LowerSuperGetter(const frontend::Expression& expression);
  void LowerCaptures(const frontend::Function& source, const frontend::ClosureDescriptor& closure);
  void LowerStatement(const frontend::Statement& statement);
  void LowerBlock(const frontend::Statement& statement);
  void LowerScopedStatement(const frontend::Statement& statement);
  void LowerSwitch(const frontend::Statement& statement);
  void LowerTry(const frontend::Statement& statement);
  void LowerReturn(const frontend::Statement& statement);
  [[nodiscard]] RegisterId LowerFuturePayload(const LoweredValue& value,
                                              const frontend::TypeDescriptor& future,
                                              frontend::SourceLocation location);
  void LowerControlExit(const frontend::Statement& statement);
  Completion LowerFinalizers(std::size_t depth);
  RegisterId LowerConstantLabel(const frontend::Expression& source);
  RegisterId EmitConstantValue(const frontend::ConstantValue& constant,
                               frontend::SourceLocation location);
  RegisterId EmitBooleanConstant(bool value, frontend::SourceLocation location);
  std::size_t LowerLabelMismatch(const LoweredValue& selector,
                                 RegisterId label,
                                 frontend::SourceLocation location);
  LoweredValue LowerMatch(const frontend::Expression& expression);

  [[nodiscard]] LoweredValue LowerExpression(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerCheckedExpression(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerExpressionValue(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerName(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerAwait(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerConversion(LoweredValue value,
                                             const frontend::TypeDescriptor& target,
                                             frontend::SourceLocation location);
  void EmitEnumOrdinal(RegisterId result, RegisterId boxed, frontend::SourceLocation location);
  [[nodiscard]] LoweredValue SnapshotBefore(LoweredValue value, const frontend::Expression& later);
  [[nodiscard]] LoweredValue LowerAssignment(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerNameAssignment(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerMemberAssignment(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerIndexAssignment(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerConstruction(const frontend::Expression& expression,
                                               const frontend::TypeDescriptor& expected);
  [[nodiscard]] LoweredValue LowerConstructorCall(std::span<const frontend::CallArgument> arguments,
                                                  std::span<const std::uint32_t> argument_order,
                                                  frontend::SourceLocation location,
                                                  const frontend::ClassDescriptor& info,
                                                  RegisterId object,
                                                  std::span<const LoweredValue> evaluated = {});
  void EmitConstructorInitialization(const frontend::ClassDescriptor& info,
                                     RegisterId object,
                                     std::span<const RegisterId> arguments,
                                     frontend::SourceLocation location);
  void LowerJSONDecodePlans();
  void LowerExposedConstructors();
  void LowerReflection();
  void LowerAttributes();
  CallSignature DescribeCallSignature(const frontend::FunctionDescriptor& source);
  CallSignature::Parameter DescribeCallParameter(
      const frontend::FunctionDescriptor& source,
      const frontend::FunctionDescriptor::Parameter& parameter);
  reflection::Type DescribeReflectionType(const frontend::TypeDescriptor& type);
  std::uint32_t DescribeReflectionArgument(const frontend::TypeDescriptor& type);
  std::vector<std::uint32_t> DescribeReflectionArguments(
      std::span<const frontend::TypeDescriptor> arguments);
  reflection::Member DescribeReflectionMethod(
      const frontend::TypeDescriptor& owner,
      std::uint32_t declaring_type,
      const frontend::Function& source,
      const absl::node_hash_map<std::string, frontend::FunctionDescriptor>& methods);
  void DescribeReflectionClass(const frontend::Class& owner);
  void DescribeReflectionFields(const frontend::Class& owner,
                                const frontend::ClassDescriptor& descriptor,
                                const ClassDeclarations& identities,
                                std::uint32_t type);
  void DescribeReflectionConstructor(const frontend::Class& owner,
                                     const frontend::ClassDescriptor& descriptor,
                                     std::uint32_t type);
  void RegisterReflectionSelections();
  void DescribeReflectionInterface(const frontend::Interface& owner);
  void DescribeReflectionEnum(const frontend::Enum& owner);
  void LowerConstructorFactory(const frontend::ClassDescriptor& owner, const std::string& name);
  [[nodiscard]] Function PrepareConstructorFactory(const frontend::ClassDescriptor& owner,
                                                   const std::string& name);
  [[nodiscard]] RegisterId LowerHostConstructorFactory(const frontend::ClassDescriptor& owner);
  [[nodiscard]] LoweredValue LowerMember(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerObjectMember(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerGetter(const frontend::Expression& expression,
                                         const LoweredValue& object,
                                         const StructReceiver* place = nullptr);
  [[nodiscard]] LoweredValue LowerIndex(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerCall(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerDynamicCall(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerDynamicMethodCall(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerDynamicMember(const frontend::Expression& expression,
                                                Builtin operation = Builtin::DynamicMemberGet);
  [[nodiscard]] LoweredValue LowerDynamicAssignment(const frontend::Expression& expression);
  [[nodiscard]] RegisterId LowerDynamicPlace(const frontend::Expression& expression);
  [[nodiscard]] bool HasDynamicPlace(const frontend::Expression& expression) const;
  struct DynamicReceiver final {
    RegisterId value = 0;
    std::optional<RegisterId> place;
  };
  [[nodiscard]] DynamicReceiver LowerDynamicReceiver(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerDynamicCompoundAssignment(const frontend::Expression& expression,
                                                            Opcode operation);
  [[nodiscard]] std::pair<RegisterId, RegisterId> LowerDynamicArguments(
      const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerNamedCall(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerMethodCall(const frontend::Expression& expression);
  [[nodiscard]] LoweredValue LowerFutureCall(const frontend::Expression& expression);
  [[nodiscard]] std::uint32_t AddSyncFutureFunction(const frontend::TypeDescriptor& return_type,
                                                    const frontend::TypeDescriptor& callback_type);
  [[nodiscard]] FunctionValuePlan ResolveFunctionValue(const frontend::Expression& expression);
  [[nodiscard]] FunctionValuePlan ResolveMethodValue(const frontend::Expression& expression);
  LoweredValue LowerFunctionValue(const frontend::Expression& expression);
  LoweredValue LowerClosureValue(const frontend::Expression& expression, std::size_t index);
  LoweredValue EmitFunctionValue(const frontend::Expression& expression,
                                 const FunctionValuePlan& plan,
                                 const frontend::TypeDescriptor& type,
                                 const frontend::FunctionDescriptor& signature);
  LoweredValue LowerIndirectCall(const frontend::Expression& expression);
  LoweredValue LowerInterfaceCall(const frontend::Expression& expression);
  LoweredValue LowerTypeOperation(const frontend::Expression& expression);
  LoweredValue LowerRefinement(LoweredValue value,
                               const frontend::TypeDescriptor& refined,
                               frontend::SourceLocation location);
  std::uint32_t RegisterRuntimeType(const frontend::TypeDescriptor& type);
  ClassId RegisterEnumType(const frontend::TypeDescriptor& type);
  void RegisterClassMembers(const frontend::ClassDescriptor& descriptor);
  void RegisterBuiltinMembers();
  void RegisterAsyncMember(const frontend::TypeDescriptor& receiver, std::string_view name);
  void RegisterArrayAlgorithmMember(const frontend::TypeDescriptor& receiver,
                                    std::string_view name,
                                    ArrayAlgorithm algorithm);
  Function CreateMemberFunction(const frontend::TypeDescriptor& receiver,
                                std::string_view name,
                                const frontend::FunctionDescriptor& signature);
  void BeginGeneratedBody(Function& function);
  void PublishMemberFunction(const frontend::TypeDescriptor& receiver,
                             std::string_view name,
                             MemberKind kind,
                             Function function);
  void RegisterClassProperty(std::uint32_t receiver,
                             const frontend::ClassDescriptor& owner,
                             const std::string& name);
  void RegisterBuiltinReceiver(const frontend::TypeDescriptor& receiver,
                               std::span<const std::string> names);
  void RegisterBuiltinReceiverMember(const frontend::TypeDescriptor& receiver,
                                     std::string_view name);
  void RegisterBuiltinMember(const frontend::TypeDescriptor& receiver,
                             std::string_view name,
                             Builtin builtin,
                             const frontend::FunctionDescriptor& signature,
                             MemberKind kind);
  LoweredValue ReadLocal(const Local& local, frontend::SourceLocation location);
  static frontend::Capture MakeReceiverCapture(const frontend::TypeDescriptor& type);
  ClassId CallableClass(std::uint32_t function_id,
                        CallableMode mode,
                        std::span<const frontend::Capture> captures,
                        const frontend::FunctionDescriptor* callable_signature = nullptr,
                        Class::Kind kind = Class::Kind::Instance);

  [[nodiscard]] const frontend::ClassDescriptor* FindClass(std::string_view name) const;
  [[nodiscard]] const Local* FindLocal(std::string_view name) const;
  [[nodiscard]] RegisterId AllocateRegister(frontend::SourceLocation location);
  [[nodiscard]] RegisterId AllocateRegisterWindow(std::size_t count,
                                                  frontend::SourceLocation location);
  [[nodiscard]] static bool IsInteger(const frontend::TypeDescriptor& type);
  [[nodiscard]] bool IsDynamicExpression(const frontend::Expression& expression) const;
  [[nodiscard]] bool IsDynamicMember(const frontend::Expression& expression) const;
  enum class FieldWrite : std::uint8_t { Mutation, Initialization };
  void Emit(Instruction instruction, FieldWrite write = FieldWrite::Mutation);
  enum class Emission : std::uint8_t { Pending, Emitted };
  Emission LowerReactiveListAccess(Instruction& instruction);
  struct ReactiveField final {
    DeclarationId declaration;
    frontend::Reactivity kind = frontend::Reactivity::None;
  };
  [[nodiscard]] std::optional<ReactiveField> ReactiveFieldFor(const Instruction& instruction) const;
  void EmitReactiveField(const Instruction& instruction, ReactiveField field, FieldWrite write);
  void EmitComputedRead(Builtin builtin,
                        RegisterId result,
                        std::span<const RegisterId> arguments,
                        frontend::SourceLocation location);
  [[nodiscard]] std::optional<DeclarationId> ReceiverDeclaration(
      const frontend::TypeDescriptor& type) const;
  [[nodiscard]] std::optional<DeclarationId> FieldDeclaration(const frontend::TypeDescriptor& type,
                                                              FieldId index) const;
  void BindJump(std::size_t jump);
  enum class ValueTypeRecording : std::uint8_t { Infer, Declare };
  void RecordValueType(RegisterId reg,
                       const frontend::TypeDescriptor& type,
                       ValueTypeRecording recording = ValueTypeRecording::Infer);
  static constexpr auto kConstructorMaskBits = std::numeric_limits<std::uint64_t>::digits;
  void RecordInstructionValueType(const Instruction& instruction);
  void RecordBuiltinValueType(const Instruction& instruction);
  void ResolveCallValueTypes();
  void PushScope();
  void PopScope();
  void DeclareLocal(std::string_view name,
                    RegisterId reg,
                    const frontend::TypeDescriptor& type,
                    frontend::SourceLocation location,
                    const void* declaration = nullptr);

  void LowerVariableDeclaration(const frontend::Statement& statement);

  void LowerIf(const frontend::Statement& statement);

  void BeginControl(ControlTargets::Kind kind);
  void BindContinues(std::uint32_t target);
  void FinishControl(std::optional<std::size_t> exit_jump);
  struct LoopCondition final {
    std::optional<std::size_t> exit_jump;
    bool can_enter = true;
  };
  LoopCondition LowerLoopCondition(const frontend::Statement& statement);
  std::size_t BeginNullSafe(RegisterId receiver, frontend::SourceLocation location);
  LoweredValue LowerNullSafeChain(const frontend::Expression& expression);
  void LowerWhile(const frontend::Statement& statement);

  void LowerFor(const frontend::Statement& statement);
  void LowerForEach(const frontend::Statement& statement);

  LoweredValue LowerIntegerLiteral(const frontend::Expression& expression);
  LoweredValue EmitDoubleConstant(double value, frontend::SourceLocation location);

  LoweredValue EmitStringConstant(std::string_view value, frontend::SourceLocation location);
  LoweredValue LowerStringInterpolation(const frontend::Expression& expression);
  LoweredValue LowerBuiltin(const frontend::Expression& expression);
  void EmitBuiltinCall(Builtin builtin,
                       RegisterId result,
                       std::span<const RegisterId> values,
                       frontend::SourceLocation location);
  void EmitBuiltinCall(Builtin builtin,
                       RegisterId result,
                       RegisterId base,
                       frontend::SourceLocation location);
  void EmitIndexRead(RegisterId result,
                     const LoweredValue& receiver,
                     RegisterId index,
                     frontend::SourceLocation location);
  void EmitIndexWrite(const LoweredValue& receiver,
                      RegisterId index,
                      RegisterId value,
                      frontend::SourceLocation location);
  void LowerBuiltinDefaults(Builtin builtin, RegisterId base, frontend::SourceLocation location);
  void EmitBuiltinArrayLayoutArgument(Builtin builtin,
                                      RegisterId base,
                                      frontend::TypeDescriptor type,
                                      frontend::SourceLocation location);
  void EmitReactiveHandleLayout(RegisterId destination,
                                const frontend::TypeDescriptor& type,
                                frontend::SourceLocation location);
  void EmitReactiveListWatchLayouts(RegisterId destination,
                                    const frontend::TypeDescriptor& callback,
                                    frontend::SourceLocation location);
  LoweredValue LowerAsyncCall(const frontend::Expression& expression);
  void LowerAsyncArguments(const frontend::Expression& expression,
                           AsyncOperation operation,
                           RegisterId base,
                           const std::optional<LoweredValue>& receiver);
  LoweredValue LowerSnapshotArray(const frontend::Expression& expression, Builtin count_builtin);
  [[nodiscard]] static std::optional<Builtin> SnapshotCountBuiltin(Builtin builtin);
  void EmitSnapshotArray(Builtin count_builtin,
                         RegisterId base,
                         const frontend::TypeDescriptor& type,
                         frontend::SourceLocation location);
  LoweredValue LowerCollectionConstruction(const frontend::Expression& expression);
  std::uint32_t RegisterCollectionType(frontend::TypeDescriptor type);

  LoweredValue LowerArrayLiteral(const frontend::Expression& expression);
  LoweredValue LowerMapLiteral(const frontend::Expression& expression);
  LoweredValue LowerArrayMutation(const frontend::Expression& expression);
  Builtin PrepareArrayMutation(Builtin builtin,
                               RegisterId base,
                               std::int64_t delete_count,
                               frontend::SourceLocation location);
  LoweredValue LowerArrayAlgorithm(const frontend::Expression& expression);
  std::optional<LoweredValue> LowerArrayMapReduction(const frontend::Expression& expression);
  LoweredValue LowerArrayAlgorithmBody(const frontend::Expression& expression,
                                       const LoweredValue& receiver);
  RegisterId EmitArrayCallback(RegisterId callback,
                               std::span<const RegisterId> arguments,
                               const frontend::FunctionDescriptor& signature,
                               std::span<const frontend::TypeDescriptor> argument_types,
                               RegisterId guard,
                               frontend::SourceLocation location);
  struct ArrayAlgorithmRegisters final {
    RegisterId array = 0;
    RegisterId callback = 0;
    RegisterId length = 0;
    RegisterId guard = 0;
    std::size_t callback_arity = 0;
    enum class Comparison : std::uint8_t { Integer, Double };
    Comparison comparison = Comparison::Integer;
    frontend::TypeDescriptor element_type;
    const frontend::FunctionDescriptor* signature = nullptr;
    std::optional<RegisterId> validation_plan = std::nullopt;
  };
  std::optional<RegisterId> LowerIntegerSearchNeedle(const frontend::Expression& expression,
                                                     const frontend::FunctionDescriptor& signature,
                                                     ArrayAlgorithm algorithm);
  std::optional<LoweredValue> LowerClosedIntegerTraversal(const ArrayAlgorithmRegisters& inputs,
                                                          ArrayAlgorithm algorithm,
                                                          const frontend::Expression& callback,
                                                          const frontend::TypeDescriptor& receiver,
                                                          const frontend::TypeDescriptor& result,
                                                          frontend::SourceLocation location);
  std::size_t BeginArrayPredicate(const ArrayAlgorithmRegisters& inputs,
                                  frontend::SourceLocation location);
  struct ArrayPredicateLoop final {
    RegisterId index;
    RegisterId one;
    std::uint32_t header;
  };
  void EmitObservedArrayPredicate(const ArrayAlgorithmRegisters& inputs,
                                  ArrayAlgorithm algorithm,
                                  const LoweredValue& result,
                                  ArrayPredicateLoop loop,
                                  frontend::SourceLocation location);
  LoweredValue LowerIntArraySearch(const ArrayAlgorithmRegisters& inputs,
                                   ArrayAlgorithm algorithm,
                                   const frontend::TypeDescriptor& result_type,
                                   RegisterId key,
                                   frontend::SourceLocation location);
  LoweredValue LowerIntegerFilter(const ArrayAlgorithmRegisters& inputs,
                                  const frontend::TypeDescriptor& result_type,
                                  RegisterId key,
                                  frontend::SourceLocation location);
  std::optional<LoweredValue> LowerCapturedIntegerSum(const ArrayAlgorithmRegisters& inputs,
                                                      const frontend::Expression& callback,
                                                      const frontend::TypeDescriptor& receiver,
                                                      const frontend::TypeDescriptor& result,
                                                      frontend::SourceLocation location);
  std::optional<LoweredValue> LowerIntegerReduce(const ArrayAlgorithmRegisters& inputs,
                                                 const frontend::Expression& callback,
                                                 const frontend::TypeDescriptor& receiver,
                                                 const frontend::TypeDescriptor& result,
                                                 frontend::SourceLocation location);
  LoweredValue LowerIntegerSumChunks(const ArrayAlgorithmRegisters& inputs,
                                     const frontend::Expression* capture,
                                     const frontend::TypeDescriptor& receiver,
                                     const frontend::TypeDescriptor& result,
                                     frontend::SourceLocation location);
  struct ArrayTraversalState final {
    std::optional<RegisterId> output = std::nullopt;
    std::optional<RegisterId> start = std::nullopt;
  };
  LoweredValue LowerArrayTraversal(const ArrayAlgorithmRegisters& inputs,
                                   ArrayAlgorithm algorithm,
                                   const frontend::TypeDescriptor& receiver_type,
                                   const frontend::TypeDescriptor& result_type,
                                   frontend::SourceLocation location,
                                   ArrayTraversalState state);
  RegisterId InitializeArrayAlgorithmResult(const ArrayAlgorithmRegisters& inputs,
                                            ArrayAlgorithm algorithm,
                                            const frontend::TypeDescriptor& result_type,
                                            std::optional<RegisterId> output,
                                            frontend::SourceLocation location);
  void EmitArrayFilterValue(const ArrayAlgorithmRegisters& inputs,
                            const LoweredValue& result,
                            RegisterId element,
                            frontend::SourceLocation location);
  struct ArrayPredicateRegisters final {
    RegisterId element;
    RegisterId index;
    RegisterId matched;
  };
  std::optional<std::size_t> LowerArrayPredicateResult(const ArrayAlgorithmRegisters& inputs,
                                                       ArrayAlgorithm algorithm,
                                                       const LoweredValue& result,
                                                       const ArrayPredicateRegisters& values,
                                                       frontend::SourceLocation location);
  LoweredValue LowerArraySortTraversal(const ArrayAlgorithmRegisters& inputs,
                                       const frontend::TypeDescriptor& result_type,
                                       frontend::SourceLocation location,
                                       std::optional<Builtin> difference_order = std::nullopt);
  void EmitOrderedIntegerSort(const ArrayAlgorithmRegisters& inputs,
                              Builtin order,
                              frontend::SourceLocation location);
  RegisterId CheckArrayCallbackResult(RegisterId value,
                                      const ArrayAlgorithmRegisters& inputs,
                                      ArrayAlgorithm algorithm,
                                      const frontend::TypeDescriptor& result_type,
                                      frontend::SourceLocation location);
  RegisterId EmitPlanValidation(const ArrayAlgorithmRegisters& inputs,
                                RegisterId value,
                                std::optional<frontend::TypeDescriptor> type,
                                frontend::SourceLocation location);
  RegisterId EmitArrayLess(const ArrayAlgorithmRegisters& inputs,
                           std::pair<RegisterId, RegisterId> indices,
                           frontend::SourceLocation location);
  RegisterId EmitArrayValueLess(const ArrayAlgorithmRegisters& inputs,
                                std::pair<RegisterId, RegisterId> operands,
                                frontend::SourceLocation location);
  void LowerArrayInsertionSort(const ArrayAlgorithmRegisters& inputs,
                               frontend::SourceLocation location);
  RegisterId EmitArrayRunEnd(const ArrayAlgorithmRegisters& inputs,
                             std::pair<RegisterId, RegisterId> run,
                             frontend::SourceLocation location);
  void LowerArraySort(const ArrayAlgorithmRegisters& inputs,
                      RegisterId scratch,
                      frontend::SourceLocation location);
  void LowerArrayMergePass(RegisterId output,
                           const ArrayAlgorithmRegisters& inputs,
                           RegisterId width,
                           frontend::SourceLocation location);
  RegisterId EmitTemporary(Instruction instruction);
  std::uint32_t RegisterArrayType(const frontend::TypeDescriptor& type);

  LoweredValue LowerEnumMember(const frontend::Expression& expression,
                               const frontend::TypeDescriptor& type);

  LoweredValue LowerUnary(const frontend::Expression& expression);
  LoweredValue LowerIncrement(const frontend::Expression& expression);
  struct MutationTarget final {
    enum class Kind : std::uint8_t { Local, Global, Setter, Field, Index, DynamicPlace };
    Kind kind = Kind::Local;
    LoweredValue value;
    LoweredValue receiver;
    std::uint32_t slot = 0;
    MethodCallTarget method;
    RegisterId index = 0;
    std::unique_ptr<MutationTarget> parent;

    [[nodiscard]] bool IsTypedLocal() const {
      return kind == Kind::Local && receiver.type.kind != frontend::TypeDescriptor::Kind::Dynamic;
    }
  };
  struct GuardedReceiver final {
    LoweredValue value;
    MutationTarget target;
    std::optional<RegisterId> dynamic_place;
  };
  GuardedReceiver* guarded_receiver_ = nullptr;
  enum class MutationAccess : std::uint8_t { Read, Write };
  [[nodiscard]] MutationTarget LowerGlobalMutationTarget(const frontend::GlobalDescriptor& global,
                                                         frontend::SourceLocation location,
                                                         MutationAccess access);
  [[nodiscard]] MutationTarget LowerMutationTarget(const frontend::Expression& target);
  [[nodiscard]] MutationTarget LowerMemberMutationTarget(const frontend::Expression& target,
                                                         MutationAccess access);
  [[nodiscard]] StructReceiver DescribeStructReceiver(const MutationTarget& target);
  [[nodiscard]] LoweredValue ReadMutationTarget(const MutationTarget& target,
                                                frontend::SourceLocation location);
  void StoreMutationTarget(const MutationTarget& destination,
                           const LoweredValue& stored,
                           frontend::SourceLocation location);
  void EmitSetterCall(MethodCallTarget target,
                      const LoweredValue& receiver,
                      RegisterId value,
                      frontend::SourceLocation location,
                      const StructReceiver* place = nullptr);
  [[nodiscard]] static Opcode SelectEqualityOpcode(frontend::TokenKind operation,
                                                   const frontend::TypeDescriptor& type);

  [[nodiscard]] bool HasAssignments(const frontend::Expression& expression);
  LoweredValue LowerBinary(const frontend::Expression& expression);
  LoweredValue LowerIntegerAdditionChain(const frontend::Expression& expression);
  LoweredValue LowerCompoundAssignment(const frontend::Expression& expression);
  LoweredValue LowerBinaryValue(const frontend::Expression& expression);
  LoweredValue LowerConditional(const frontend::Expression& expression);
  // 两条分支分别延迟生成，保持短路求值；回调不做类型擦除或堆分配。
  template <class First, class Second>
  LoweredValue LowerBranchValue(
      const frontend::Expression& expression,
      Opcode jump_opcode,
      RegisterId condition,
      First first,
      Second second,
      frontend::ConditionTruth truth = frontend::ConditionTruth::Unknown) {
    const auto location = expression.location;
    const auto result = AllocateRegister(location);
    // 两条分支写入同一表示；首分支的非空值不能覆盖前端已解析的可空汇合类型。
    const auto& result_type = model_.expression_types.at(&expression);
    RecordValueType(result, result_type, ValueTypeRecording::Declare);
    const auto store = [&](const LoweredValue& value) {
      if (value.type.kind != frontend::TypeDescriptor::Kind::Never) {
        Emit({.opcode = Opcode::Move, .dst = result, .lhs = value.reg, .location = location});
      }
    };
    if (truth != frontend::ConditionTruth::Unknown) {
      store(truth == frontend::ConditionTruth::AlwaysTrue ? first() : second());
      return {.reg = result, .type = result_type};
    }
    const auto alternate_jump = current_function_->instructions.size();
    Emit({.opcode = jump_opcode, .lhs = condition, .location = location});
    store(first());
    const auto end_jump = current_function_->instructions.size();
    Emit({.opcode = Opcode::Jump, .location = location});
    BindJump(alternate_jump);
    store(second());
    BindJump(end_jump);
    return {.reg = result, .type = result_type};
  }

  static Opcode SelectDoubleOpcode(frontend::TokenKind operation);
  static Opcode SelectBinaryOpcode(frontend::TokenKind operation,
                                   const frontend::TypeDescriptor& type);

  void LowerArguments(const frontend::Expression& expression, RegisterId base);
  void InitializeOptionalArguments(const frontend::FunctionDescriptor& function,
                                   RegisterId base,
                                   frontend::SourceLocation location);

  LoweredValue LowerInvocation(const frontend::Expression& expression,
                               const frontend::FunctionDescriptor& function,
                               std::uint32_t function_id,
                               const LoweredValue* receiver,
                               Opcode opcode = Opcode::Call,
                               const StructReceiver* place = nullptr);
  LoweredValue LowerLogical(const frontend::Expression& expression);

  const frontend::Program& source_;
  const frontend::SemanticModel& model_;
  const DeclarationBindings* declarations_;
  NativeProgramMode native_mode_;
  ArrayReductionOptimization array_reductions_;
  Program program_;
  frontend::Diagnostics diagnostics_;
  ClassMap class_ids_;
  absl::flat_hash_map<std::string_view, bool> instance_initialization_;
  FunctionMap function_ids_;
  absl::flat_hash_map<std::pair<std::uint64_t, std::string_view>, ClassId> callable_classes_;
  absl::flat_hash_map<std::string, std::uint32_t> method_selectors_;
  absl::flat_hash_map<std::string, std::uint32_t> global_ids_;
  absl::flat_hash_map<std::string, std::uint32_t> runtime_type_ids_;
  absl::flat_hash_map<std::uint32_t, RegisterId> binding_registers_;
  absl::flat_hash_map<std::string, std::uint32_t> collection_type_ids_;
  absl::flat_hash_map<std::string, std::uint32_t> array_type_ids_;
  absl::flat_hash_map<std::uint64_t, std::uint32_t> double_constant_ids_;
  absl::flat_hash_map<std::string, std::uint32_t> string_constant_ids_;
  absl::flat_hash_map<const frontend::Expression*, bool> assignment_effects_;
  struct CallValueType final {
    std::uint32_t function;
    RegisterId result;
    std::uint32_t target;
  };
  std::vector<CallValueType> call_value_types_;
  Function* current_function_ = nullptr;
  const frontend::Class* current_owner_ = nullptr;
  bool returns_constructed_value_ = false;
  std::vector<LocalMap> scopes_;
  std::vector<ControlTargets> controls_;
  std::vector<Finally> finalizers_;
  std::vector<const frontend::Class*> pending_constructors_;
  absl::flat_hash_map<DeclarationId, std::uint32_t> field_initializers_;
  std::optional<std::uint32_t> current_handler_;
  RegisterId next_register_ = 0;
  std::vector<std::uint32_t> closure_ids_;
};

}  // namespace vela::ir
