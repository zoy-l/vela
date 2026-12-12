#include "compiler/ir/lowerer.h"
#include "base/declaration.h"
#include "base/member.h"
#include "base/type_kind.h"
#include "compiler/frontend/syntax/names.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "base/async_operation.h"
#include "base/builtin.h"
#include "base/callable.h"
#include "base/native_program_mode.h"
#include "base/reactivity.h"
#include "compiler/frontend/builtins/standard_environment.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/flow/control_flow.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/token.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/declaration_bindings.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"

namespace vela::ir {

using frontend::TokenKind;
namespace {

bool IsFutureFactoryCall(const frontend::Expression& expression,
                         const frontend::SemanticModel& model) {
  using frontend::Expression;
  if (expression.kind != Expression::Kind::Call) {
    return false;
  }
  const auto& callee = *expression.callee;
  const auto& receiver = callee.object;
  return callee.kind == Expression::Kind::Member && receiver->kind == Expression::Kind::Name &&
         receiver->text == frontend::kFutureTypeName && !model.bindings.contains(receiver.get());
}

std::vector<frontend::TypeDescriptor> CellFieldTypes(std::string_view name, std::uint32_t count) {
  using Kind = frontend::TypeDescriptor::Kind;
  if (name != kComputedCellName) {
    return std::vector<frontend::TypeDescriptor>(count, {.kind = Kind::Class, .name = name});
  }
  std::vector<frontend::TypeDescriptor> fields;
  fields.reserve(count);
  // 私有元数据与托管边共享同一布局定义；计数器和借用地址不参与 GC 引用扫描。
  for (std::uint32_t slot = 0; slot < count; ++slot) {
    const auto reference =
        std::ranges::find(kComputedReferenceFields, slot) != kComputedReferenceFields.end();
    fields.push_back({
        .kind = reference ? Kind::Dynamic : Kind::Int,
        .name = reference ? frontend::kDynamicTypeName : frontend::kIntTypeName,
        .nullable = !reference,
    });
  }
  return fields;
}

Opcode SelectIntegerOpcode(TokenKind operation) {
  switch (operation) {
    case TokenKind::Plus:
      return Opcode::AddInt;
    case TokenKind::Minus:
      return Opcode::SubInt;
    case TokenKind::Star:
      return Opcode::MulInt;
    case TokenKind::Slash:
      return Opcode::DivInt;
    case TokenKind::Percent:
      return Opcode::ModInt;
    case TokenKind::Ampersand:
      return Opcode::BitAndInt;
    case TokenKind::Pipe:
      return Opcode::BitOrInt;
    case TokenKind::Caret:
      return Opcode::BitXorInt;
    case TokenKind::ShiftLeft:
      return Opcode::ShiftLeftInt;
    case TokenKind::ShiftRight:
      return Opcode::ShiftRightInt;
    case TokenKind::ShiftUnsignedRight:
      return Opcode::ShiftUnsignedRightInt;
    case TokenKind::EqualEqual:
      return Opcode::EqualInt;
    case TokenKind::BangEqual:
      return Opcode::NotEqualInt;
    case TokenKind::Less:
      return Opcode::LessInt;
    case TokenKind::LessEqual:
      return Opcode::LessEqualInt;
    case TokenKind::Greater:
      return Opcode::GreaterInt;
    case TokenKind::GreaterEqual:
      return Opcode::GreaterEqualInt;
    default:
      std::unreachable();
  }
}

}  // namespace

Opcode Lowerer::SelectBinaryOpcode(TokenKind operation, const frontend::TypeDescriptor& type) {
  using Kind = frontend::TypeDescriptor::Kind;
  if (type.kind == Kind::Double) {
    return SelectDoubleOpcode(operation);
  }
  if (type.kind == Kind::String) {
    if (operation == TokenKind::Plus) {
      return Opcode::StringConcat;
    }
    if (operation == TokenKind::EqualEqual) {
      return Opcode::EqualString;
    }
    if (operation == TokenKind::BangEqual) {
      return Opcode::NotEqualString;
    }
    std::unreachable();
  }
  if (type.kind == Kind::Bool) {
    if (operation == TokenKind::EqualEqual) {
      return Opcode::EqualBool;
    }
    if (operation == TokenKind::BangEqual) {
      return Opcode::NotEqualBool;
    }
    std::unreachable();
  }
  return SelectIntegerOpcode(operation);
}

Opcode Lowerer::SelectEqualityOpcode(TokenKind operation, const frontend::TypeDescriptor& type) {
  using Kind = frontend::TypeDescriptor::Kind;
  if (!type.nullable) {
    switch (type.kind) {
      case Kind::Int:
      case Kind::Enum:
      case Kind::Bool:
      case Kind::Double:
      case Kind::String:
        return SelectBinaryOpcode(operation, type);
      default:
        break;
    }
  }
  return operation == TokenKind::EqualEqual ? Opcode::EqualValue : Opcode::NotEqualValue;
}

LoweringResult Lowerer::Lower() && {
  program_.native_mode = native_mode_;
  BuildFunctionTable();
  BuildClassTable();
  for (const auto& enumeration : source_.enums) {
    static_cast<void>(RegisterRuntimeType(model_.types.at(enumeration.name)));
  }
  LowerExposedConstructors();
  LowerJSONDecodePlans();
  for (const auto& [name, selector] : method_selectors_) {
    if (program_.selector_declarations.size() <= selector) {
      program_.selector_declarations.resize(static_cast<std::size_t>(selector) + 1);
    }
    program_.selector_declarations.at(selector) = declarations_->selectors.at(name);
  }
  const auto ordinary_cell = std::ranges::any_of(model_.captured_mutables, [&](const auto binding) {
    return !model_.reactive_bindings.contains(binding);
  });
  const auto has_reactive_binding = [&](frontend::Reactivity kind) {
    return std::ranges::any_of(model_.reactive_bindings,
                               [kind](const auto& binding) { return binding.second == kind; }) ||
           std::ranges::any_of(source_.globals,
                               [kind](const auto& global) { return global.reactivity == kind; });
  };
  const bool has_computed_field = std::ranges::any_of(source_.classes, [](const auto& owner) {
    return std::ranges::any_of(owner.fields, [](const auto& field) {
      return field.reactivity == frontend::Reactivity::Computed;
    });
  });
  struct CellStorage final {
    const char* name;
    bool required;
    std::uint32_t fields;
  };
  const std::array storage{
      CellStorage{
          .name = kCaptureCellName,
          .required = ordinary_cell,
          .fields = 1,
      },
      CellStorage{
          .name = kSignalCellName,
          .required = has_reactive_binding(frontend::Reactivity::Signal),
          .fields = 1,
      },
      CellStorage{
          .name = kComputedCellName,
          .required = has_reactive_binding(frontend::Reactivity::Computed) || has_computed_field,
          .fields = kComputedStorageFieldCount,
      },
  };
  for (const auto& cell : storage) {
    if (!cell.required) {
      continue;
    }
    const auto* name = cell.name;
    class_ids_.emplace(name, static_cast<ClassId>(program_.classes.size()));
    program_.classes.push_back({
        .name = name,
        .field_types = CellFieldTypes(name, cell.fields),
        .callable = std::nullopt,
        .interfaces = {},
        .dispatch_targets = {},
        .kind = Class::Kind::CaptureCell,
        .native_key = {},
        .native_contract = {},
        .callable_type = {},
        .declaration = {},
        .fields = {},
        .base_class = {},
        .enum_members = {},
    });
  }
  for (const frontend::Function& function : source_.functions) {
    LowerFunction(function, model_.functions.at(function.name));
  }
  for (const frontend::Class& owner : source_.classes) {
    const auto& descriptor = model_.classes.at(owner.name);
    for (const frontend::Function& method : owner.methods) {
      LowerFunction(method, descriptor.methods.at(method.name), &owner);
    }
  }
  for (const auto& owner : source_.classes) {
    LowerFieldDefaultInitializers(owner);
  }
  for (const auto& global : source_.globals) {
    const auto& initializer = *global.initializer;
    const auto& type = global.reactivity == frontend::Reactivity::Computed
                           ? model_.expression_types.at(&initializer)
                           : model_.globals.at(global.name).type;
    LowerInitializer(InitializerKey(InitializerKind::Global, global.name), initializer, type,
                     global.location);
  }
  for (std::size_t index = 0; index < model_.closures.size(); ++index) {
    LowerClosure(index);
  }
  for (const auto& generated : model_.generated_functions) {
    LowerFunction(*generated.declaration, generated.signature);
  }
  // 降低构造时还会登记父类构造；按索引消费增长中的工作表，不借用可能失效的迭代器。
  std::size_t constructor_index = 0;
  while (constructor_index < pending_constructors_.size()) {
    const auto& owner = *pending_constructors_.at(constructor_index);
    ++constructor_index;
    const auto& descriptor = model_.classes.at(owner.name);
    if (owner.constructor) {
      LowerFunction(*owner.constructor, descriptor.constructor, &owner);
    } else {
      frontend::Function constructor;
      constructor.name = frontend::kConstructorName;
      constructor.location = owner.location;
      LowerFunction(constructor, descriptor.constructor, &owner);
    }
  }
  RegisterBuiltinMembers();
  ResolveCallValueTypes();
  LowerReflection();
  BuildNativeClassContracts();
  return {.program = std::move(program_), .diagnostics = std::move(diagnostics_)};
}

void Lowerer::AddDiagnostic(frontend::SourceLocation location, std::string message) {
  diagnostics_.push_back({
      .location = location,
      .message = std::move(message),
      .source_path =
          source_.sources.empty() ? std::string() : source_.sources.at(location.source_id).path,
  });
}

void Lowerer::BuildMethodSelectors() {
  for (const auto& interface : source_.interfaces) {
    for (const auto& method : interface.methods) {
      const auto key = QualifiedMemberKey({.owner = interface.name, .name = method.name});
      const auto selector = static_cast<std::uint32_t>(method_selectors_.size());
      method_selectors_.emplace(key, selector);
    }
  }
  for (const auto& owner : source_.classes) {
    for (const auto& method : owner.methods) {
      if (method.IsVirtualMethod()) {
        const auto selector = static_cast<std::uint32_t>(method_selectors_.size());
        method_selectors_.emplace(MethodKey(owner.name, method), selector);
      }
    }
  }
}

void Lowerer::BuildClassTable() {
  BuildMethodSelectors();
  const auto first_class = program_.classes.size();
  for (const frontend::Class& source_class : source_.classes) {
    const auto class_id = static_cast<ClassId>(program_.classes.size());
    class_ids_.emplace(source_class.name, class_id);
    program_.classes.emplace_back();
  }
  for (std::size_t index = 0; index < source_.classes.size(); ++index) {
    const auto& source_class = source_.classes[index];
    const auto& class_info = model_.classes.at(source_class.name);
    auto descriptor = BuildClass(source_class, class_info);
    program_.classes.at(first_class + index) = std::move(descriptor);
    RegisterClassMembers(class_info);
  }
  for (const auto& source : source_.interfaces) {
    const auto& descriptor = model_.interfaces.at(source.name);
    const auto receiver = RegisterRuntimeType(descriptor.type);
    for (const auto& method : source.methods) {
      const auto& signature = descriptor.methods.at(method.name);
      const std::array captures{MakeReceiverCapture(descriptor.type)};
      const auto wrapper = CallableClass(
          method_selectors_.at(QualifiedMemberKey({.owner = source.name, .name = method.name})),
          CallableMode::VirtualMethod, captures, &signature);
      program_.members.push_back({
          .receiver_type = receiver,
          .name = method.name,
          .kind = MemberKind::Method,
          .target = wrapper,
      });
    }
  }
}

Class Lowerer::BuildClass(const frontend::Class& source_class,
                          const frontend::ClassDescriptor& class_info) {
  Class output_class;
  output_class.name = source_class.name;
  output_class.value_layout = class_info.type.value_layout;
  if (output_class.value_layout != nullptr) {
    output_class.kind = Class::Kind::Struct;
  }
  output_class.native_key = source_class.native_key;
  const auto& source_path = source_.sources.at(source_class.location.source_id).path;
  switch (source_class.reflection_role) {
    case frontend::Class::ReflectionRole::None:
      break;
    case frontend::Class::ReflectionRole::Metadata:
      output_class.kind = Class::Kind::Metadata;
      break;
    case frontend::Class::ReflectionRole::Identity:
      output_class.kind = Class::Kind::ReflectionIdentity;
      break;
  }
  if (!source_class.native_key.empty()) {
    output_class.kind = Class::Kind::Host;
  }
  if (source_path == frontend::kErrorSourceName) {
    output_class.kind = Class::Kind::RuntimeError;
  }
  if (source_path == "builtin:DateParts") {
    output_class.kind = Class::Kind::DateParts;
  }
  output_class.dispatch_targets.resize(method_selectors_.size(), kInvalidFunctionTarget);
  for (const auto& name : class_info.interfaces) {
    const auto& interface = model_.interfaces.at(name);
    output_class.interfaces.push_back(interface.index);
  }
  // 语义层使用集合查询实现关系；输出按运行时编号规范化，避免哈希顺序改变原生缓存键。
  std::ranges::sort(output_class.interfaces);
  for (const auto& [signature, target] : class_info.virtual_targets) {
    const auto& [owner, name, kind] = signature;
    const auto selected = method_selectors_.find(MethodKey(owner, kind, name));
    if (selected != method_selectors_.end()) {
      output_class.dispatch_targets.at(selected->second) =
          function_ids_.at(MethodKey(target.owner, kind, target.member));
    }
  }
  const auto& declarations = declarations_->classes.at(source_class.name);
  output_class.declaration = declarations.declaration;
  if (class_info.base_class) {
    output_class.base_class = declarations_->nominals.at(*class_info.base_class);
  }
  output_class.field_types.reserve(class_info.field_order.size());
  for (const auto& name : class_info.field_order) {
    const auto identity = declarations.fields.at(name);
    const auto& field = class_info.fields.at(name);
    output_class.field_types.push_back(field.declaration->reactivity ==
                                               frontend::Reactivity::Computed
                                           ? CaptureCellType(frontend::Reactivity::Computed)
                                           : field.type);
    const auto initializer = field_initializers_.find(identity);
    output_class.fields.push_back({
        .declaration = identity,
        .type = RegisterRuntimeType(field.type),
        .visibility = field.visibility,
        .binding = field.binding,
        .reactivity = field.declaration->reactivity,
        .initializer =
            initializer == field_initializers_.end() ? kInvalidFunctionTarget : initializer->second,
        .default_location = field.declaration->initializer != nullptr
                                ? std::optional(field.declaration->initializer->location)
                                : std::nullopt,
    });
  }
  return output_class;
}

std::uint32_t Lowerer::AddFunctionId(const std::string& name) {
  const auto target = static_cast<std::uint32_t>(function_ids_.size());
  function_ids_.emplace(name, target);
  program_.functions.resize(function_ids_.size());
  return target;
}

void Lowerer::AddGlobalId(const std::string& name, InitializerKind kind) {
  const auto slot = static_cast<std::uint32_t>(program_.global_initializers.size());
  global_ids_.emplace(name, slot);
  const auto initializer = InitializerKey(kind, name);
  const auto function = AddFunctionId(initializer);
  program_.global_initializers.push_back(function);
}

void Lowerer::BuildFunctionTable() {
  for (const auto& function : source_.functions) {
    static_cast<void>(AddFunctionId(function.name));
  }
  for (const frontend::Class& owner : source_.classes) {
    for (const frontend::Function& method : owner.methods) {
      const auto name = MethodKey(owner.name, method);
      static_cast<void>(AddFunctionId(name));
    }
    const auto name = MethodKey(owner.name, DeclarationKind::Method, frontend::kConstructorName);
    if (model_.classes.at(owner.name).constructor_kind != frontend::ConstructorKind::Unavailable &&
        native_mode_ == NativeProgramMode::Reloadable) {
      static_cast<void>(AddFunctionId(name));
      pending_constructors_.push_back(&owner);
    }
  }
  for (const auto& owner : source_.classes) {
    for (const auto& field : owner.fields) {
      if (field.storage == frontend::MemberStorage::Static) {
        const auto key = QualifiedMemberKey({.owner = owner.name, .name = field.name});
        AddGlobalId(key, InitializerKind::StaticField);
      } else if (native_mode_ == NativeProgramMode::Reloadable && field.initializer != nullptr) {
        const auto target = AddFunctionId(
            InitializerKey(InitializerKind::InstanceField,
                           QualifiedMemberKey({.owner = owner.name, .name = field.name})));
        field_initializers_.emplace(declarations_->classes.at(owner.name)
                                        .fields.at(frontend::ClassFieldKey(owner.name, field.name)),
                                    target);
      }
    }
  }
  for (const auto& global : source_.globals) {
    AddGlobalId(global.name, InitializerKind::Global);
  }
  closure_ids_.clear();
  for (const auto& generated : model_.generated_functions) {
    static_cast<void>(AddFunctionId(generated.declaration->name));
  }
  for (std::size_t index = 0; index < model_.closures.size(); ++index) {
    const auto target = static_cast<std::uint32_t>(function_ids_.size());
    closure_ids_.push_back(target);
    function_ids_.emplace(ClosureName(target), target);
  }
  program_.functions.resize(function_ids_.size());
}

void Lowerer::BeginFunctionBody(Function& function, const frontend::Class* owner) {
  current_function_ = &function;
  current_owner_ = owner;
  returns_constructed_value_ = false;
  binding_registers_.clear();
  next_register_ = 0;
  double_constant_ids_.clear();
  scopes_.clear();
  controls_.clear();
  finalizers_.clear();
  current_handler_.reset();
}

void Lowerer::RecordParameterValueTypes(Function& function) {
  function.value_types.resize(function.parameter_count);
  if (function.signature) {
    const auto& signature = *function.signature;
    if (signature.receiver) {
      function.value_types.front() = program_.runtime_types.at(*signature.receiver);
    }
    for (std::size_t index = 0; index < signature.parameters.size(); ++index) {
      const auto& parameter = signature.parameters.at(index);
      auto type = program_.runtime_types.at(parameter.type);
      if (parameter.optional) {
        type = frontend::MakeNullableType(type);
      }
      function.value_types.at(index + signature.hidden_parameters) = type;
    }
    if (signature.HasDefaults()) {
      const auto base = signature.hidden_parameters + signature.parameters.size();
      for (std::size_t index = base; index < function.parameter_count; ++index) {
        function.value_types[index] = {
            .kind = frontend::TypeDescriptor::Kind::Bool,
            .name = frontend::kBoolTypeName,
        };
      }
    }
  }
}

void Lowerer::StoreFunction(Function function) {
  function.value_types.resize(function.register_count);
  const auto target = function_ids_.at(function.name);
  if (function.identity.revision == 0) {
    const auto named = declarations_->named_functions.find(function.name);
    function.identity.revision = declarations_->revision;
    if (named != declarations_->named_functions.end()) {
      function.identity.declaration = named->second;
    } else {
      function.identity.local = target + 1;
    }
  }
  program_.functions.at(target) = std::move(function);
}

void Lowerer::LowerCaptures(const frontend::Function& source,
                            const frontend::ClosureDescriptor& closure) {
  std::uint32_t offset = 0;
  for (const auto& capture : closure.captures) {
    const auto reg = AllocateRegister(source.location);
    RecordValueType(reg, capture.UsesCell() ? CaptureCellType(capture.reactivity) : capture.type);
    Emit({
        .opcode = Opcode::GetField,
        .dst = reg,
        .lhs = 0,
        .index = offset,
        .location = source.location,
    });
    offset += capture.UsesCell() ? 1U : FieldSlotCount(capture.type);
    scopes_.back().emplace(capture.name, Local{
                                             .reg = reg,
                                             .type = capture.type,
                                             .cell = capture.UsesCell(),
                                             .reactivity = capture.reactivity,
                                         });
    binding_registers_.emplace(capture.binding, reg);
  }
}

void Lowerer::LowerFunctionParameters(const frontend::Function& source,
                                      const frontend::FunctionDescriptor& function_info,
                                      const frontend::Class* owner,
                                      const frontend::ClosureDescriptor* closure) {
  const auto& described = current_function_->signature;
  if (!described) {
    std::unreachable();
  }
  const auto& signature = *described;
  const bool has_receiver = signature.receiver.has_value();
  const auto* owner_info = owner != nullptr ? &model_.classes.at(owner->name) : nullptr;
  const auto* constructor = ScriptConstructorOwner(source, owner_info);
  const auto count = static_cast<std::uint32_t>(signature.parameters.size());
  const auto parameter_base = signature.hidden_parameters;
  static_cast<void>(AllocateRegisterWindow(current_function_->parameter_count, source.location));
  if (closure != nullptr) {
    RecordValueType(0, closure->type);
  }
  if (has_receiver) {
    DeclareLocal(frontend::kReceiverName, 0, owner_info->type, source.location, source.body.get());
  }
  if (constructor != nullptr) {
    // 普通初值仍按声明环境绑定；内部接收者只供延迟 computed 捕获，构造形参尚未进入作用域。
    LowerConstructorInitializers(*constructor);
  }
  if (closure != nullptr) {
    LowerCaptures(source, *closure);
  }
  // 完整参数窗口建立后，再为可捕获的参数分配共享槽位。
  for (std::size_t index = 0; index < source.parameters.size(); ++index) {
    const auto& parameter = source.parameters.at(index);
    if (parameter.binding != frontend::Parameter::Binding::Local) {
      continue;
    }
    auto reg = static_cast<RegisterId>(index) + parameter_base;
    const auto& type =
        function_info.parameters.at(function_info.parameter_indices.at(parameter.name)).type;
    if (parameter.initializer && function_info.parameters.at(index).has_default) {
      reg = LowerDefaultValue(
          *parameter.initializer, {.reg = reg, .type = current_function_->value_types.at(reg)},
          parameter_base + count + static_cast<RegisterId>(index), type, parameter.location);
    }
    DeclareLocal(parameter.name, reg, type, parameter.location, &parameter);
  }
}

CallSignature::Parameter Lowerer::DescribeCallParameter(
    const frontend::FunctionDescriptor& source,
    const frontend::FunctionDescriptor::Parameter& parameter) {
  return {
      .name = parameter.name,
      .type = RegisterRuntimeType(parameter.type),
      .optional = source.optional_parameters.contains(parameter.name),
      .rest = parameter.rest,
      .has_default = parameter.has_default,
  };
}

CallSignature Lowerer::DescribeCallSignature(const frontend::FunctionDescriptor& source) {
  CallSignature signature;
  if (source.narrowed_parameter) {
    signature.narrowed_parameter = RegisterRuntimeType(*source.narrowed_parameter);
  }
  if (source.false_narrowed_parameter) {
    signature.false_narrowed_parameter = RegisterRuntimeType(*source.false_narrowed_parameter);
  }
  for (const auto& parameter : source.parameters) {
    signature.parameters.push_back(DescribeCallParameter(source, parameter));
  }
  if (source.return_type.kind != frontend::TypeDescriptor::Kind::Void) {
    signature.result = RegisterRuntimeType(source.return_type);
  }
  return signature;
}

const frontend::ClassDescriptor* Lowerer::ScriptConstructorOwner(
    const frontend::Function& source,
    const frontend::ClassDescriptor* owner) {
  return owner != nullptr && source.name == frontend::kConstructorName &&
                 owner->declaration->native_key.empty()
             ? owner
             : nullptr;
}

namespace {

frontend::TypeDescriptor FunctionReturnType(const frontend::Function& source,
                                            const frontend::FunctionDescriptor& signature,
                                            const frontend::ClassDescriptor* constructor) {
  if (constructor != nullptr) {
    if (constructor->type.value_layout != nullptr) {
      return constructor->type;
    }
    return {.kind = frontend::TypeDescriptor::Kind::Void, .name = frontend::kVoidTypeName};
  }
  if (source.is_setter && signature.setter_return_type) {
    return *signature.setter_return_type;
  }
  return signature.return_type;
}

}  // namespace

Function Lowerer::PrepareFunction(const frontend::Function& source,
                                  const frontend::FunctionDescriptor& function_info,
                                  const frontend::Class* owner,
                                  std::optional<std::size_t> closure_index) {
  Function function;
  const auto* owner_info = owner != nullptr ? &model_.classes.at(owner->name) : nullptr;
  const auto* constructor = ScriptConstructorOwner(source, owner_info);
  function.is_generated_constructor = constructor != nullptr && constructor->UsesFieldConstructor();
  function.location = source.location;
  const auto identity = declarations_->functions.find(&source);
  if (identity != declarations_->functions.end()) {
    function.identity = identity->second;
  }
  function.is_async = source.is_async;
  function.native_symbol = source.native_symbol;
  function.visibility = source.visibility;
  function.is_exported =
      owner == nullptr && !closure_index &&
      (native_mode_ == NativeProgramMode::Reloadable || source.location.source_id == 0) &&
      source.export_kind == frontend::ExportKind::Exported;
  if (closure_index) {
    function.name = ClosureName(closure_ids_.at(*closure_index));
  } else {
    function.name = owner == nullptr ? source.name : MethodKey(owner->name, source);
  }
  function.return_type = FunctionReturnType(source, function_info, constructor);
  const bool has_receiver =
      owner_info != nullptr && source.storage == frontend::MemberStorage::Instance;
  function.struct_receiver = has_receiver && owner_info->type.value_layout != nullptr &&
                             constructor == nullptr && !function.is_async;
  const auto masks = constructor != nullptr ? ConstructorMaskCount(*constructor) : 0;
  auto& signature = function.signature.emplace();
  signature.hidden_parameters =
      static_cast<std::uint8_t>(has_receiver || closure_index.has_value());
  if (function_info.narrowed_parameter) {
    signature.narrowed_parameter = RegisterRuntimeType(*function_info.narrowed_parameter);
  }
  if (function_info.false_narrowed_parameter) {
    signature.false_narrowed_parameter =
        RegisterRuntimeType(*function_info.false_narrowed_parameter);
  }
  const auto parameters = function.is_generated_constructor || source.is_getter
                              ? std::span<const frontend::FunctionDescriptor::Parameter>{}
                              : std::span(function_info.parameters);
  for (const auto& parameter : parameters) {
    signature.parameters.push_back(DescribeCallParameter(function_info, parameter));
  }
  if (function.return_type.kind != frontend::TypeDescriptor::Kind::Void) {
    signature.result = RegisterRuntimeType(function.return_type);
  }
  if (has_receiver) {
    signature.receiver = RegisterRuntimeType(owner_info->type);
  }
  if (masks != 0) {
    const auto integer = RegisterRuntimeType(
        {.kind = frontend::TypeDescriptor::Kind::Int, .name = frontend::kIntTypeName});
    for (std::uint32_t index = 0; index < masks; ++index) {
      signature.parameters.push_back(
          {.name = "$provided" + std::to_string(index), .type = integer});
    }
  }
  const auto parameter_count = signature.parameters.size();
  function.parameter_count =
      static_cast<std::uint32_t>(parameter_count + signature.hidden_parameters);
  if (signature.HasDefaults()) {
    function.parameter_count += static_cast<std::uint32_t>(parameter_count);
  }
  RecordParameterValueTypes(function);
  return function;
}

void Lowerer::LowerFunction(const frontend::Function& source,
                            const frontend::FunctionDescriptor& function_info,
                            const frontend::Class* owner,
                            std::optional<std::size_t> closure_index) {
  auto function = PrepareFunction(source, function_info, owner, closure_index);
  if (source.intrinsic) {
    LowerIntrinsicFunction(std::move(function), source, owner, *source.intrinsic);
    return;
  }
  if (!source.native_symbol.empty()) {
    function.register_count = std::max(function.parameter_count, 1U);
    StoreFunction(std::move(function));
    return;
  }
  // struct 构造器的显式和隐式 return 都返回当前接收值。
  const auto returns_constructed_value = owner != nullptr &&
                                         source.name == frontend::kConstructorName &&
                                         function.return_type.value_layout != nullptr;
  BeginFunctionBody(function, owner);
  returns_constructed_value_ = returns_constructed_value;
  PushScope();

  const auto* closure = closure_index ? &model_.closures.at(*closure_index) : nullptr;
  LowerFunctionParameters(source, function_info, owner, closure);

  if (source.body != nullptr) {
    for (const auto& child : source.body->statements) {
      LowerStatement(*child);
    }
  } else if (closure != nullptr) {
    const auto& expression = *std::get<const frontend::Expression*>(closure->body);
    RegisterId result = 0;
    if (const auto& constant = closure->reader_constant) {
      result = EmitConstantValue(*constant, expression.location);
      // 枚举常量在 getter 内沿用未装箱序号；其声明类型决定返回时的表示。
      RecordValueType(result, model_.expression_types.at(&expression), ValueTypeRecording::Declare);
    } else {
      result = LowerCheckedExpression(expression).reg;
    }
    Emit({.opcode = Opcode::Return, .dst = result, .location = expression.location});
  }
  PopScope();

  bool returns_void = function.return_type.kind == frontend::TypeDescriptor::Kind::Void;
  if (source.is_async && function.return_type.kind == frontend::TypeDescriptor::Kind::Future) {
    const auto arguments = model_.generic_arguments.find(function.return_type.name);
    returns_void = arguments != model_.generic_arguments.end() && arguments->second.size() == 1 &&
                   arguments->second.front().kind == frontend::TypeDescriptor::Kind::Void;
  }
  if ((returns_void || returns_constructed_value) &&
      (source.body == nullptr || model_.control_flow.at(source.body.get()).can_fall_through)) {
    const RegisterId result = returns_constructed_value ? 0 : AllocateRegister(source.location);
    if (!returns_constructed_value) {
      Emit({.opcode = Opcode::LoadNull, .dst = result, .location = source.location});
    }
    Emit({.opcode = Opcode::Return, .dst = result, .location = source.location});
  }
  function.register_count = next_register_;

  StoreFunction(std::move(function));
  current_function_ = nullptr;
}

void Lowerer::LowerStatement(const frontend::Statement& statement) {
  switch (statement.kind) {
    case frontend::Statement::Kind::VariableDeclaration:
      LowerVariableDeclaration(statement);
      break;
    case frontend::Statement::Kind::Return:
      LowerReturn(statement);
      break;
    case frontend::Statement::Kind::Throw: {
      const auto value = LowerExpression(*statement.expression);
      Emit({.opcode = Opcode::Throw, .lhs = value.reg, .location = statement.location});
      break;
    }
    case frontend::Statement::Kind::Try:
      LowerTry(statement);
      break;
    case frontend::Statement::Kind::Expression:
      if (statement.expression != nullptr) {
        const auto value = LowerExpression(*statement.expression);
        if (statement.echo && value.type.kind != frontend::TypeDescriptor::Kind::Void) {
          Emit({.opcode = Opcode::Print, .lhs = value.reg, .location = statement.location});
        }
      }
      break;
    case frontend::Statement::Kind::Block:
      LowerBlock(statement);
      break;
    case frontend::Statement::Kind::If:
      LowerIf(statement);
      break;
    case frontend::Statement::Kind::While:
      LowerWhile(statement);
      break;
    case frontend::Statement::Kind::For:
      LowerFor(statement);
      break;
    case frontend::Statement::Kind::ForEach:
      LowerForEach(statement);
      break;
    case frontend::Statement::Kind::Switch:
      LowerSwitch(statement);
      break;
    case frontend::Statement::Kind::Break:
    case frontend::Statement::Kind::Continue:
      LowerControlExit(statement);
      break;
  }
}

void Lowerer::LowerBlock(const frontend::Statement& statement) {
  PushScope();
  for (const std::unique_ptr<frontend::Statement>& child : statement.statements) {
    LowerStatement(*child);
  }
  PopScope();
}

Lowerer::LoweredValue Lowerer::LowerExpression(const frontend::Expression& expression) {
  if (const auto read = model_.reactive_reads.find(&expression);
      read != model_.reactive_reads.end()) {
    return LowerClosureValue(expression, read->second);
  }
  return LowerCheckedExpression(expression);
}

Lowerer::LoweredValue Lowerer::LowerCheckedExpression(const frontend::Expression& expression) {
  const auto first_temporary = next_register_;
  auto value = LowerExpressionValue(expression);
  const auto record_definition = [&] {
    const auto& types = current_function_->value_types;
    // 部分 builtin 的结果类型由表达式首次声明，尚未进入稀疏类型表。
    const auto recorded = value.reg < types.size() ? types[value.reg] : frontend::TypeDescriptor{};
    const auto changes_class_layout = recorded.kind == frontend::TypeDescriptor::Kind::Class &&
                                      value.type.kind == frontend::TypeDescriptor::Kind::Class &&
                                      recorded.name != value.type.name;
    const auto changes_value_layout =
        value.reg >= first_temporary && recorded.kind != frontend::TypeDescriptor::Kind::Invalid &&
        (recorded.value_layout != nullptr || value.type.value_layout != nullptr) &&
        !frontend::IsSameType(recorded, value.type);
    if (changes_class_layout || changes_value_layout) {
      // 收窄后的类布局和聚合表示必须落入独立寄存器，不能覆盖原绑定的声明类型。
      const auto converted = AllocateRegister(expression.location);
      RecordValueType(converted, value.type, ValueTypeRecording::Declare);
      Emit({
          .opcode = Opcode::Move,
          .dst = converted,
          .lhs = value.reg,
          .location = expression.location,
      });
      value.reg = converted;
    }
    if (value.reg >= first_temporary) {
      RecordValueType(value.reg, value.type, ValueTypeRecording::Declare);
    }
  };
  record_definition();
  if (const auto read = model_.reactive_loads.find(&expression);
      read != model_.reactive_loads.end()) {
    const auto result = AllocateRegister(expression.location);
    const auto& payload = read->second;
    RecordValueType(result, payload);
    Emit({
        .opcode = Opcode::CallIndirect,
        .dst = result,
        .rhs = value.reg,
        .location = expression.location,
        .no_normal_return = payload.kind == frontend::TypeDescriptor::Kind::Never,
    });
    value = {.reg = result, .type = payload};
  }
  using Kind = frontend::TypeDescriptor::Kind;
  using frontend::Expression;
  if ((value.type.kind == Kind::Future || value.type.kind == Kind::Completer) &&
      (expression.kind == Expression::Kind::Call || expression.kind == Expression::Kind::Member ||
       expression.kind == Expression::Kind::Await)) {
    const auto async = model_.async_calls.find(&expression);
    if (async == model_.async_calls.end() ||
        (async->second.operation != AsyncOperation::NewCompleter &&
         async->second.operation != AsyncOperation::CompleterFuture &&
         async->second.operation != AsyncOperation::Then)) {
      const auto type = RegisterRuntimeType(value.type);
      const auto identity = EmitTemporary(
          {.opcode = Opcode::LoadInt, .immediate = type, .location = expression.location});
      const auto result = AllocateRegister(expression.location);
      const std::array arguments{value.reg, identity};
      EmitBuiltinCall(Builtin::BindRuntimeType, result, arguments, expression.location);
      value.reg = result;
    }
  }
  const auto conversion = model_.checked_conversions.find(&expression);
  if (conversion != model_.checked_conversions.end()) {
    value = LowerConversion(value, conversion->second, expression.location);
  }
  record_definition();
  return value;
}

Lowerer::LoweredValue Lowerer::LowerConversion(LoweredValue value,
                                               const frontend::TypeDescriptor& target,
                                               frontend::SourceLocation location) {
  if (frontend::IsSameType(value.type, target)) {
    return value;
  }
  if (target.kind == frontend::TypeDescriptor::Kind::Dynamic) {
    if (value.type.kind != frontend::TypeDescriptor::Kind::Enum) {
      const auto boxed = AllocateRegister(location);
      RecordValueType(boxed, target);
      Emit({.opcode = Opcode::Move, .dst = boxed, .lhs = value.reg, .location = location});
      return {.reg = boxed, .type = target};
    }
    const auto layout = RegisterEnumType(value.type);
    const auto boxed = AllocateRegister(location);
    RecordValueType(boxed, target);
    std::optional<std::size_t> null_jump;
    if (value.type.nullable) {
      Emit({.opcode = Opcode::LoadNull, .dst = boxed, .location = location});
      null_jump = BeginNullSafe(value.reg, location);
    }
    Emit({.opcode = Opcode::NewInstance, .dst = boxed, .index = layout, .location = location});
    Emit({.opcode = Opcode::SetField, .dst = boxed, .lhs = value.reg, .location = location});
    if (null_jump) {
      BindJump(*null_jump);
    }
    return {.reg = boxed, .type = target};
  }
  if (value.type.kind == frontend::TypeDescriptor::Kind::Enum) {
    value = LowerConversion(
        value,
        {.kind = frontend::TypeDescriptor::Kind::Dynamic, .name = frontend::kDynamicTypeName},
        location);
  }
  const auto index = RegisterRuntimeType(target);
  auto result = AllocateRegister(location);
  Emit({
      .opcode = Opcode::CheckedCast,
      .dst = result,
      .lhs = value.reg,
      .index = index,
      .location = location,
  });
  if (target.kind == frontend::TypeDescriptor::Kind::Enum) {
    const auto boxed = result;
    result = AllocateRegister(location);
    RecordValueType(result, target);
    EmitEnumOrdinal(result, boxed, location);
  }
  return {.reg = result, .type = target};
}

void Lowerer::EmitEnumOrdinal(RegisterId result,
                              RegisterId boxed,
                              frontend::SourceLocation location) {
  std::optional<std::size_t> null_jump;
  if (current_function_->value_types.at(result).nullable) {
    Emit({.opcode = Opcode::LoadNull, .dst = result, .location = location});
    null_jump = BeginNullSafe(boxed, location);
  }
  Emit({.opcode = Opcode::GetField, .dst = result, .lhs = boxed, .location = location});
  if (null_jump) {
    BindJump(*null_jump);
  }
}

Lowerer::LoweredValue Lowerer::LowerExpressionValue(const frontend::Expression& expression) {
  using Kind = frontend::Expression::Kind;
  const auto kind = expression.kind;
  if (kind == Kind::Call) {
    if (model_.array_algorithms.contains(&expression)) {
      return LowerArrayAlgorithm(expression);
    }
    if (model_.collection_constructions.contains(&expression)) {
      return LowerCollectionConstruction(expression);
    }
  }
  if ((kind == Kind::Call || kind == Kind::Member || kind == Kind::Index) &&
      model_.builtin_calls.contains(&expression)) {
    return LowerBuiltin(expression);
  }
  if ((kind == Kind::Call || kind == Kind::Member) && model_.async_calls.contains(&expression)) {
    return LowerAsyncCall(expression);
  }
  switch (expression.kind) {
    case frontend::Expression::Kind::NullLiteral: {
      const auto reg = AllocateRegister(expression.location);
      Emit({.opcode = Opcode::LoadNull, .dst = reg, .location = expression.location});
      return {
          .reg = reg,
          .type = {.kind = frontend::TypeDescriptor::Kind::Null, .name = frontend::kNullTypeName},
      };
    }
    case frontend::Expression::Kind::IntegerLiteral:
      return LowerIntegerLiteral(expression);
    case frontend::Expression::Kind::BooleanLiteral: {
      const auto reg = EmitBooleanConstant(expression.boolean_value, expression.location);
      return {
          .reg = reg,
          .type = {.kind = frontend::TypeDescriptor::Kind::Bool, .name = frontend::kBoolTypeName},
      };
    }
    case frontend::Expression::Kind::DoubleLiteral:
      return EmitDoubleConstant(expression.double_value, expression.location);
    case frontend::Expression::Kind::StringLiteral:
      return EmitStringConstant(expression.text, expression.location);
    case frontend::Expression::Kind::StringInterpolation:
      return LowerStringInterpolation(expression);
    case frontend::Expression::Kind::ArrayLiteral:
      return LowerArrayLiteral(expression);
    case frontend::Expression::Kind::MapLiteral:
      return LowerMapLiteral(expression);
    case frontend::Expression::Kind::Index:
      return LowerIndex(expression);
    case frontend::Expression::Kind::Name:
      return LowerName(expression);
    case frontend::Expression::Kind::Lambda:
      return LowerFunctionValue(expression);
    case frontend::Expression::Kind::TypeTest:
    case frontend::Expression::Kind::TypeCast:
      return LowerTypeOperation(expression);
    case frontend::Expression::Kind::Match:
      return LowerMatch(expression);
    case frontend::Expression::Kind::Await:
      return LowerAwait(expression);
    case frontend::Expression::Kind::Conditional:
      return LowerConditional(expression);
    case frontend::Expression::Kind::NullSafeChain:
      return LowerNullSafeChain(expression);
    case frontend::Expression::Kind::GuardedReceiver:
      return guarded_receiver_->value;
    case frontend::Expression::Kind::Unary:
      return LowerUnary(expression);
    case frontend::Expression::Kind::Binary:
      return LowerBinary(expression);
    case frontend::Expression::Kind::CompoundAssignment:
      return LowerCompoundAssignment(expression);
    case frontend::Expression::Kind::Call:
      return LowerCall(expression);
    case frontend::Expression::Kind::Member:
      return LowerMember(expression);
  }
  std::unreachable();
}

Lowerer::LoweredValue Lowerer::LowerAssignment(const frontend::Expression& expression) {
  if (IsDynamicMember(*expression.left)) {
    return LowerDynamicAssignment(expression);
  }
  const auto& left = *expression.left;
  if (left.kind == frontend::Expression::Kind::Name) {
    return LowerNameAssignment(expression);
  }
  if (left.kind == frontend::Expression::Kind::Member) {
    return LowerMemberAssignment(expression);
  }
  if (left.kind == frontend::Expression::Kind::Index) {
    return LowerIndexAssignment(expression);
  }
  std::unreachable();
}

Lowerer::LoweredValue Lowerer::LowerName(const frontend::Expression& expression) {
  const Local* local = FindLocal(expression.text);
  if (local == nullptr) {
    if (const auto global = model_.globals.find(expression.text); global != model_.globals.end()) {
      return LowerGlobalMutationTarget(global->second, expression.location, MutationAccess::Read)
          .value;
    }
    return LowerFunctionValue(expression);
  }
  auto value = ReadLocal(*local, expression.location);
  const auto& refined = model_.expression_types.at(&expression);
  return LowerRefinement(value, refined, expression.location);
}

Lowerer::LoweredValue Lowerer::LowerRefinement(LoweredValue value,
                                               const frontend::TypeDescriptor& refined,
                                               frontend::SourceLocation location) {
  using Kind = frontend::TypeDescriptor::Kind;
  const bool source_nominal = IsNominalType(value.type.kind);
  const bool target_nominal = IsNominalType(refined.kind);
  const bool changes_kind = value.type.kind != refined.kind && !(source_nominal && target_nominal);
  if (changes_kind || value.type.value_layout != refined.value_layout) {
    // 特化后的不可达收窄也必须产生合法表示；dynamic 中间寄存器承担装箱和解码。
    if (value.type.kind != Kind::Dynamic) {
      value = LowerConversion(value, {.kind = Kind::Dynamic, .name = frontend::kDynamicTypeName},
                              location);
    }
    return LowerConversion(value, refined, location);
  }
  value.type = refined;
  return value;
}

Lowerer::LoweredValue Lowerer::LowerAwait(const frontend::Expression& expression) {
  const auto& awaited = *expression.operand;
  const auto* input = &awaited;
  if (IsFutureFactoryCall(awaited, model_) && awaited.callee->text == "value") {
    const auto& payload = *awaited.arguments.front().value;
    const auto kind = model_.expression_types.at(&payload).kind;
    using Kind = frontend::TypeDescriptor::Kind;
    if (kind == Kind::Int || kind == Kind::Double || kind == Kind::Bool || kind == Kind::Null) {
      // 直接 await 的标量工厂没有可观察的 Future 身份；保留一次载荷求值和 await 边界。
      input = &payload;
    }
  }
  const auto operand = LowerExpression(*input);
  const auto result = AllocateRegister(expression.location);
  const auto& type = model_.expression_types.at(&expression);
  const bool converts_enum = type.kind == frontend::TypeDescriptor::Kind::Enum &&
                             (operand.type.kind == frontend::TypeDescriptor::Kind::Future ||
                              operand.type.kind == frontend::TypeDescriptor::Kind::Dynamic);
  if (converts_enum) {
    RecordValueType(result, {
                                .kind = frontend::TypeDescriptor::Kind::Dynamic,
                                .name = frontend::kDynamicTypeName,
                            });
  }
  Emit({
      .opcode = Opcode::Await,
      .dst = result,
      .lhs = operand.reg,
      .location = expression.location,
  });
  if (converts_enum) {
    return LowerConversion(
        {
            .reg = result,
            .type =
                {
                    .kind = frontend::TypeDescriptor::Kind::Dynamic,
                    .name = frontend::kDynamicTypeName,
                },
        },
        type, expression.location);
  }
  return {.reg = result, .type = type};
}

Lowerer::LoweredValue Lowerer::LowerNameAssignment(const frontend::Expression& expression) {
  const auto& left = *expression.left;
  const auto& right = *expression.right;
  const Local* local = FindLocal(left.text);
  if (local == nullptr) {
    const auto value = LowerExpression(right);
    const auto& global = model_.globals.at(left.text);
    const auto target = LowerGlobalMutationTarget(global, left.location, MutationAccess::Write);
    StoreMutationTarget(target, value, left.location);
    return {.reg = value.reg, .type = global.type};
  }
  const LoweredValue value = LowerExpression(right);
  Emit({
      .opcode = local->cell ? Opcode::SetField : Opcode::Move,
      .dst = local->reg,
      .lhs = value.reg,
      .location = left.location,
  });
  return {.reg = local->cell ? value.reg : local->reg, .type = local->type};
}

Lowerer::LoweredValue Lowerer::LowerMemberAssignment(const frontend::Expression& expression) {
  const auto& left = *expression.left;
  const auto& right = *expression.right;
  const auto member = model_.static_members.find(&left);
  if (member != model_.static_members.end()) {
    const auto value = LowerExpression(right);
    Emit({
        .opcode = Opcode::SetGlobal,
        .lhs = value.reg,
        .index = global_ids_.at(
            QualifiedMemberKey({.owner = member->second.owner, .name = member->second.member})),
        .location = left.location,
    });
    return value;
  }
  const auto* receiver_type =
      model_.super_members.contains(&left) ? nullptr : model_.FindValueType(*left.object);
  if (receiver_type != nullptr && receiver_type->value_layout != nullptr) {
    const auto destination = LowerMemberMutationTarget(left, MutationAccess::Write);
    const auto value = LowerExpression(right);
    StoreMutationTarget(destination, value, left.location);
    return value;
  }
  const LoweredValue object = SnapshotBefore(LowerMemberReceiver(left), right);
  const auto& class_info = MemberClass(left, object.type);
  const auto method = class_info.methods.find(left.text);
  if (method != class_info.methods.end() && method->second.is_setter) {
    const auto value = LowerExpression(right);
    const auto& method_owner = method->second.setter_owner;
    EmitSetterCall(
        ResolveMethodCall(left, MethodKey(method_owner, DeclarationKind::Setter, left.text)),
        object, value.reg, left.location);
    return {.reg = value.reg, .type = method->second.setter_parameter_type.value_or(value.type)};
  }
  const auto& field = class_info.fields.at(class_info.FieldKey(left.text));
  const auto value = LowerExpression(right);
  Emit(
      {
          .opcode = Opcode::SetField,
          .dst = object.reg,
          .lhs = value.reg,
          .index = field.index,
          .location = left.location,
          .field_declaration = FieldDeclaration(object.type, field.index),
      },
      model_.initializing_signal_fields.contains(&left) ? FieldWrite::Initialization
                                                        : FieldWrite::Mutation);
  return {.reg = value.reg, .type = field.type};
}

Lowerer::LoweredValue Lowerer::LowerIndexAssignment(const frontend::Expression& expression) {
  const auto& left = *expression.left;
  const auto& right = *expression.right;
  const auto array_before_index = SnapshotBefore(LowerExpression(*left.object), *left.index);
  const auto array = SnapshotBefore(array_before_index, right);
  const auto index = SnapshotBefore(LowerExpression(*left.index), right);
  const auto& element_type = model_.expression_types.at(&left);
  const auto value = LowerExpression(right);
  EmitIndexWrite(array, index.reg, value.reg, left.location);
  return {.reg = value.reg, .type = element_type};
}

std::optional<Lowerer::LoweredValue> Lowerer::LowerSuperGetter(
    const frontend::Expression& expression) {
  if (expression.object->kind == frontend::Expression::Kind::Name &&
      expression.object->text == frontend::kSuperName) {
    const auto member = model_.super_members.find(&expression);
    if (member != model_.super_members.end()) {
      const auto& signature =
          model_.classes.at(member->second.owner).methods.at(member->second.member);
      if (signature.is_getter) {
        const auto* receiver = FindLocal(frontend::kReceiverName);
        if (receiver != nullptr) {
          return LowerGetter(expression, ReadLocal(*receiver, expression.location));
        }
      }
    }
  }
  return std::nullopt;
}

Lowerer::LoweredValue Lowerer::LowerMember(const frontend::Expression& expression) {
  const auto& result_type = model_.expression_types.at(&expression);
  if (IsDynamicMember(expression)) {
    return LowerDynamicMember(expression);
  }
  if (const auto getter = LowerSuperGetter(expression)) {
    return *getter;
  }
  if (model_.interface_members.contains(&expression) ||
      model_.instance_members.contains(&expression) ||
      model_.builtin_method_values.contains(&expression) ||
      model_.super_members.contains(&expression)) {
    return LowerFunctionValue(expression);
  }
  const auto static_member = model_.static_members.find(&expression);
  if (static_member != model_.static_members.end()) {
    const auto& member = static_member->second;
    const auto& owner = model_.classes.at(member.owner);
    if (owner.methods.contains(member.member)) {
      return LowerFunctionValue(expression);
    }
    const auto result = AllocateRegister(expression.location);
    Emit({
        .opcode = Opcode::GetGlobal,
        .dst = result,
        .index = global_ids_.at(QualifiedMemberKey({.owner = member.owner, .name = member.member})),
        .location = expression.location,
    });
    return {.reg = result, .type = result_type};
  }
  if (result_type.kind == frontend::TypeDescriptor::Kind::Function) {
    const auto& object_type = *model_.FindValueType(*expression.object);
    const auto name = frontend::NonNullableTypeName(object_type);
    const auto* owner = FindClass(name);
    if (owner != nullptr && owner->methods.contains(expression.text) &&
        !owner->methods.at(expression.text).is_getter) {
      return LowerFunctionValue(expression);
    }
  }
  if (expression.object->kind == frontend::Expression::Kind::Name &&
      FindLocal(expression.object->text) == nullptr) {
    const auto type = model_.types.find(expression.object->text);
    if (type != model_.types.end() && type->second.kind == frontend::TypeDescriptor::Kind::Enum) {
      return LowerEnumMember(expression, type->second);
    }
  }
  return LowerObjectMember(expression);
}

Lowerer::LoweredValue Lowerer::LowerObjectMember(const frontend::Expression& expression) {
  std::optional<StructReceiver> place;
  const auto object = LowerMutableMemberReceiver(expression, place);
  const auto& class_info = MemberClass(expression, object.type);
  const auto field = class_info.fields.find(class_info.FieldKey(expression.text));
  if (field == class_info.fields.end()) {
    return LowerGetter(expression, object, place ? &*place : nullptr);
  }
  const RegisterId result = AllocateRegister(expression.location);
  const auto& member = field->second;
  RecordValueType(result, member.type);
  Emit({
      .opcode = Opcode::GetField,
      .dst = result,
      .lhs = object.reg,
      .index = member.index,
      .location = expression.location,
      .field_declaration = FieldDeclaration(object.type, member.index),
  });
  return {.reg = result, .type = member.type};
}

Lowerer::LoweredValue Lowerer::LowerGetter(const frontend::Expression& expression,
                                           const LoweredValue& object,
                                           const StructReceiver* place) {
  const auto location = expression.location;
  const auto& signature = MemberClass(expression, object.type).methods.at(expression.text);
  const auto& method_owner = signature.member_owner;
  const auto base = AllocateRegister(location);
  Emit({.opcode = Opcode::Move, .dst = base, .lhs = object.reg, .location = location});
  const auto& result_type = model_.expression_types.at(&expression);
  if (signature.intrinsic == Builtin::Reflection) {
    const auto result = EmitReflectionCall(signature, base, location, 1);
    return {.reg = result, .type = result_type};
  }
  const std::string method_key = MethodKey(method_owner, DeclarationKind::Getter, expression.text);
  const auto target = ResolveMethodCall(expression, method_key);
  const auto result = AllocateRegister(location);
  RecordValueType(result, result_type);
  Emit({
      .opcode = target.opcode,
      .dst = result,
      .lhs = base,
      .immediate = 1,
      .index = target.index,
      .location = location,
      .binding_receiver =
          target.opcode == Opcode::Call ? ReceiverDeclaration(object.type) : std::nullopt,
      .struct_receiver =
          place == nullptr ? nullptr : std::make_shared<const StructReceiver>(*place),
  });
  return {.reg = result, .type = result_type};
}

Lowerer::LoweredValue Lowerer::LowerCall(const frontend::Expression& expression) {
  if (IsDynamicMember(*expression.callee)) {
    return LowerDynamicMethodCall(expression);
  }
  const auto callee_type = model_.expression_types.find(expression.callee.get());
  if (callee_type != model_.expression_types.end() &&
      callee_type->second.kind == frontend::TypeDescriptor::Kind::Dynamic) {
    return LowerDynamicCall(expression);
  }
  if (model_.interface_members.contains(&expression)) {
    return LowerInterfaceCall(expression);
  }
  const auto static_member = model_.static_members.find(&expression);
  if (static_member != model_.static_members.end()) {
    const auto& member = static_member->second;
    const auto& signature = model_.classes.at(member.owner).methods.at(member.member);
    return LowerInvocation(
        expression, signature,
        function_ids_.at(QualifiedMemberKey({.owner = member.owner, .name = member.member})),
        nullptr);
  }
  if (model_.instance_members.contains(&expression) ||
      model_.super_members.contains(expression.callee.get())) {
    return LowerMethodCall(expression);
  }
  if (callee_type != model_.expression_types.end() &&
      callee_type->second.kind == frontend::TypeDescriptor::Kind::Function) {
    return LowerIndirectCall(expression);
  }
  if (expression.callee->kind == frontend::Expression::Kind::Name &&
      expression.callee->text == frontend::kSleepFunctionName) {
    const auto delay = LowerExpression(*expression.arguments.front().value);
    const auto result = AllocateRegister(expression.location);
    Emit({
        .opcode = Opcode::SleepFuture,
        .dst = result,
        .lhs = delay.reg,
        .location = expression.location,
    });
    return {.reg = result, .type = model_.expression_types.at(&expression)};
  }
  if (expression.callee->kind == frontend::Expression::Kind::Name &&
      expression.callee->text == frontend::kSuperName) {
    const auto& owner = model_.classes.at(current_owner_->name);
    const auto& parent = owner.base_class;
    if (!parent) {
      std::unreachable();
    }
    const auto& base = model_.classes.at(*parent);
    const auto* receiver = FindLocal(frontend::kReceiverName);
    return LowerConstructorCall(expression.arguments, model_.argument_order.at(&expression),
                                expression.location, base, receiver->reg);
  }
  if (IsFutureFactoryCall(expression, model_)) {
    return LowerFutureCall(expression);
  }
  if (expression.callee->kind == frontend::Expression::Kind::Name) {
    return LowerNamedCall(expression);
  }
  // 其余合法调用已由 checker 解析为实例方法；这里不再以 InvalidType 探测多个入口。
  return LowerMethodCall(expression);
}

Lowerer::LoweredValue Lowerer::LowerNamedCall(const frontend::Expression& expression) {
  const auto& callee = *expression.callee;
  if (callee.text == "print") {
    const auto value = LowerExpression(*expression.arguments.front().value);
    Emit({.opcode = Opcode::Print, .lhs = value.reg, .location = expression.location});
    const auto result = AllocateRegister(expression.location);
    Emit({.opcode = Opcode::LoadNull, .dst = result, .location = expression.location});
    return {
        .reg = result,
        .type = {.kind = frontend::TypeDescriptor::Kind::Void, .name = frontend::kVoidTypeName},
    };
  }
  const auto application = model_.generic_applications.find(&callee);
  const auto& name =
      application == model_.generic_applications.end() ? callee.text : application->second;
  const auto class_info = model_.classes.find(name);
  if (class_info != model_.classes.end()) {
    return LowerConstruction(expression, class_info->second.type);
  }
  const auto alias = model_.types.find(name);
  if (alias != model_.types.end() && alias->second.kind == frontend::TypeDescriptor::Kind::Class) {
    return LowerConstruction(expression, alias->second);
  }
  return LowerInvocation(expression, model_.functions.at(name), function_ids_.at(name), nullptr);
}

Lowerer::MethodCallTarget Lowerer::ResolveMethodCall(const frontend::Expression& member,
                                                     const std::string& key) const {
  const auto selector = method_selectors_.find(key);
  if (selector != method_selectors_.end() && !model_.super_members.contains(&member)) {
    const auto& receiver = *model_.FindValueType(*member.object);
    if (receiver.value_layout == nullptr) {
      return {.opcode = Opcode::CallVirtual, .index = selector->second};
    }
  }
  return {.opcode = Opcode::Call, .index = function_ids_.at(key)};
}

Lowerer::LoweredValue Lowerer::LowerMemberReceiver(const frontend::Expression& member) {
  auto receiver = model_.super_members.contains(&member)
                      ? ReadLocal(*FindLocal(frontend::kReceiverName), member.location)
                      : LowerExpression(*member.object);
  if (const auto found = model_.private_members.find(&member);
      found != model_.private_members.end()) {
    auto type = model_.classes.at(found->second).type;
    if (receiver.type.kind == frontend::TypeDescriptor::Kind::Dynamic) {
      receiver = LowerConversion(receiver, type, member.location);
    } else {
      receiver.type = receiver.type.nullable ? frontend::MakeNullableType(type) : type;
    }
  }
  return receiver;
}

const frontend::ClassDescriptor& Lowerer::MemberClass(
    const frontend::Expression& member,
    const frontend::TypeDescriptor& receiver) const {
  const auto& owner = model_.classes.at(frontend::NonNullableTypeName(receiver));
  if (!model_.super_members.contains(&member)) {
    return owner;
  }
  const auto& parent = owner.base_class;
  if (!parent) {
    std::unreachable();
  }
  return model_.classes.at(*parent);
}

Lowerer::LoweredValue Lowerer::LowerMutableMemberReceiver(const frontend::Expression& member,
                                                          std::optional<StructReceiver>& place) {
  if (!model_.super_members.contains(&member) &&
      model_.mutable_struct_places.contains(member.object.get())) {
    const auto target = LowerMutationTarget(*member.object);
    const auto& value = target.value;
    if (!target.IsTypedLocal() || target.receiver.type.value_layout == value.type.value_layout) {
      place = DescribeStructReceiver(target);
    }
    return value;
  }
  return LowerMemberReceiver(member);
}

Lowerer::LoweredValue Lowerer::LowerMethodCall(const frontend::Expression& expression) {
  const auto& callee = *expression.callee;
  const auto super = model_.super_members.find(&callee);
  const auto& target =
      super == model_.super_members.end() ? model_.instance_members.at(&expression) : super->second;
  std::optional<StructReceiver> place;
  const auto receiver = LowerMutableMemberReceiver(callee, place);
  const auto& method = model_.classes.at(target.owner).methods.at(target.member);
  const auto kind = MethodDeclarationKind(method);
  const auto method_key = MethodKey(target.owner, kind, target.member);
  const auto selected = ResolveMethodCall(callee, method_key);
  return LowerInvocation(expression, method, selected.index, &receiver, selected.opcode,
                         place ? &*place : nullptr);
}

Lowerer::LoweredValue Lowerer::LowerFutureCall(const frontend::Expression& expression) {
  const auto& result_type = model_.expression_types.at(&expression);
  const auto& method = expression.callee->text;
  auto payload = LowerExpression(*expression.arguments.front().value);
  if (method == "value") {
    payload.reg = LowerFuturePayload(payload, result_type, expression.location);
  }
  const auto result = AllocateRegister(expression.location);
  if (method == "sync") {
    const auto base = next_register_;
    const auto callable = AllocateRegister(expression.location);
    Emit({
        .opcode = Opcode::Move,
        .dst = callable,
        .lhs = payload.reg,
        .location = expression.location,
    });
    Emit({
        .opcode = Opcode::Call,
        .dst = result,
        .lhs = base,
        .immediate = 1,
        .index = AddSyncFutureFunction(result_type, payload.type),
        .location = expression.location,
    });
  } else {
    Emit({
        .opcode = Opcode::NewFuture,
        .dst = result,
        .lhs = payload.reg,
        .rhs = method == "error" ? 1U : 0U,
        .location = expression.location,
    });
  }
  return {.reg = result, .type = result_type};
}

std::uint32_t Lowerer::AddSyncFutureFunction(const frontend::TypeDescriptor& return_type,
                                             const frontend::TypeDescriptor& callback_type) {
  Function function;
  function.name = "$future.sync." + std::to_string(program_.functions.size());
  const auto index = AddFunctionId(function.name);
  function.return_type = return_type;
  function.parameter_count = 1;
  function.is_async = true;
  function.signature.emplace();
  function.signature->parameters.push_back(
      {.name = "callback", .type = RegisterRuntimeType(callback_type)});
  function.signature->result = RegisterRuntimeType(return_type);
  function.value_types = {callback_type};
  auto* previous_function = current_function_;
  const auto previous_register = next_register_;
  const auto previous_handler = current_handler_;
  BeginGeneratedBody(function);
  const auto& payload = model_.generic_arguments.at(return_type.name).front();
  const auto result = AllocateRegister({});
  RecordValueType(result, payload);
  Emit({
      .opcode = Opcode::CallIndirect,
      .dst = result,
      .lhs = next_register_,
      .rhs = 0,
      .location = {},
  });
  LoweredValue value{.reg = result, .type = payload};
  if (payload.kind == frontend::TypeDescriptor::Kind::Enum) {
    value = LowerConversion(
        value,
        {.kind = frontend::TypeDescriptor::Kind::Dynamic, .name = frontend::kDynamicTypeName}, {});
    RecordValueType(value.reg, value.type, ValueTypeRecording::Declare);
  }
  Emit({.opcode = Opcode::Return, .dst = value.reg, .location = {}});
  function.register_count = next_register_;
  current_function_ = previous_function;
  current_handler_ = previous_handler;
  next_register_ = previous_register;
  StoreFunction(std::move(function));
  return index;
}

Lowerer::LoweredValue Lowerer::LowerInvocation(const frontend::Expression& expression,
                                               const frontend::FunctionDescriptor& function,
                                               std::uint32_t function_id,
                                               const LoweredValue* receiver,
                                               Opcode opcode,
                                               const StructReceiver* place) {
  if (opcode == Opcode::Call && receiver != nullptr && function.intrinsic == Builtin::Reflection) {
    if (const auto snapshot = LowerReflectedInvocation(expression, function, *receiver)) {
      return *snapshot;
    }
  }
  const std::size_t receiver_count = receiver == nullptr ? 0 : 1;
  const auto parameters = function.parameters.size();
  const auto has_defaults = function.HasDefaults();
  const std::size_t count = receiver_count + parameters + (has_defaults ? parameters : 0);
  const auto base = AllocateRegisterWindow(count, expression.location);
  if (receiver != nullptr) {
    Emit({
        .opcode = Opcode::Move,
        .dst = base,
        .lhs = receiver->reg,
        .location = expression.location,
    });
  }
  const auto first_argument = static_cast<RegisterId>(base + receiver_count);
  InitializeOptionalArguments(function, first_argument, expression.location);
  LowerArguments(expression, first_argument);
  if (has_defaults) {
    InitializeArgumentPresence(function, model_.argument_order.at(&expression),
                               static_cast<RegisterId>(first_argument + parameters),
                               expression.location);
  }
  if (opcode == Opcode::Call && (function.intrinsic == Builtin::Reflection ||
                                 function.intrinsic == Builtin::ReflectionTypeInfo)) {
    const auto result = EmitReflectionCall(function, base, expression.location, count);
    return {.reg = result, .type = function.return_type};
  }
  std::optional<DeclarationId> binding_receiver;
  if (receiver != nullptr && opcode == Opcode::Call) {
    binding_receiver = ReceiverDeclaration(receiver->type);
    const auto* member =
        expression.kind == frontend::Expression::Kind::Call ? expression.callee.get() : &expression;
    const auto super = model_.super_members.find(member);
    if (super != model_.super_members.end()) {
      const auto& self = FindLocal(frontend::kReceiverName)->type;
      const auto& parent = model_.classes.at(self.name).base_class;
      if (!parent) {
        std::unreachable();
      }
      binding_receiver = declarations_->classes.at(*parent).declaration;
    }
  }
  const RegisterId result = AllocateRegister(expression.location);
  RecordValueType(result, function.return_type);
  Emit({
      .opcode = opcode,
      .dst = result,
      .lhs = base,
      .immediate = static_cast<std::int64_t>(count),
      .index = function_id,
      .location = expression.location,
      .binding_receiver = binding_receiver,
      .no_normal_return = function.return_type.kind == frontend::TypeDescriptor::Kind::Never,
      .struct_receiver =
          place == nullptr ? nullptr : std::make_shared<const StructReceiver>(*place),
  });
  return {.reg = result, .type = function.return_type};
}

void Lowerer::InitializeOptionalArguments(const frontend::FunctionDescriptor& function,
                                          RegisterId base,
                                          frontend::SourceLocation location) {
  if (function.optional_parameters.empty()) {
    return;
  }
  for (std::size_t index = 0; index < function.parameters.size(); ++index) {
    if (function.optional_parameters.contains(function.parameters[index].name)) {
      Emit({
          .opcode = function.intrinsic == Builtin::DateFromUTC ||
                            (function.intrinsic == Builtin::ByteDataView && index == 1)
                        ? Opcode::LoadInt
                        : Opcode::LoadNull,
          .dst = static_cast<RegisterId>(base + index),
          .location = location,
      });
    }
  }
}

void Lowerer::LowerArguments(const frontend::Expression& expression, RegisterId base) {
  if (expression.arguments.empty()) {
    return;
  }
  const auto& order = model_.argument_order.at(&expression);
  for (std::size_t source_index = 0; source_index < expression.arguments.size(); ++source_index) {
    const auto& argument = expression.arguments.at(source_index);
    const auto index = order.at(source_index);
    const auto value = LowerExpression(*argument.value);
    Emit({
        .opcode = Opcode::Move,
        .dst = static_cast<RegisterId>(base + index),
        .lhs = value.reg,
        .location = argument.location,
    });
  }
}

const frontend::ClassDescriptor* Lowerer::FindClass(std::string_view name) const {
  const auto found = model_.classes.find(name);
  return found == model_.classes.end() ? nullptr : &found->second;
}

const Lowerer::Local* Lowerer::FindLocal(std::string_view name) const {
  for (const auto& scope : std::views::reverse(scopes_)) {
    const auto found = scope.find(name);
    if (found != scope.end()) {
      return &found->second;
    }
  }
  return nullptr;
}

RegisterId Lowerer::AllocateRegister(frontend::SourceLocation location) {
  if (next_register_ == std::numeric_limits<RegisterId>::max()) {
    AddDiagnostic(location, "function uses too many registers");
    return next_register_;
  }
  return next_register_++;
}

RegisterId Lowerer::AllocateRegisterWindow(std::size_t count, frontend::SourceLocation location) {
  const auto base = next_register_;
  for (std::size_t index = 0; index < count; ++index) {
    static_cast<void>(AllocateRegister(location));
  }
  return base;
}

bool Lowerer::IsInteger(const frontend::TypeDescriptor& type) {
  return type.kind == frontend::TypeDescriptor::Kind::Int ||
         type.kind == frontend::TypeDescriptor::Kind::Enum;
}

bool Lowerer::IsDynamicExpression(const frontend::Expression& expression) const {
  const auto* type = model_.FindValueType(expression);
  return type != nullptr && type->kind == frontend::TypeDescriptor::Kind::Dynamic;
}

bool Lowerer::IsDynamicMember(const frontend::Expression& expression) const {
  return expression.kind == frontend::Expression::Kind::Member &&
         IsDynamicExpression(*expression.object) && !model_.private_members.contains(&expression);
}

void Lowerer::BindJump(std::size_t jump) {
  current_function_->instructions.at(jump).index =
      static_cast<std::uint32_t>(current_function_->instructions.size());
}

std::optional<Lowerer::ReactiveField> Lowerer::ReactiveFieldFor(
    const Instruction& instruction) const {
  if (instruction.opcode != Opcode::GetField && instruction.opcode != Opcode::SetField) {
    return std::nullopt;
  }
  const auto receiver = instruction.opcode == Opcode::GetField ? instruction.lhs : instruction.dst;
  const auto& type = current_function_->value_types.at(receiver);
  if (type.name == kSignalCellName) {
    return ReactiveField{.declaration = {}, .kind = frontend::Reactivity::Signal};
  }
  const auto* owner = FindClass(frontend::NonNullableTypeName(type));
  if (owner == nullptr || owner->type.value_layout != nullptr) {
    return std::nullopt;
  }
  const auto& field = owner->fields.at(owner->field_order.at(instruction.index));
  if (field.declaration->reactivity == frontend::Reactivity::None) {
    return std::nullopt;
  }
  return ReactiveField{
      .declaration = program_.classes.at(class_ids_.at(owner->type.name))
                         .fields.at(instruction.index)
                         .declaration,
      .kind = field.declaration->reactivity,
  };
}

void Lowerer::EmitReactiveField(const Instruction& instruction,
                                ReactiveField field,
                                FieldWrite write) {
  const auto location = instruction.location;
  const auto identity = EmitTemporary({
      .opcode = Opcode::LoadInt,
      .immediate = std::bit_cast<std::int64_t>(field.declaration.value),
      .location = location,
  });
  const auto receiver = instruction.opcode == Opcode::GetField ? instruction.lhs : instruction.dst;
  const auto& receiver_type = current_function_->value_types.at(receiver);
  const auto& owner =
      program_.classes.at(class_ids_.at(frontend::NonNullableTypeName(receiver_type)));
  const auto physical_slot = PhysicalFieldOffset(owner, instruction.index);
  const auto slot =
      EmitTemporary({.opcode = Opcode::LoadInt, .immediate = physical_slot, .location = location});
  if (instruction.opcode == Opcode::GetField) {
    const std::array arguments{instruction.lhs, identity, slot};
    if (field.kind == frontend::Reactivity::Computed && write != FieldWrite::Initialization) {
      EmitComputedRead(Builtin::ReactiveReadComputedField, instruction.dst, arguments, location);
    } else {
      EmitBuiltinCall(write == FieldWrite::Initialization ? Builtin::ReactiveReadStorageField
                                                          : Builtin::ReactiveReadField,
                      instruction.dst, arguments, location);
    }
    return;
  }
  const std::array arguments{instruction.dst, identity, slot, instruction.lhs};
  const auto result = AllocateRegister(location);
  EmitBuiltinCall(write == FieldWrite::Initialization ? Builtin::ReactiveInitializeField
                                                      : Builtin::ReactiveWriteField,
                  result, arguments, location);
}

void Lowerer::EmitComputedRead(Builtin builtin,
                               RegisterId result,
                               std::span<const RegisterId> arguments,
                               frontend::SourceLocation location) {
  if (current_function_->value_types.at(result).kind != frontend::TypeDescriptor::Kind::Enum) {
    EmitBuiltinCall(builtin, result, arguments, location);
    return;
  }
  // 计算缓存与 watch 共享带名义身份的运行时值；静态枚举表达式消费其中的序号。
  const auto boxed = AllocateRegister(location);
  RecordValueType(
      boxed, {.kind = frontend::TypeDescriptor::Kind::Dynamic, .name = frontend::kDynamicTypeName});
  EmitBuiltinCall(builtin, boxed, arguments, location);
  EmitEnumOrdinal(result, boxed, location);
}

Lowerer::Emission Lowerer::LowerReactiveListAccess(Instruction& instruction) {
  if (instruction.opcode == Opcode::GetIndex || instruction.opcode == Opcode::SetIndex) {
    const bool reading = instruction.opcode == Opcode::GetIndex;
    const auto array = reading ? instruction.lhs : instruction.dst;
    if (current_function_->value_types.at(array).kind ==
        frontend::TypeDescriptor::Kind::ReactiveList) {
      const std::array arguments{
          array,
          reading ? instruction.rhs : instruction.lhs,
          instruction.rhs,
      };
      EmitBuiltinCall(reading ? Builtin::ReactiveListGet : Builtin::ReactiveListSet,
                      reading ? instruction.dst : AllocateRegister(instruction.location),
                      std::span(arguments).first(reading ? 2 : 3), instruction.location);
      return Emission::Emitted;
    }
  }
  if (instruction.opcode == Opcode::BuiltinCall &&
      BuiltinArity(static_cast<Builtin>(instruction.index)) != 0 &&
      !IsReactiveListBuiltin(static_cast<Builtin>(instruction.index)) &&
      current_function_->value_types.at(instruction.lhs).kind ==
          frontend::TypeDescriptor::Kind::ReactiveList) {
    if (const auto list_builtin = ReactiveListBuiltin(static_cast<Builtin>(instruction.index))) {
      instruction.index = static_cast<std::uint32_t>(*list_builtin);
    }
  }
  return Emission::Pending;
}

void Lowerer::Emit(Instruction instruction, FieldWrite write) {
  if (LowerReactiveListAccess(instruction) == Emission::Emitted) {
    return;
  }
  if (instruction.opcode == Opcode::GetField &&
      current_function_->value_types.at(instruction.lhs).name == kComputedCellName) {
    const auto zero = EmitTemporary({.opcode = Opcode::LoadInt, .location = instruction.location});
    const std::array arguments{instruction.lhs, zero, zero};
    EmitComputedRead(Builtin::ReactiveReadComputed, instruction.dst, arguments,
                     instruction.location);
    return;
  }
  const bool initializes_closed_field = instruction.opcode == Opcode::SetField &&
                                        write == FieldWrite::Initialization &&
                                        native_mode_ == NativeProgramMode::Closed;
  if (const auto field = ReactiveFieldFor(instruction);
      field && !initializes_closed_field &&
      (field->kind == frontend::Reactivity::Signal || instruction.opcode == Opcode::GetField)) {
    EmitReactiveField(instruction, *field, write);
    return;
  }
  if (instruction.opcode == Opcode::GetIndex || instruction.opcode == Opcode::SetIndex ||
      (instruction.opcode == Opcode::BuiltinCall &&
       (instruction.index == static_cast<std::uint32_t>(Builtin::ArrayPush) ||
        instruction.index == static_cast<std::uint32_t>(Builtin::ArrayPop)))) {
    const auto array = instruction.opcode == Opcode::SetIndex ? instruction.dst : instruction.lhs;
    const auto type = current_function_->value_types.at(array);
    instruction.array_type = RegisterArrayType(type);
  }
  RecordInstructionValueType(instruction);
  if (instruction.opcode == Opcode::NewInstance || instruction.opcode == Opcode::GetField ||
      instruction.opcode == Opcode::SetField) {
    const auto receiver =
        instruction.opcode == Opcode::GetField ? instruction.lhs : instruction.dst;
    instruction.inline_value = current_function_->value_types.at(receiver).value_layout != nullptr;
  }
  instruction.handler = current_handler_;
  current_function_->instructions.push_back(std::move(instruction));
}

std::optional<DeclarationId> Lowerer::ReceiverDeclaration(
    const frontend::TypeDescriptor& type) const {
  const auto owner = declarations_->classes.find(frontend::NonNullableTypeName(type));
  return owner == declarations_->classes.end() ? std::nullopt
                                               : std::optional(owner->second.declaration);
}

std::optional<DeclarationId> Lowerer::FieldDeclaration(const frontend::TypeDescriptor& type,
                                                       FieldId index) const {
  if (native_mode_ != NativeProgramMode::Reloadable) {
    return std::nullopt;
  }
  const auto name = frontend::NonNullableTypeName(type);
  const auto& owner = program_.classes[class_ids_.at(name)];
  if (owner.kind != Class::Kind::Instance || owner.callable) {
    return std::nullopt;
  }
  return owner.fields[index].declaration;
}

std::size_t Lowerer::BeginNullSafe(RegisterId receiver, frontend::SourceLocation location) {
  const auto jump = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfNull, .lhs = receiver, .location = location});
  return jump;
}

