#include "runtime/native/native_contracts.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>

#include "base/declaration.h"
#include "base/layout_description.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_image.h"

namespace vela::runtime {
namespace {

bool IsSameOptionalType(const NativeImage& left_image,
                        std::uint32_t left,
                        const NativeImage& right_image,
                        std::uint32_t right) {
  if (left == kNoNativeIndex || right == kNoNativeIndex) {
    return left == right;
  }
  return IsSameNativeType(left_image, left_image.types.values()[left], right_image,
                          right_image.types.values()[right]);
}

bool IsSameSignature(const NativeImage& left_image,
                     const NativeSignatureDescription& left,
                     const NativeImage& right_image,
                     const NativeSignatureDescription& right) {
  if (left.has_result != right.has_result || left.parameters.size != right.parameters.size ||
      left.has_narrowed_parameter != right.has_narrowed_parameter ||
      left.has_false_narrowed_parameter != right.has_false_narrowed_parameter) {
    return false;
  }
  const auto is_same_optional_type = [&](std::uint32_t present, const NativeTypeDescription& first,
                                         const NativeTypeDescription& second) {
    return present == 0 || IsSameNativeType(left_image, first, right_image, second);
  };
  if (!is_same_optional_type(left.has_result, left.result, right.result) ||
      !is_same_optional_type(left.has_narrowed_parameter, left.narrowed_parameter,
                             right.narrowed_parameter) ||
      !is_same_optional_type(left.has_false_narrowed_parameter, left.false_narrowed_parameter,
                             right.false_narrowed_parameter)) {
    return false;
  }
  const auto left_parameters = left.parameters.values();
  const auto right_parameters = right.parameters.values();
  for (std::size_t index = 0; index < left_parameters.size(); ++index) {
    const auto& first = left_parameters.subspan(index).front();
    const auto& second = right_parameters.subspan(index).front();
    if (first.flags != second.flags ||
        !IsSameNativeType(left_image, first.type, right_image, second.type)) {
      return false;
    }
  }
  return true;
}

bool IsSameTextList(NativeTable<NativeText> left, NativeTable<NativeText> right) {
  return std::ranges::equal(left.values(), right.values(), {}, &NativeText::text,
                            &NativeText::text);
}

using DeclarationIndex = absl::flat_hash_map<DeclarationId, const NativeDeclarationDescription*>;
using DeclarationSlots =
    absl::flat_hash_map<std::pair<DeclarationId, std::string_view>, DeclarationKind>;

std::expected<void, NativeContractViolation> CheckDeclarationContract(
    const NativeDeclarationDescription& declaration,
    const DeclarationIndex& declarations,
    const DeclarationSlots& slots) {
  const auto kind = static_cast<DeclarationKind>(declaration.kind);
  if (kind == DeclarationKind::Field || kind == DeclarationKind::StaticField) {
    const auto matching = slots.find(std::pair(declaration.owner, declaration.name.text()));
    if (matching != slots.end() && kind != matching->second) {
      return std::unexpected(NativeContractViolation{
          .declaration = declaration.identity,
          .message = "field instance/static storage changed; Reload is required",
      });
    }
  }
  const auto found = declarations.find(declaration.identity);
  if (found == declarations.end()) {
    if (kind == DeclarationKind::Class || kind == DeclarationKind::Interface ||
        kind == DeclarationKind::Enum) {
      return std::unexpected(NativeContractViolation{
          .declaration = declaration.identity,
          .message = "nominal type was deleted or changed kind; Reload is required",
      });
    }
  } else if (!IsSameTextList(declaration.type_parameters, found->second->type_parameters)) {
    return std::unexpected(NativeContractViolation{
        .declaration = declaration.identity,
        .message = "generic parameter list changed; Reload is required",
    });
  } else if (!IsSameTextList(declaration.enum_members, found->second->enum_members)) {
    return std::unexpected(NativeContractViolation{
        .declaration = declaration.identity,
        .message = "enum members or their order changed; Reload is required",
    });
  } else if (declaration.generic_signature.text() != found->second->generic_signature.text()) {
    return std::unexpected(NativeContractViolation{
        .declaration = declaration.identity,
        .message = "generic declaration signature changed; Reload is required",
    });
  }
  return {};
}

std::expected<void, NativeContractViolation> CheckFieldContracts(
    const NativeImage& previous_image,
    const NativeClassDescription& previous,
    const NativeImage& candidate_image,
    const NativeClassDescription& candidate) {
  absl::flat_hash_map<DeclarationId, const NativeFieldDescription*> fields;
  for (const auto& field : candidate.fields.values()) {
    fields.emplace(field.declaration, &field);
  }
  for (const auto& field : previous.fields.values()) {
    const auto matching = fields.find(field.declaration);
    if (matching == fields.end()) {
      continue;
    }
    const auto& next = *matching->second;
    if ((field.flags & kNativeReactiveFieldMask) != (next.flags & kNativeReactiveFieldMask)) {
      return std::unexpected(NativeContractViolation{
          .declaration = field.declaration,
          .message = "field reactivity changed; Reload is required",
      });
    }
    if ((field.flags & kNativeConstantField) != (next.flags & kNativeConstantField)) {
      return std::unexpected(NativeContractViolation{
          .declaration = field.declaration,
          .message = "field mutability changed; Reload is required",
      });
    }
    if (!IsSameNativeType(previous_image, previous_image.types.values().subspan(field.type).front(),
                          candidate_image,
                          candidate_image.types.values().subspan(next.type).front())) {
      return std::unexpected(NativeContractViolation{
          .declaration = field.declaration,
          .message = "field type or nullability changed; Reload is required",
      });
    }
  }
  return {};
}

std::expected<void, NativeContractViolation> CheckStructLayoutContract(
    const NativeClassDescription& previous,
    const NativeClassDescription& candidate) {
  if (static_cast<layout::Class::Kind>(previous.kind) != layout::Class::Kind::Struct) {
    return {};
  }
  if (previous.field_count != candidate.field_count ||
      !std::ranges::equal(previous.value_slots.values(), candidate.value_slots.values()) ||
      !std::ranges::equal(previous.fields.values(), candidate.fields.values(), {},
                          &NativeFieldDescription::declaration,
                          &NativeFieldDescription::declaration)) {
    return std::unexpected(NativeContractViolation{
        .declaration = previous.declaration,
        .message = "struct field layout changed; Reload is required",
    });
  }
  return {};
}

std::vector<std::uint64_t> InterfaceSet(const NativeImage& image,
                                        const NativeClassDescription& type) {
  std::vector<std::uint64_t> identities;
  const auto declarations = image.interface_declarations.values();
  for (const auto index : type.interfaces.values()) {
    identities.push_back(declarations.subspan(index).front().value);
  }
  std::ranges::sort(identities);
  return identities;
}

}  // namespace

bool IsSameNativeType(const NativeImage& left_image,
                      const NativeTypeDescription& left,
                      const NativeImage& right_image,
                      const NativeTypeDescription& right) {
  if (left.kind != right.kind || left.nullable != right.nullable) {
    return false;
  }
  using Kind = layout::Type::Kind;
  switch (static_cast<Kind>(left.kind)) {
    case Kind::Class:
    case Kind::Enum: {
      const auto& first = left_image.classes.values().subspan(left.index).front();
      const auto& second = right_image.classes.values().subspan(right.index).front();
      if ((static_cast<layout::Class::Kind>(first.kind) == layout::Class::Kind::Struct) !=
          (static_cast<layout::Class::Kind>(second.kind) == layout::Class::Kind::Struct)) {
        return false;
      }
      if (static_cast<layout::Class::Kind>(first.kind) == layout::Class::Kind::Host ||
          static_cast<layout::Class::Kind>(second.kind) == layout::Class::Kind::Host) {
        return first.kind == second.kind && first.native_key.text() == second.native_key.text();
      }
      if (first.native_key.text() != second.native_key.text()) {
        return false;
      }
      if (first.declaration != DeclarationId{} || second.declaration != DeclarationId{}) {
        return first.declaration == second.declaration;
      }
      // 固定 runtime 结构由布局种类标识；版本内捕获布局不形成跨版本名义类型。
      const auto kind = static_cast<layout::Class::Kind>(first.kind);
      return first.kind == second.kind &&
             (kind == layout::Class::Kind::RuntimeError || kind == layout::Class::Kind::DateParts);
    }
    case Kind::Interface:
      return left_image.interface_declarations.values().subspan(left.index).front() ==
             right_image.interface_declarations.values().subspan(right.index).front();
    case Kind::Array:
    case Kind::ReactiveList:
      return IsSameNativeType(
          left_image, left_image.arrays.values().subspan(left.index).front().element, right_image,
          right_image.arrays.values().subspan(right.index).front().element);
    case Kind::Set:
    case Kind::Map: {
      const auto& first = left_image.collections.values().subspan(left.index).front();
      const auto& second = right_image.collections.values().subspan(right.index).front();
      return first.has_value == second.has_value &&
             IsSameNativeType(left_image, first.key, right_image, second.key) &&
             (first.has_value == 0 ||
              IsSameNativeType(left_image, first.value, right_image, second.value));
    }
    case Kind::Function:
    case Kind::ReactiveRead:
    case Kind::Future:
    case Kind::Completer:
      return IsSameSignature(left_image, left_image.signatures.values().subspan(left.index).front(),
                             right_image,
                             right_image.signatures.values().subspan(right.index).front());
    default:
      return true;
  }
}

std::expected<void, NativeContractViolation> CheckNativeCallContract(
    const NativeImage& previous_image,
    const NativeFunctionDescription& previous,
    const NativeImage& candidate_image,
    const NativeFunctionDescription& candidate) {
  const auto violation = [&](std::string_view message) {
    return std::unexpected(NativeContractViolation{
        .declaration = candidate.identity.declaration,
        .message = std::string(message),
    });
  };
  const auto generated = (candidate.flags & kNativeGeneratedConstructor) != 0;
  const auto was_generated = (previous.flags & kNativeGeneratedConstructor) != 0;
  if (generated != was_generated) {
    return violation("constructor kind changed; Reload is required");
  }
  if (generated) {
    return {};
  }
  constexpr auto kSignatureFlags = kNativeAsyncFunction | kNativeTypedFunction | kNativeEnumResult |
                                   kNativeComputedStorageResult;
  if ((previous.flags & kSignatureFlags) != (candidate.flags & kSignatureFlags) ||
      previous.parameter_count != candidate.parameter_count ||
      previous.hidden_parameters != candidate.hidden_parameters ||
      previous.parameters.size != candidate.parameters.size ||
      previous.native_symbol.text() != candidate.native_symbol.text()) {
    return violation("function calling convention changed; Reload is required");
  }
  const auto previous_types = previous_image.types.values();
  const auto candidate_types = candidate_image.types.values();
  const auto first_result = previous.result_type;
  const auto second_result = candidate.result_type;
  if ((candidate.flags & kNativeComputedStorageResult) == 0 &&
      !IsSameOptionalType(previous_image, first_result, candidate_image, second_result)) {
    return violation("function return type changed; Reload is required");
  }
  if (!IsSameOptionalType(previous_image, previous.receiver_type, candidate_image,
                          candidate.receiver_type)) {
    return violation("function receiver type changed; Reload is required");
  }
  const auto first_parameters = previous.parameters.values();
  const auto second_parameters = candidate.parameters.values();
  for (std::size_t index = 0; index < first_parameters.size(); ++index) {
    const auto& first = first_parameters.subspan(index).front();
    const auto& second = second_parameters.subspan(index).front();
    if (first.name.text() != second.name.text() || first.flags != second.flags ||
        !IsSameNativeType(previous_image, previous_types.subspan(first.type).front(),
                          candidate_image, candidate_types.subspan(second.type).front())) {
      return violation("function parameter contract changed; Reload is required");
    }
  }
  return {};
}

std::expected<void, NativeContractViolation> CheckNativeNominalContracts(
    const NativeImage& previous,
    const NativeImage& candidate) {
  DeclarationIndex declarations;
  DeclarationSlots slots;
  for (const auto& declaration : candidate.declarations.values()) {
    declarations.emplace(declaration.identity, &declaration);
    const auto kind = static_cast<DeclarationKind>(declaration.kind);
    if (kind == DeclarationKind::Field || kind == DeclarationKind::StaticField) {
      slots.emplace(std::pair(declaration.owner, declaration.name.text()), kind);
    }
  }
  for (const auto& declaration : previous.declarations.values()) {
    if (const auto checked = CheckDeclarationContract(declaration, declarations, slots); !checked) {
      return checked;
    }
  }
  absl::flat_hash_map<DeclarationId, const NativeClassDescription*> classes;
  for (const auto& type : candidate.classes.values()) {
    if (type.declaration != DeclarationId{}) {
      classes.emplace(type.declaration, &type);
    }
  }
  for (const auto& type : previous.classes.values()) {
    const auto found = classes.find(type.declaration);
    if (found == classes.end()) {
      continue;
    }
    const auto& replacement = *found->second;
    if (type.native_key.text() != replacement.native_key.text() ||
        type.native_contract.text() != replacement.native_contract.text()) {
      return std::unexpected(NativeContractViolation{
          .declaration = type.declaration,
          .message = "native class binding changed; a new host session is required",
      });
    }
    if (type.kind != replacement.kind || type.base_class != replacement.base_class ||
        InterfaceSet(previous, type) != InterfaceSet(candidate, replacement)) {
      return std::unexpected(NativeContractViolation{
          .declaration = type.declaration,
          .message = "class kind, superclass or implemented interfaces changed; Reload is required",
      });
    }
    if (const auto layout = CheckStructLayoutContract(type, replacement); !layout) {
      return layout;
    }
    if (const auto fields = CheckFieldContracts(previous, type, candidate, replacement); !fields) {
      return fields;
    }
  }
  return {};
}

}  // namespace vela::runtime
