#include "compiler/frontend/typing/type_checker.h"

#include <cstdint>
#include <optional>
#include <string_view>

#include <absl/container/flat_hash_set.h>

#include "compiler/frontend/syntax/ast.h"
#include "compiler/frontend/syntax/names.h"
#include "compiler/frontend/typing/semantic_model.h"
#include "compiler/frontend/typing/type_names.h"

namespace vela::frontend {

void TypeChecker::ResolveStructLayouts() {
  absl::flat_hash_set<std::string_view> visiting;
  absl::flat_hash_set<std::string_view> complete;
  for (const auto& [name, owner] : classes_) {
    if (owner.type.value_layout != nullptr && !owner.type.is_abstract) {
      ResolveStructLayout(owner, visiting, complete);
    }
  }
}

void TypeChecker::ResolveStructLayout(const ClassInfo& owner,
                                      absl::flat_hash_set<std::string_view>& visiting,
                                      absl::flat_hash_set<std::string_view>& complete) {
  const auto name = owner.type.name;
  if (complete.contains(name)) {
    return;
  }
  visiting.insert(name);
  auto& layout = *owner.type.value_layout;
  for (const auto& field_name : owner.field_order) {
    const auto& field = owner.fields.at(field_name);
    const auto& type = field.type;
    if (type.value_layout != nullptr) {
      const auto nested_name = NonNullableTypeName(type);
      if (visiting.contains(nested_name)) {
        AddDiagnostic(field.declaration->location, "struct field creates a recursive value layout");
        continue;
      }
      ResolveStructLayout(classes_.at(nested_name), visiting, complete);
    }
    layout.offsets.push_back(static_cast<std::uint32_t>(layout.slots.size()));
    layout.fields.push_back(type);
    if (type.value_layout == nullptr) {
      layout.slots.push_back(type);
      continue;
    }
    // 可空的嵌套值有独立存在位，不能把引用字段的 null 当作整个值缺失。
    if (type.nullable) {
      layout.slots.push_back({.kind = Type::Kind::Bool, .name = kBoolTypeName});
    }
    const auto& nested_slots = type.value_layout->slots;
    layout.slots.insert(layout.slots.end(), nested_slots.begin(), nested_slots.end());
  }
  visiting.erase(name);
  complete.insert(name);
}

std::optional<TypeChecker::StructMemberField> TypeChecker::FindStructMemberField(
    const Expression& expression) const {
  if (const auto found = facts_.static_members.find(&expression);
      found != facts_.static_members.end()) {
    const auto& owner = classes_.at(found->second.owner);
    const auto field = owner.static_fields.find(found->second.member);
    return field == owner.static_fields.end()
               ? std::nullopt
               : std::optional(StructMemberField{.field = &field->second, .receiver = nullptr});
  }
  const auto* receiver = facts_.FindValueType(*expression.object);
  if (receiver == nullptr || receiver->kind != Type::Kind::Class) {
    return std::nullopt;
  }
  const auto* field = classes_.at(NonNullableTypeName(*receiver)).FindField(expression.text);
  return field == nullptr ? std::nullopt
                          : std::optional(StructMemberField{.field = field, .receiver = receiver});
}

void TypeChecker::CheckStructWriteTarget(const Expression& target) {
  // 结构体字段沿值投影追溯到根；隐式 reader 读取只提供一个值副本。
  if (!facts_.reactive_loads.contains(&target)) {
    switch (target.kind) {
      case Expression::Kind::Name:
        if (target.text != kReceiverName) {
          static_cast<void>(CheckAssignedBinding(target));
        }
        return;
      case Expression::Kind::Index:
        return;
      case Expression::Kind::GuardedReceiver:
        if (IsMutableStructPlace(target)) {
          return;
        }
        break;
      case Expression::Kind::Member:
        if (FindStructMemberField(target)) {
          CheckMemberAssignment(target);
          return;
        }
        break;
      default:
        break;
    }
  }
  AddDiagnostic(target.location, "cannot modify a field of a temporary struct value");
}

bool TypeChecker::IsMutableStructPlace(const Expression& expression) const {
  if (expression.kind == Expression::Kind::GuardedReceiver) {
    return facts_.mutable_struct_places.contains(&expression);
  }
  if (facts_.reactive_loads.contains(&expression)) {
    return false;
  }
  if (expression.kind == Expression::Kind::Name) {
    if (expression.text == kReceiverName) {
      return true;
    }
    const auto binding = LookupValueBinding(expression.text);
    if (const auto* local = binding.local) {
      return local->kind == BindingKind::Mutable;
    }
    const auto* global = binding.global;
    return global != nullptr && global->declaration->binding == BindingKind::Mutable;
  }
  if (expression.kind == Expression::Kind::Index) {
    const auto* receiver = facts_.FindValueType(*expression.object);
    return receiver != nullptr &&
           (receiver->kind == Type::Kind::Array || receiver->kind == Type::Kind::ReactiveList);
  }
  if (expression.kind != Expression::Kind::Member) {
    return false;
  }
  const auto member = FindStructMemberField(expression);
  return member && member->field->binding == BindingKind::Mutable &&
         (member->receiver == nullptr || member->receiver->value_layout == nullptr ||
          IsMutableStructPlace(*expression.object));
}

}  // namespace vela::frontend