Lowerer::LoweredValue Lowerer::LowerNullSafeChain(const frontend::Expression& expression) {
  const auto& receiver = *expression.left;
  const auto location = expression.location;
  GuardedReceiver guarded;
  if (model_.mutable_struct_places.contains(&receiver)) {
    guarded.target = LowerMutationTarget(receiver);
    guarded.value = guarded.target.value;
  } else if (IsDynamicExpression(receiver)) {
    const auto dynamic = LowerDynamicReceiver(receiver);
    guarded.dynamic_place = dynamic.place;
    guarded.value = {.reg = dynamic.value, .type = *model_.FindValueType(receiver)};
  } else {
    guarded.value = LowerExpression(receiver);
  }
  const auto& type = model_.expression_types.at(expression.GuardedAccess().object.get());
  return LowerBranchValue(
      expression, Opcode::JumpIfNull, guarded.value.reg,
      [&] {
        // 汇合前使用非空表示。可变 struct 还保留原位置供方法写回。
        const auto value = AllocateRegister(location);
        RecordValueType(value, type);
        Emit(
            {.opcode = Opcode::Move, .dst = value, .lhs = guarded.value.reg, .location = location});
        guarded.value = {.reg = value, .type = type};
        auto* outer = std::exchange(guarded_receiver_, &guarded);
        const auto result = LowerExpression(*expression.right);
        guarded_receiver_ = outer;
        return result;
      },
      [&] {
        const auto reg = EmitTemporary({.opcode = Opcode::LoadNull, .location = location});
        return LoweredValue{
            .reg = reg,
            .type = {.kind = frontend::TypeDescriptor::Kind::Null, .name = frontend::kNullTypeName},
        };
      });
}

