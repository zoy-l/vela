#include "compiler/frontend/diagnostic.h"
#include "compiler/frontend/syntax/names.h"
#include "compiler/ir/declaration_bindings.h"
#include "compiler/ir/lowerer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "base/callable.h"
#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"
#include "compiler/ir/ir.h"
#include "compiler/ir/layout_description.h"

namespace vela::ir {

std::string Lowerer::ClosureName(std::uint32_t target) {
  return "$lambda" + std::to_string(target);
}

void Lowerer::LowerClosure(std::size_t index) {
  const auto& closure = model_.closures.at(index);
  if (const auto* function = std::get_if<const frontend::Function*>(&closure.body)) {
    LowerFunction(**function, closure.signature, nullptr, index);
  } else {
    frontend::Function source;
    source.location = std::get<const frontend::Expression*>(closure.body)->location;
    LowerFunction(source, closure.signature, nullptr, index);
  }
}

RegisterId Lowerer::LowerDefaultValue(const frontend::Expression& initializer,
                                      LoweredValue input,
                                      RegisterId supplied,
                                      const frontend::TypeDescriptor& type,
                                      frontend::SourceLocation location) {
  const auto result = AllocateRegister(location);
  RecordValueType(result, type);
  const auto missing = current_function_->instructions.size();
  Emit({.opcode = Opcode::JumpIfFalse, .lhs = supplied, .location = location});
  const auto value = LowerConversion(std::move(input), type, location);
  Emit({.opcode = Opcode::Move, .dst = result, .lhs = value.reg, .location = location});
  const auto done = current_function_->instructions.size();
  Emit({.opcode = Opcode::Jump, .location = location});
  BindJump(missing);
  const auto initial = LowerExpression(initializer);
  Emit({.opcode = Opcode::Move, .dst = result, .lhs = initial.reg, .location = location});
  BindJump(done);
  return result;
}

void Lowerer::InitializeArgumentPresence(const frontend::FunctionDescriptor& signature,
                                         std::span<const std::uint32_t> supplied,
                                         RegisterId base,
                                         frontend::SourceLocation location) {
  std::vector<bool> present(signature.parameters.size());
  for (const auto index : supplied) {
    present[index] = true;
  }
  for (std::size_t index = 0; index < present.size(); ++index) {
    Emit({
        .opcode = Opcode::LoadBool,
        .dst = base + static_cast<RegisterId>(index),
        .immediate = present[index] ? 1 : 0,
        .location = location,
    });
  }
}

Lowerer::LoweredValue Lowerer::ReadLocal(const Local& local, frontend::SourceLocation location) {
  if (!local.cell) {
    return {.reg = local.reg, .type = local.type};
  }
  const auto value = AllocateRegister(location);
  RecordValueType(value, local.type);
  Emit({.opcode = Opcode::GetField, .dst = value, .lhs = local.reg, .location = location});
  return {.reg = value, .type = local.type};
}

frontend::Capture Lowerer::MakeReceiverCapture(const frontend::TypeDescriptor& type) {
  return {
      .name = std::string(frontend::kReceiverName),
      .type = type,
      .binding = 0,
      .kind = frontend::BindingKind::Constant,
  };
}

ClassId Lowerer::CallableClass(std::uint32_t function_id,
                               CallableMode mode,
                               std::span<const frontend::Capture> captures,
                               const frontend::FunctionDescriptor* callable_signature,
                               Class::Kind kind) {
  const auto target = (static_cast<std::uint64_t>(mode) << 32U) | function_id;
  const auto shape = callable_signature == nullptr
                         ? std::string_view{}
                         : frontend::MakeFunctionType(callable_signature->parameters,
                                                      callable_signature->return_type,
                                                      callable_signature->narrowed_parameter,
                                                      callable_signature->false_narrowed_parameter)
                               .name;
  const auto key = std::pair(target, shape);
  const auto existing = callable_classes_.find(key);
  if (existing != callable_classes_.end()) {
    return existing->second;
  }
  Class layout;
  layout.name = "$callable" + std::to_string(target) + "." + std::string(shape);
  layout.kind = kind;
  layout.callable = CallableTarget{.function = function_id, .mode = mode};
  if (callable_signature != nullptr) {
    layout.callable_type = DescribeCallSignature(*callable_signature);
    for (auto& parameter : layout.callable_type->parameters) {
      parameter.optional = false;
      parameter.has_default = false;
    }
  }
  for (const auto& capture : captures) {
    layout.field_types.push_back(capture.UsesCell() ? CaptureCellType(capture.reactivity)
                                                    : capture.type);
    if ((mode == CallableMode::BoundMethod || mode == CallableMode::VirtualMethod) &&
        capture.type.value_layout != nullptr) {
      layout.field_types.back() = {
          .kind = frontend::TypeDescriptor::Kind::Dynamic,
          .name = frontend::kDynamicTypeName,
      };
    }
  }
  const auto layout_id = static_cast<ClassId>(program_.classes.size());
  program_.classes.push_back(std::move(layout));
  callable_classes_.emplace(key, layout_id);
  return layout_id;
}

Lowerer::FunctionValuePlan Lowerer::ResolveFunctionValue(const frontend::Expression& expression) {
  FunctionValuePlan plan;
  if (const auto constructor = model_.constructor_values.find(&expression);
      constructor != model_.constructor_values.end()) {
    plan.target =
        function_ids_.at(model_.generated_functions.at(constructor->second).declaration->name);
    return plan;
  }
  const auto static_member = model_.static_members.find(&expression);
  if (static_member != model_.static_members.end()) {
    const auto& member = static_member->second;
    plan.target =
        function_ids_.at(QualifiedMemberKey({.owner = member.owner, .name = member.member}));
    return plan;
  }
  if (expression.kind == frontend::Expression::Kind::Member) {
    return ResolveMethodValue(expression);
  }
  const auto application = model_.generic_applications.find(&expression);
  plan.target = function_ids_.at(
      application == model_.generic_applications.end() ? expression.text : application->second);
  return plan;
}

Lowerer::FunctionValuePlan Lowerer::ResolveMethodValue(const frontend::Expression& expression) {
  FunctionValuePlan plan;
  plan.mode = CallableMode::BoundMethod;
  const auto receiver = LowerMemberReceiver(expression);
  plan.receiver = receiver;
  const auto super = model_.super_members.find(&expression);
  const auto builtin = model_.builtin_method_values.find(&expression);
  const auto interface = model_.interface_members.find(&expression);
  if (super != model_.super_members.end()) {
    const auto& member = super->second;
    plan.target =
        function_ids_.at(QualifiedMemberKey({.owner = member.owner, .name = member.member}));
    const auto& parent = MemberClass(expression, receiver.type);
    plan.binding_receiver = declarations_->classes.at(parent.type.name).declaration;
  } else if (builtin != model_.builtin_method_values.end()) {
    plan.target =
        function_ids_.at(model_.generated_functions.at(builtin->second).declaration->name);
  } else if (interface != model_.interface_members.end()) {
    const auto& member = interface->second;
    plan.target =
        method_selectors_.at(QualifiedMemberKey({.owner = member.owner, .name = member.member}));
    plan.mode = CallableMode::VirtualMethod;
  } else {
    const auto& member = model_.instance_members.at(&expression);
    const auto selected = ResolveMethodCall(
        expression, QualifiedMemberKey({.owner = member.owner, .name = member.member}));
    plan.target = selected.index;
    if (selected.opcode == Opcode::CallVirtual) {
      plan.mode = CallableMode::VirtualMethod;
    }
  }
  if (super == model_.super_members.end() && plan.mode == CallableMode::BoundMethod) {
    plan.binding_receiver = ReceiverDeclaration(receiver.type);
  }
  return plan;
}

Lowerer::LoweredValue Lowerer::LowerFunctionValue(const frontend::Expression& expression) {
  if (expression.kind == frontend::Expression::Kind::Lambda) {
    return LowerClosureValue(expression, model_.lambda_indices.at(&expression));
  }
  const auto plan = ResolveFunctionValue(expression);
  const auto& type = model_.expression_types.at(&expression);
  const auto& signature = model_.function_types.at(frontend::NonNullableTypeName(type));
  return EmitFunctionValue(expression, plan, type, signature);
}

Lowerer::LoweredValue Lowerer::LowerClosureValue(const frontend::Expression& expression,
                                                 std::size_t index) {
  const auto& closure = model_.closures.at(index);
  FunctionValuePlan plan;
  plan.target = closure_ids_.at(index);
  plan.mode = CallableMode::Closure;
  plan.captures = closure.captures;
  plan.shared_reader = closure.reader_constant.has_value();
  const auto& type = closure.type;
  const auto& signature = type.kind == frontend::TypeDescriptor::Kind::ReactiveRead
                              ? closure.signature
                              : model_.function_types.at(frontend::NonNullableTypeName(type));
  return EmitFunctionValue(expression, plan, type, signature);
}

Lowerer::LoweredValue Lowerer::EmitFunctionValue(const frontend::Expression& expression,
                                                 const FunctionValuePlan& plan,
                                                 const frontend::TypeDescriptor& type,
                                                 const frontend::FunctionDescriptor& signature) {
  const auto& receiver = plan.receiver;
  const std::array receiver_captures{
      receiver ? MakeReceiverCapture(receiver->type) : frontend::Capture{},
  };
  const auto captures = receiver ? std::span<const frontend::Capture>(receiver_captures)
                                 : plan.captures;
  const auto mode = plan.mode;
  const bool reader = type.kind == frontend::TypeDescriptor::Kind::ReactiveRead;
  const auto layout = CallableClass(plan.target, mode, captures, &signature,
                                    reader ? Class::Kind::ReactiveRead : Class::Kind::Instance);
  const auto object = AllocateRegister(expression.location);
  if (reader) {
    // LowerExpression 直接返回 reader，必须在定义处登记其类型。
    RecordValueType(object, type);
  }
  if (plan.shared_reader) {
    program_.classes.at(layout).shared_reader = true;
    Emit({
        .opcode = Opcode::LoadConstantReader,
        .dst = object,
        .index = layout,
        .location = expression.location,
    });
    return {.reg = object, .type = type};
  }
  std::optional<std::size_t> null_jump;
  if (receiver && expression.null_safe) {
    null_jump = BeginNullSafe(receiver->reg, expression.location);
  }
  Emit({
      .opcode = Opcode::NewInstance,
      .dst = object,
      .index = layout,
      .location = expression.location,
  });
  if (receiver && mode == CallableMode::BoundMethod) {
    current_function_->instructions.back().binding_receiver = plan.binding_receiver;
  }
  const auto& capture_class = program_.classes[layout];
  std::uint32_t offset = 0;
  for (std::size_t index = 0; index < captures.size(); ++index) {
    const auto& capture = captures[index];
    auto reg = receiver ? receiver->reg : 0;
    if (!receiver) {
      reg = capture.name == frontend::kReceiverName ? FindLocal(frontend::kReceiverName)->reg
                                                    : binding_registers_.at(capture.binding);
    }
    if (receiver && receiver->type.value_layout != nullptr) {
      reg = LowerConversion(*receiver,
                            {
                                .kind = frontend::TypeDescriptor::Kind::Dynamic,
                                .name = frontend::kDynamicTypeName,
                            },
                            expression.location)
                .reg;
    }
    Emit({
        .opcode = Opcode::SetField,
        .dst = object,
        .lhs = reg,
        .index = offset,
        .location = expression.location,
    });
    offset += FieldSlotCount(capture_class.field_types[index]);
  }
  FinishNullSafe(null_jump, object, expression.location);
  return {.reg = object, .type = type};
}

Lowerer::LoweredValue Lowerer::LowerIndirectCall(const frontend::Expression& expression) {
  const auto callee = LowerExpression(*expression.callee);
  // callee 也可能是可重写的局部变量，必须在求值实参前保存。
  const auto callable = AllocateRegister(expression.location);
  Emit({
      .opcode = Opcode::Move,
      .dst = callable,
      .lhs = callee.reg,
      .location = expression.location,
  });
  const auto count = expression.arguments.size();
  const auto base = AllocateRegisterWindow(count, expression.location);
  LowerArguments(expression, base);
  const auto result = AllocateRegister(expression.location);
  Emit({
      .opcode = Opcode::CallIndirect,
      .dst = result,
      .lhs = base,
      .rhs = callable,
      .index = static_cast<std::uint32_t>(count),
      .location = expression.location,
      .no_normal_return =
          model_.expression_types.at(&expression).kind == frontend::TypeDescriptor::Kind::Never,
  });
  return {.reg = result, .type = model_.expression_types.at(&expression)};
}

Lowerer::LoweredValue Lowerer::LowerInterfaceCall(const frontend::Expression& expression) {
  const auto& member = model_.interface_members.at(&expression);
  const auto receiver = LowerExpression(*expression.callee->object);
  const auto& signature = model_.interfaces.at(member.owner).methods.at(member.member);
  std::optional<std::size_t> null_jump;
  if (expression.callee->null_safe) {
    null_jump = BeginNullSafe(receiver.reg, expression.location);
  }
  auto result = LowerInvocation(
      expression, signature,
      method_selectors_.at(QualifiedMemberKey({.owner = member.owner, .name = member.member})),
      &receiver, Opcode::CallVirtual);
  FinishNullSafe(null_jump, result.reg, expression.location);
  result.type = model_.expression_types.at(&expression);
  return result;
}

}  // namespace vela::ir