void Lowerer::PushScope() {
  scopes_.emplace_back();
}

void Lowerer::PopScope() {
  scopes_.pop_back();
}

void Lowerer::DeclareLocal(std::string_view name,
                           RegisterId reg,
                           const frontend::TypeDescriptor& type,
                           frontend::SourceLocation location,
                           const void* declaration) {
  const auto binding = model_.bindings.find(declaration);
  const auto binding_id = binding == model_.bindings.end() ? 0 : binding->second;
  const auto reactive_binding = binding == model_.bindings.end()
                                    ? model_.reactive_bindings.end()
                                    : model_.reactive_bindings.find(binding_id);
  const auto reactivity = reactive_binding == model_.reactive_bindings.end()
                              ? frontend::Reactivity::None
                              : reactive_binding->second;
  if (reactivity != frontend::Reactivity::Computed) {
    RecordValueType(reg, type, ValueTypeRecording::Declare);
  }
  const bool cell =
      binding != model_.bindings.end() &&
      (model_.captured_mutables.contains(binding_id) || reactivity != frontend::Reactivity::None);
  if (cell) {
    const auto boxed = AllocateRegister(location);
    Emit({
        .opcode = Opcode::NewInstance,
        .dst = boxed,
        .index = class_ids_.at(CaptureCellName(reactivity)),
        .location = location,
    });
    Emit(
        {
            .opcode = Opcode::SetField,
            .dst = boxed,
            .lhs = reg,
            .index = CaptureCellPayloadField(reactivity),
            .location = location,
        },
        FieldWrite::Initialization);
    reg = boxed;
  }
  // 同作用域的名称唯一性由 checker 保证；这里只建立寄存器与绑定的对应关系。
  scopes_.back().emplace(name,
                         Local{.reg = reg, .type = type, .cell = cell, .reactivity = reactivity});
  if (binding != model_.bindings.end()) {
    binding_registers_.insert_or_assign(binding_id, reg);
  }
}

void Lowerer::LowerVariableDeclaration(const frontend::Statement& statement) {
  const RegisterId local = AllocateRegister(statement.location);
  const auto& type = model_.local_types.at(&statement);
  const auto initializer = LowerExpression(*statement.expression);
  Emit({
      .opcode = Opcode::Move,
      .dst = local,
      .lhs = initializer.reg,
      .location = statement.location,
  });
  DeclareLocal(statement.name, local, type, statement.location, &statement);
}

Lowerer::LoweredValue Lowerer::LowerIntegerLiteral(const frontend::Expression& expression) {
  const auto value = expression.IntegerValue();
  // checker 已验证有符号范围；无效字面量不会进入 lowering。
  if (!value) {
    std::unreachable();
  }
  const RegisterId reg = AllocateRegister(expression.location);
  Emit({
      .opcode = Opcode::LoadInt,
      .dst = reg,
      .immediate = *value,
      .location = expression.location,
  });
  return {
      .reg = reg,
      .type = {.kind = frontend::TypeDescriptor::Kind::Int, .name = frontend::kIntTypeName},
  };
}

Lowerer::LoweredValue Lowerer::EmitStringConstant(std::string_view value,
                                                  frontend::SourceLocation location) {
  const auto [found, inserted] =
      string_constant_ids_.try_emplace(value, static_cast<std::uint32_t>(program_.strings.size()));
  const auto index = found->second;
  if (inserted) {
    program_.strings.emplace_back(value);
  }
  const RegisterId reg = AllocateRegister(location);
  Emit({.opcode = Opcode::LoadString, .dst = reg, .index = index, .location = location});
  return {
      .reg = reg,
      .type = {.kind = frontend::TypeDescriptor::Kind::String, .name = frontend::kStringTypeName},
  };
}

Lowerer::LoweredValue Lowerer::LowerEnumMember(const frontend::Expression& expression,
                                               const frontend::TypeDescriptor& type) {
  const auto ordinal =
      model_.enum_values.at(QualifiedMemberKey({.owner = type.name, .name = expression.text}));
  const RegisterId reg = AllocateRegister(expression.location);
  Emit({
      .opcode = Opcode::LoadInt,
      .dst = reg,
      .immediate = ordinal,
      .location = expression.location,
  });
  return {.reg = reg, .type = type};
}

Lowerer::LoweredValue Lowerer::LowerIncrement(const frontend::Expression& expression) {
  const auto& target = *expression.operand;
  const auto destination = LowerMutationTarget(target);
  auto operand = destination.value;
  if (operand.type.kind == frontend::TypeDescriptor::Kind::Dynamic) {
    operand = LowerConversion(
        operand, {.kind = frontend::TypeDescriptor::Kind::Int, .name = frontend::kIntTypeName},
        expression.location);
  }
  const auto one = EmitTemporary({
      .opcode = Opcode::LoadInt,
      .immediate = 1,
      .location = expression.location,
  });
  const auto result = AllocateRegister(expression.location);
  Emit({
      .opcode = expression.operation == TokenKind::PlusPlus ? Opcode::AddInt : Opcode::SubInt,
      .dst = result,
      .lhs = operand.reg,
      .rhs = one,
      .location = expression.location,
  });
  RegisterId returned = expression.postfix ? AllocateRegister(expression.location) : result;
  if (expression.postfix) {
    Emit({
        .opcode = Opcode::Move,
        .dst = returned,
        .lhs = operand.reg,
        .location = expression.location,
    });
  }
  StoreMutationTarget(destination, {.reg = result, .type = operand.type}, expression.location);
  return {.reg = returned, .type = operand.type};
}

StructReceiver Lowerer::DescribeStructReceiver(const MutationTarget& target) {
  if (target.parent != nullptr) {
    auto place = DescribeStructReceiver(*target.parent);
    place.fields.push_back(target.slot);
    return place;
  }
  // 可空局部的位置保留原槽表示；dynamic 槽中的 struct 使用收窄后的装箱载荷类型。
  const auto& storage_type = target.IsTypedLocal() ? target.receiver.type : target.value.type;
  StructReceiver place{
      .receiver = target.receiver.reg,
      .index = target.index,
      .slot = target.slot,
      .declaration = std::nullopt,
      .type = storage_type,
      .fields = {},
  };
  switch (target.kind) {
    case MutationTarget::Kind::Local:
      place.kind = StructReceiver::Kind::Local;
      break;
    case MutationTarget::Kind::Global:
      place.kind = StructReceiver::Kind::Global;
      break;
    case MutationTarget::Kind::Field: {
      place.kind = StructReceiver::Kind::Field;
      place.declaration = FieldDeclaration(target.receiver.type, target.slot);
      const auto reactive = ReactiveFieldFor({
          .opcode = Opcode::GetField,
          .lhs = target.receiver.reg,
          .index = target.slot,
          .location = {},
      });
      if (reactive) {
        place.reactivity = reactive->kind;
        place.declaration = reactive->declaration;
      }
      break;
    }
    case MutationTarget::Kind::Index:
      place.kind = StructReceiver::Kind::Index;
      break;
    case MutationTarget::Kind::DynamicPlace:
    case MutationTarget::Kind::Setter:
      std::unreachable();
  }
  return place;
}

Lowerer::MutationTarget Lowerer::LowerGlobalMutationTarget(const frontend::GlobalDescriptor& global,
                                                           frontend::SourceLocation location,
                                                           MutationAccess access) {
  const auto& declaration = *global.declaration;
  const auto slot = global_ids_.at(declaration.name);
  MutationTarget target;
  target.kind = MutationTarget::Kind::Global;
  target.slot = slot;
  target.value.type = global.type;
  if (declaration.reactivity != frontend::Reactivity::None) {
    const auto cell =
        EmitTemporary({.opcode = Opcode::GetGlobal, .index = slot, .location = location});
    const auto type = CaptureCellType(declaration.reactivity);
    RecordValueType(cell, type);
    target.kind = MutationTarget::Kind::Field;
    target.receiver = {.reg = cell, .type = type};
    target.slot = 0;
  }
  if (access == MutationAccess::Read) {
    target.value = ReadMutationTarget(target, location);
  }
  return target;
}

Lowerer::MutationTarget Lowerer::LowerMutationTarget(const frontend::Expression& target) {
  if (target.kind == frontend::Expression::Kind::GuardedReceiver) {
    return std::move(guarded_receiver_->target);
  }
  MutationTarget destination;
  if (target.kind == frontend::Expression::Kind::Name) {
    if (const auto* local = FindLocal(target.text)) {
      destination.kind = local->cell ? MutationTarget::Kind::Field : MutationTarget::Kind::Local;
      destination.receiver = {
          .reg = local->reg,
          .type = local->cell ? CaptureCellType(local->reactivity) : local->type,
      };
      destination.value = ReadLocal(*local, target.location);
    } else {
      destination = LowerGlobalMutationTarget(model_.globals.at(target.text), target.location,
                                              MutationAccess::Read);
    }
    destination.value =
        LowerRefinement(destination.value, *model_.FindValueType(target), target.location);
    return destination;
  }
  const auto static_member = model_.static_members.find(&target);
  if (static_member != model_.static_members.end()) {
    const auto& member = static_member->second;
    destination.kind = MutationTarget::Kind::Global;
    destination.slot =
        global_ids_.at(QualifiedMemberKey({.owner = member.owner, .name = member.member}));
    destination.value = LowerMember(target);
    RecordValueType(destination.value.reg, destination.value.type);
    return destination;
  }
  if (target.kind == frontend::Expression::Kind::Member) {
    return LowerMemberMutationTarget(target, MutationAccess::Read);
  }
  if (target.kind == frontend::Expression::Kind::Index) {
    auto receiver = SnapshotBefore(LowerExpression(*target.object), *target.index);
    receiver.reg =
        EmitTemporary({.opcode = Opcode::Move, .lhs = receiver.reg, .location = target.location});
    auto position = LowerExpression(*target.index);
    position.reg =
        EmitTemporary({.opcode = Opcode::Move, .lhs = position.reg, .location = target.location});
    destination.kind = MutationTarget::Kind::Index;
    destination.receiver = receiver;
    destination.index = position.reg;
    const auto value = AllocateRegister(target.location);
    EmitIndexRead(value, receiver, position.reg, target.location);
    destination.value = {.reg = value, .type = model_.expression_types.at(&target)};
    RecordValueType(value, destination.value.type);
    return destination;
  }
  std::unreachable();
}

Lowerer::MutationTarget Lowerer::LowerMemberMutationTarget(const frontend::Expression& target,
                                                           MutationAccess access) {
  MutationTarget destination;
  if (IsDynamicMember(target)) {
    destination.kind = MutationTarget::Kind::DynamicPlace;
    destination.receiver.reg = LowerDynamicPlace(target);
    destination.value.type = model_.expression_types.at(&target);
    if (access == MutationAccess::Read) {
      destination.value.reg = AllocateRegister(target.location);
      const std::array arguments{destination.receiver.reg};
      EmitBuiltinCall(Builtin::DynamicPlaceRead, destination.value.reg, arguments, target.location);
    }
    return destination;
  }
  LoweredValue receiver;
  const auto* receiver_type =
      model_.super_members.contains(&target) ? nullptr : model_.FindValueType(*target.object);
  if (receiver_type != nullptr && receiver_type->value_layout != nullptr) {
    destination.parent = std::make_unique<MutationTarget>(LowerMutationTarget(*target.object));
    receiver = destination.parent->value;
  } else {
    receiver = LowerMemberReceiver(target);
    receiver.reg =
        EmitTemporary({.opcode = Opcode::Move, .lhs = receiver.reg, .location = target.location});
  }
  const auto& owner = MemberClass(target, receiver.type);
  const auto field = owner.fields.find(owner.FieldKey(target.text));
  destination.receiver = receiver;
  if (field == owner.fields.end()) {
    const auto& method = owner.methods.at(target.text);
    destination.kind = MutationTarget::Kind::Setter;
    destination.method = ResolveMethodCall(
        target, MethodKey(method.setter_owner, DeclarationKind::Setter, target.text));
    if (access == MutationAccess::Read) {
      const auto place = destination.parent != nullptr
                             ? std::optional(DescribeStructReceiver(*destination.parent))
                             : std::nullopt;
      destination.value = LowerGetter(target, receiver, place ? &*place : nullptr);
    }
    return destination;
  }
  destination.kind = MutationTarget::Kind::Field;
  destination.slot = field->second.index;
  destination.value.type = model_.expression_types.at(&target);
  if (access == MutationAccess::Read) {
    destination.value.reg = AllocateRegister(target.location);
    RecordValueType(destination.value.reg, destination.value.type);
    Emit({
        .opcode = Opcode::GetField,
        .dst = destination.value.reg,
        .lhs = receiver.reg,
        .index = destination.slot,
        .location = target.location,
        .field_declaration = FieldDeclaration(receiver.type, destination.slot),
    });
  }
  return destination;
}

void Lowerer::EmitSetterCall(MethodCallTarget target,
                             const LoweredValue& receiver,
                             RegisterId value,
                             frontend::SourceLocation location,
                             const StructReceiver* place) {
  const std::array arguments{receiver.reg, value};
  const auto base = AllocateRegisterWindow(arguments.size(), location);
  for (std::size_t index = 0; index < arguments.size(); ++index) {
    Emit({
        .opcode = Opcode::Move,
        .dst = static_cast<RegisterId>(base + index),
        .lhs = arguments[index],
        .location = location,
    });
  }
  const auto ignored = AllocateRegister(location);
  RecordValueType(ignored,
                  {.kind = frontend::TypeDescriptor::Kind::Void, .name = frontend::kVoidTypeName});
  Emit({
      .opcode = target.opcode,
      .dst = ignored,
      .lhs = base,
      .immediate = static_cast<std::int64_t>(arguments.size()),
      .index = target.index,
      .location = location,
      .binding_receiver =
          target.opcode == Opcode::Call ? ReceiverDeclaration(receiver.type) : std::nullopt,
      .struct_receiver =
          place == nullptr ? nullptr : std::make_shared<const StructReceiver>(*place),
  });
}

void Lowerer::StoreMutationTarget(const MutationTarget& destination,
                                  const LoweredValue& stored,
                                  frontend::SourceLocation location) {
  const auto value = stored.reg;
  if (destination.parent != nullptr) {
    if (destination.kind == MutationTarget::Kind::Setter) {
      const auto place = DescribeStructReceiver(*destination.parent);
      EmitSetterCall(destination.method, destination.receiver, value, location, &place);
      return;
    }
    // 右侧可能重入并改写相邻字段；提交时重新读取原位置，只替换当前字段。
    auto current = ReadMutationTarget(*destination.parent, location);
    current.reg = EmitTemporary({.opcode = Opcode::Move, .lhs = current.reg, .location = location});
    RecordValueType(current.reg, current.type);
    Emit({
        .opcode = Opcode::SetField,
        .dst = current.reg,
        .lhs = value,
        .index = destination.slot,
        .location = location,
        .field_declaration = FieldDeclaration(current.type, destination.slot),
    });
    StoreMutationTarget(*destination.parent, current, location);
    return;
  }
  const auto& receiver = destination.receiver;
  switch (destination.kind) {
    case MutationTarget::Kind::Global:
      Emit({
          .opcode = Opcode::SetGlobal,
          .lhs = value,
          .index = destination.slot,
          .location = location,
      });
      return;
    case MutationTarget::Kind::Setter:
      EmitSetterCall(destination.method, receiver, value, location);
      return;
    case MutationTarget::Kind::Local: {
      // Move 已按目标寄存器表示编码普通标量；写回 dynamic 槽无需另造装箱临时寄存器。
      // Enum 和内联 struct 仍须执行各自的物化转换。
      const auto direct = receiver.type.kind == frontend::TypeDescriptor::Kind::Dynamic &&
                          stored.type.kind != frontend::TypeDescriptor::Kind::Enum &&
                          stored.type.value_layout == nullptr;
      const auto converted = direct ? stored : LowerRefinement(stored, receiver.type, location);
      Emit({
          .opcode = Opcode::Move,
          .dst = receiver.reg,
          .lhs = converted.reg,
          .location = location,
      });
      return;
    }
    case MutationTarget::Kind::Field:
      Emit({
          .opcode = Opcode::SetField,
          .dst = receiver.reg,
          .lhs = value,
          .index = destination.slot,
          .location = location,
          .field_declaration = FieldDeclaration(receiver.type, destination.slot),
      });
      return;
    case MutationTarget::Kind::DynamicPlace: {
      const std::array arguments{receiver.reg, value};
      EmitBuiltinCall(Builtin::DynamicPlaceWrite, AllocateRegister(location), arguments, location);
      return;
    }
    case MutationTarget::Kind::Index:
      EmitIndexWrite(receiver, destination.index, value, location);
      return;
  }
}

Lowerer::LoweredValue Lowerer::ReadMutationTarget(const MutationTarget& target,
                                                  frontend::SourceLocation location) {
  auto receiver = target.receiver;
  if (target.parent != nullptr) {
    receiver = ReadMutationTarget(*target.parent, location);
  }
  if (target.kind == MutationTarget::Kind::Local) {
    return LowerRefinement(receiver, target.value.type, location);
  }
  const auto value = AllocateRegister(location);
  RecordValueType(value, target.value.type);
  switch (target.kind) {
    case MutationTarget::Kind::Local:
      std::unreachable();
    case MutationTarget::Kind::Global:
      Emit({.opcode = Opcode::GetGlobal, .dst = value, .index = target.slot, .location = location});
      break;
    case MutationTarget::Kind::Field:
      Emit({
          .opcode = Opcode::GetField,
          .dst = value,
          .lhs = receiver.reg,
          .index = target.slot,
          .location = location,
          .field_declaration = FieldDeclaration(receiver.type, target.slot),
      });
      break;
    case MutationTarget::Kind::Index:
      EmitIndexRead(value, receiver, target.index, location);
      break;
    case MutationTarget::Kind::DynamicPlace: {
      const std::array arguments{receiver.reg};
      EmitBuiltinCall(Builtin::DynamicPlaceRead, value, arguments, location);
      break;
    }
    case MutationTarget::Kind::Setter:
      std::unreachable();
  }
  return {.reg = value, .type = target.value.type};
}

Lowerer::LoweredValue Lowerer::LowerUnary(const frontend::Expression& expression) {
  if (expression.operation == TokenKind::PlusPlus ||
      expression.operation == TokenKind::MinusMinus) {
    return LowerIncrement(expression);
  }
  const LoweredValue operand = LowerExpression(*expression.operand);
  const RegisterId result = AllocateRegister(expression.location);
  if (expression.operation == TokenKind::Minus &&
      operand.type.kind == frontend::TypeDescriptor::Kind::Dynamic) {
    const std::array values{operand.reg};
    EmitBuiltinCall(Builtin::DynamicNegate, result, values, expression.location);
    return {.reg = result, .type = operand.type};
  }
  if (expression.operation == TokenKind::Minus &&
      operand.type.kind == frontend::TypeDescriptor::Kind::Double) {
    Emit({
        .opcode = Opcode::NegDouble,
        .dst = result,
        .lhs = operand.reg,
        .location = expression.location,
    });
    return {.reg = result, .type = operand.type};
  }
  if (expression.operation == TokenKind::Minus && IsInteger(operand.type)) {
    Emit({
        .opcode = Opcode::NegInt,
        .dst = result,
        .lhs = operand.reg,
        .location = expression.location,
    });
    return {.reg = result, .type = operand.type};
  }
  if (expression.operation == TokenKind::Bang &&
      operand.type.kind == frontend::TypeDescriptor::Kind::Bool) {
    Emit({
        .opcode = Opcode::NotBool,
        .dst = result,
        .lhs = operand.reg,
        .location = expression.location,
    });
    return {.reg = result, .type = operand.type};
  }
  if (expression.operation == TokenKind::Tilde && IsInteger(operand.type)) {
    Emit({
        .opcode = Opcode::BitNotInt,
        .dst = result,
        .lhs = operand.reg,
        .location = expression.location,
    });
    return {.reg = result, .type = operand.type};
  }
  std::unreachable();
}

bool Lowerer::HasAssignments(const frontend::Expression& expression) {
  if (const auto found = assignment_effects_.find(&expression);
      found != assignment_effects_.end()) {
    return found->second;
  }
  const auto result = [this, &expression] {
    if (expression.kind == frontend::Expression::Kind::Call ||
        model_.reactive_loads.contains(&expression)) {
      return true;
    }
    if (expression.kind == frontend::Expression::Kind::CompoundAssignment ||
        (expression.kind == frontend::Expression::Kind::Binary &&
         expression.operation == TokenKind::Equal)) {
      return true;
    }
    if (expression.kind == frontend::Expression::Kind::Unary &&
        (expression.operation == TokenKind::PlusPlus ||
         expression.operation == TokenKind::MinusMinus)) {
      return true;
    }
    for (const auto* child : ExpressionOperands(expression)) {
      if (child != nullptr && HasAssignments(*child)) {
        return true;
      }
    }
    return std::ranges::any_of(
               expression.elements,
               [this](const auto& child) -> bool { return HasAssignments(*child); }) ||
           std::ranges::any_of(expression.entries,
                               [this](const auto& entry) -> bool {
                                 return HasAssignments(*entry.key) || HasAssignments(*entry.value);
                               }) ||
           std::ranges::any_of(
               expression.arms,
               [this](const auto& arm) -> bool { return HasAssignments(*arm.value); }) ||
           std::ranges::any_of(expression.arguments, [this](const auto& argument) -> bool {
             return HasAssignments(*argument.value);
           });
  }();
  assignment_effects_.emplace(&expression, result);
  return result;
}

Lowerer::LoweredValue Lowerer::SnapshotBefore(LoweredValue value,
                                              const frontend::Expression& later) {
  if (HasAssignments(later)) {
    const auto snapshot = AllocateRegister(later.location);
    Emit({.opcode = Opcode::Move, .dst = snapshot, .lhs = value.reg, .location = later.location});
    value.reg = snapshot;
  }
  return value;
}

Lowerer::LoweredValue Lowerer::LowerBinary(const frontend::Expression& expression) {
  if (expression.operation == TokenKind::Equal) {
    return LowerAssignment(expression);
  }
  if (expression.operation == TokenKind::QuestionQuestion) {
    auto left = LowerExpression(*expression.left);
    return LowerBranchValue(
        expression, Opcode::JumpIfNull, left.reg, [&] { return std::move(left); },
        [&] { return LowerExpression(*expression.right); });
  }
  if (expression.operation == TokenKind::AndAnd || expression.operation == TokenKind::OrOr) {
    return LowerLogical(expression);
  }
  if (expression.operation == TokenKind::Plus &&
      model_.expression_types.at(&expression).kind == frontend::TypeDescriptor::Kind::Int &&
      expression.left != nullptr && expression.left->kind == frontend::Expression::Kind::Binary &&
      expression.left->operation == TokenKind::Plus) {
    return LowerIntegerAdditionChain(expression);
  }
  return LowerBinaryValue(expression);
}

Lowerer::LoweredValue Lowerer::LowerIntegerAdditionChain(const frontend::Expression& expression) {
  std::vector<const frontend::Expression*> rights;
  const frontend::Expression* leftmost = &expression;
  while (leftmost->left != nullptr && leftmost->left->kind == frontend::Expression::Kind::Binary &&
         leftmost->left->operation == TokenKind::Plus) {
    rights.push_back(leftmost->right.get());
    leftmost = leftmost->left.get();
  }
  rights.push_back(leftmost->right.get());
  auto value = LowerExpression(*leftmost->left);
  for (const auto* right_expression : std::views::reverse(rights)) {
    const auto right = LowerExpression(*right_expression);
    const auto result = AllocateRegister(expression.location);
    Emit({
        .opcode = Opcode::AddInt,
        .dst = result,
        .lhs = value.reg,
        .rhs = right.reg,
        .location = expression.location,
    });
    value = {.reg = result, .type = value.type};
  }
  return value;
}

Lowerer::LoweredValue Lowerer::LowerCompoundAssignment(const frontend::Expression& expression) {
  const auto operation = expression.operation;
  const auto& left = *expression.left;
  if (model_.expression_types.at(&left).kind == frontend::TypeDescriptor::Kind::Dynamic) {
    const auto opcode = SelectIntegerOpcode(operation);
    return LowerDynamicCompoundAssignment(expression, opcode);
  }
  auto target = LowerMutationTarget(left);
  target.value = SnapshotBefore(target.value, *expression.right);
  const auto right = LowerExpression(*expression.right);
  const auto opcode = SelectBinaryOpcode(operation, target.value.type);
  const auto result = EmitTemporary({
      .opcode = opcode,
      .lhs = target.value.reg,
      .rhs = right.reg,
      .location = expression.location,
  });
  const LoweredValue value{.reg = result, .type = target.value.type};
  StoreMutationTarget(target, value, expression.location);
  return value;
}

Lowerer::LoweredValue Lowerer::LowerBinaryValue(const frontend::Expression& expression) {
  const auto& result_type = model_.expression_types.at(&expression);
  const auto left = SnapshotBefore(LowerExpression(*expression.left), *expression.right);
  const LoweredValue right = LowerExpression(*expression.right);
  using Kind = frontend::TypeDescriptor::Kind;
  if (left.type.kind == Kind::Dynamic || right.type.kind == Kind::Dynamic) {
    const auto operation = SelectIntegerOpcode(expression.operation);
    const auto selector = EmitTemporary({
        .opcode = Opcode::LoadInt,
        .immediate = static_cast<std::int64_t>(operation),
        .location = expression.location,
    });
    const auto result = AllocateRegister(expression.location);
    const std::array values{selector, left.reg, right.reg};
    EmitBuiltinCall(Builtin::DynamicBinary, result, values, expression.location);
    return {.reg = result, .type = result_type};
  }
  if (expression.operation == TokenKind::Plus && result_type.kind == Kind::String) {
    const auto result = AllocateRegister(expression.location);
    Emit({
        .opcode = Opcode::StringConcat,
        .dst = result,
        .lhs = left.reg,
        .rhs = right.reg,
        .location = expression.location,
    });
    return {.reg = result, .type = {.kind = Kind::String, .name = frontend::kStringTypeName}};
  }
  const auto operation = expression.operation;
  const auto& comparison_type =
      right.type.nullable || right.type.kind == Kind::Null ? right.type : left.type;
  const auto opcode = operation == TokenKind::EqualEqual || operation == TokenKind::BangEqual
                          ? SelectEqualityOpcode(operation, comparison_type)
                          : SelectBinaryOpcode(operation, left.type);
  const auto result = EmitTemporary({
      .opcode = opcode,
      .lhs = left.reg,
      .rhs = right.reg,
      .location = expression.location,
  });
  return {.reg = result, .type = result_type};
}

Lowerer::LoweredValue Lowerer::LowerConditional(const frontend::Expression& expression) {
  const auto condition = LowerExpression(*expression.operand);
  const auto truth = model_.LoweringCondition(*expression.operand);
  return LowerBranchValue(
      expression, Opcode::JumpIfFalse, condition.reg,
      [&] { return LowerExpression(*expression.left); },
      [&] { return LowerExpression(*expression.right); }, truth);
}

Lowerer::LoweredValue Lowerer::LowerLogical(const frontend::Expression& expression) {
  const LoweredValue left = LowerExpression(*expression.left);
  const auto right = [&] { return LowerExpression(*expression.right); };
  const auto constant = [&] -> LoweredValue {
    const auto reg =
        EmitBooleanConstant(expression.operation == TokenKind::OrOr, expression.location);
    return {
        .reg = reg,
        .type = {.kind = frontend::TypeDescriptor::Kind::Bool, .name = frontend::kBoolTypeName},
    };
  };
  const auto truth = model_.LoweringCondition(*expression.left);
  if (expression.operation == TokenKind::AndAnd) {
    return LowerBranchValue(expression, Opcode::JumpIfFalse, left.reg, right, constant, truth);
  }
  return LowerBranchValue(expression, Opcode::JumpIfFalse, left.reg, constant, right, truth);
}

}  // namespace vela::ir
