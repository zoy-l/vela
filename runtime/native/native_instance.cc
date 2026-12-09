#include "runtime/native/native_instance.h"
#include "base/inline_layout.h"
#include "base/reactivity.h"
#include "runtime/isolate/external_resources.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "base/callable.h"
#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/layout_description.h"
#include "base/member.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/isolate/layout_transaction.h"
#include "runtime/isolate/member_table.h"
#include "runtime/isolate/program_layouts.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_global_internal.h"
#include "runtime/native/native_host_target.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_program_state.h"
#include "runtime/native_build_identity.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {

HeapObject& NativeInstance::current_state() const noexcept {
  const auto* session = dispatch();
  return session == nullptr ? *anchor_.AsObject() : session->current_state();
}

std::uint64_t NativeInstance::current_revision() const noexcept {
  const auto* session = dispatch();
  return session == nullptr ? image().revision : session->revision();
}
namespace {

enum class NativeArrayInitialization : std::uint8_t { Value, Default };

std::unexpected<NativeInstantiationError> OutOfMemory(std::string message) {
  return std::unexpected(NativeInstantiationError{
      .status = NativeInstantiationStatus::OutOfMemory,
      .message = std::move(message),
  });
}

template <class T>
T* AllocateNativeArray(Heap& heap,
                       std::size_t count,
                       NativeArrayInitialization initialization = NativeArrayInitialization::Value) {
  if (count == 0 || count > std::numeric_limits<std::size_t>::max() / sizeof(T)) {
    return nullptr;
  }
  auto* values = static_cast<T*>(heap.AllocateNative(count * sizeof(T)));
  if (values != nullptr) {
    if (initialization == NativeArrayInitialization::Value) {
      std::uninitialized_value_construct_n(values, count);
    } else {
      std::uninitialized_default_construct_n(values, count);
    }
  }
  return values;
}

template <class Target, class Source, class Convert>
std::vector<Target> ConvertTable(NativeTable<Source> table, const Convert& convert) {
  std::vector<Target> result;
  result.reserve(table.size);
  std::ranges::transform(table.values(), std::back_inserter(result), convert);
  return result;
}

template <class T>
std::vector<T> CopyTable(NativeTable<T> table) {
  const auto values = table.values();
  return {values.begin(), values.end()};
}

std::optional<std::uint32_t> OptionalIndex(std::uint32_t index) {
  return index == kNoNativeIndex ? std::nullopt : std::optional(index);
}

std::uint32_t RequireFieldIndex(const ClassLayout& layout, DeclarationId declaration) {
  const auto slot = layout.FieldIndex(declaration);
  if (!slot) {
    std::unreachable();
  }
  return *slot;
}

std::string Text(NativeText text) {
  return std::string(text.text());
}

std::uint32_t NativeFieldSlots(const NativeImage& image, const NativeFieldDescription& field) {
  if ((field.flags & kNativeComputedField) != 0) {
    return 1;
  }
  const auto& type = image.types.values()[field.type];
  if (type.kind != static_cast<std::uint32_t>(layout::Type::Kind::Class)) {
    return 1;
  }
  const auto& owner = image.classes.values()[type.index];
  if (owner.kind != static_cast<std::uint32_t>(layout::Class::Kind::Struct)) {
    return 1;
  }
  return InlineFieldSlotCount(owner.field_count, type.nullable != 0);
}

layout::Type DescribeType(const NativeTypeDescription& type) {
  return {
      .kind = static_cast<layout::Type::Kind>(type.kind),
      .nullable = type.nullable != 0,
      .index = type.index,
  };
}

layout::Class DescribeClass(const NativeClassDescription& source) {
  layout::Class result{
      .name = Text(source.name),
      .native_key = Text(source.native_key),
      .native_contract = Text(source.native_contract),
      .kind = static_cast<layout::Class::Kind>(source.kind),
      .field_count = source.field_count,
      .reference_fields = CopyTable(source.reference_fields),
      .callable = std::nullopt,
      .interfaces = CopyTable(source.interfaces),
      .callable_type = OptionalIndex(source.callable_type),
      .value_slots = CopyTable(source.value_slots),
  };
  if (source.callable_function != kNoNativeIndex) {
    result.callable = CallableTarget{
        .function = source.callable_function,
        .mode = static_cast<CallableMode>(source.callable_mode),
    };
  }
  return result;
}

layout::Signature DescribeSignature(const NativeSignatureDescription& source) {
  layout::Signature result{
      .name = Text(source.name),
      .parameters = ConvertTable<layout::Signature::Parameter>(
          source.parameters,
          [](const NativeSignatureParameter& parameter) {
            return layout::Signature::Parameter{
                .type = DescribeType(parameter.type),
                .optional = (parameter.flags & kNativeOptionalParameter) != 0,
                .rest = (parameter.flags & kNativeRestParameter) != 0,
            };
          }),
  };
  if (source.has_result != 0) {
    result.result = DescribeType(source.result);
  }
  if (source.has_narrowed_parameter != 0) {
    result.narrowed_parameter = DescribeType(source.narrowed_parameter);
  }
  if (source.has_false_narrowed_parameter != 0) {
    result.false_narrowed_parameter = DescribeType(source.false_narrowed_parameter);
  }
  return result;
}

std::expected<void, NativeInstantiationError> ValidateImage(
    const NativeImage& image,
    const NativeTypeIdentities* identities) {
  if (image.abi_version != kNativeAbiVersion || image.record_bytes != sizeof(NativeImage) ||
      image.abi_identity.text() != NativeRuntimeAbiIdentity()) {
    return std::unexpected(NativeInstantiationError{
        .status = NativeInstantiationStatus::AbiMismatch,
        .message = "native image and runtime ABI identities do not match",
    });
  }
  if (image.target.text() != NativeTargetIdentity()) {
    return std::unexpected(NativeInstantiationError{
        .status = NativeInstantiationStatus::TargetMismatch,
        .message = "native image and runtime targets do not match",
    });
  }
  if (image.IsReloadable() && identities == nullptr) {
    return std::unexpected(NativeInstantiationError{
        .status = NativeInstantiationStatus::MissingSession,
        .message = "reloadable images must be instantiated by their session dispatch",
    });
  }
  return {};
}

std::expected<void, NativeInstantiationError> PrepareFieldCaches(NativeProgramState& state) {
  const auto& image = *state.image;
  state.field_caches.reserve(image.functions.size);
  for (const auto& function : image.functions.values()) {
    const auto fields = function.dependencies == nullptr ? std::span<const DeclarationId>{}
                                                         : function.dependencies->fields.values();
    // 源位置依赖保留每次访问；物理槽缓存按稳定字段身份合并读写和重复访问。
    const absl::flat_hash_set<DeclarationId> unique(fields.begin(), fields.end());
    const auto count = unique.size();
    if (count == 0) {
      state.field_caches.emplace_back();
      continue;
    }
    auto* caches = AllocateNativeArray<NativeFieldCache>(state.isolate->heap(), count);
    if (caches == nullptr) {
      return OutOfMemory("out of memory creating native field caches");
    }
    state.field_caches.emplace_back(caches, count);
  }
  return {};
}

std::expected<void, NativeInstantiationError> InitializeDirectFieldLayouts(
    NativeProgramState& state) {
  const auto classes = state.image->classes.values();
  const auto count = classes.size();
  auto& heap = state.isolate->heap();
  state.direct_field_layouts =
      AllocateNativeArray<const ClassLayout*>(heap, count, NativeArrayInitialization::Default);
  if (count != 0 && state.direct_field_layouts == nullptr) {
    return OutOfMemory("out of memory creating native direct field layouts");
  }
  const auto direct_layouts = std::span(state.direct_field_layouts, count);
  for (std::size_t index = 0; index < count; ++index) {
    const auto& description = classes[index];
    const auto* layout = state.layouts.classes[index];
    std::uint32_t offset = 0;
    bool canonical = true;
    for (const auto& field : description.fields.values()) {
      canonical = canonical && layout->FieldIndex(field.declaration) == offset;
      offset += NativeFieldSlots(*state.image, field);
    }
    canonical = canonical && offset == layout->field_count();
    direct_layouts[index] = canonical ? layout : nullptr;
  }
  return {};
}

layout::Program DescribeLayouts(const NativeImage& image) {
  return {
      .interfaces = ConvertTable<std::string>(image.interfaces, Text),
      .classes = ConvertTable<layout::Class>(image.classes, DescribeClass),
      .arrays = ConvertTable<layout::Array>(image.arrays,
                                            [](const NativeArrayDescription& source) {
                                              return layout::Array{
                                                  .name = Text(source.name),
                                                  .element = DescribeType(source.element),
                                                  .record_fields = source.record_fields,
                                              };
                                            }),
      .collections = ConvertTable<layout::Collection>(
          image.collections,
          [](const NativeCollectionDescription& source) {
            layout::Collection result{.name = Text(source.name), .key = DescribeType(source.key)};
            if (source.has_value != 0) {
              result.value = DescribeType(source.value);
            }
            return result;
          }),
      .signatures = ConvertTable<layout::Signature>(image.signatures, DescribeSignature),
      .types = ConvertTable<layout::Type>(image.types, DescribeType),
      .array_types = CopyTable(image.array_types),
      .collection_types = CopyTable(image.collection_types),
      .nominals = {},
  };
}

void BindReloadableFields(layout::Class& description,
                          const NativeClassDescription& type,
                          const NativeImage& image,
                          std::vector<DeclarationId>& fields,
                          ClassLayoutOptions& options) {
  options.storage = ClassStorage::Reloadable;
  const auto declared = type.fields.values();
  absl::flat_hash_set<DeclarationId> present;
  for (const auto& field : declared) {
    present.insert(field.declaration);
  }
  absl::flat_hash_map<DeclarationId, std::uint32_t> slots;
  for (std::size_t slot = 0; slot < fields.size(); ++slot) {
    auto& field = fields[slot];
    if (!present.contains(field)) {
      field = {};
    } else {
      slots.emplace(field, static_cast<std::uint32_t>(slot));
    }
  }
  std::vector<std::uint32_t> remapping;
  for (const auto& field : declared) {
    const auto [slot, inserted] =
        slots.try_emplace(field.declaration, static_cast<std::uint32_t>(fields.size()));
    const auto count = NativeFieldSlots(image, field);
    if (inserted) {
      fields.insert(fields.end(), count, field.declaration);
    }
    for (std::uint32_t leaf = 0; leaf < count; ++leaf) {
      remapping.push_back(slot->second + leaf);
    }
  }
  for (auto& reference : description.reference_fields) {
    reference = remapping[reference];
  }
  description.field_count = static_cast<std::uint32_t>(fields.size());
  options.field_declarations = fields;
}

void RegisterInterfaces(const NativeImage& image,
                        const layout::Program& description,
                        Isolate& isolate,
                        NativeTypeIdentities& identities,
                        LayoutCache& cache) {
  const auto interface_ids = image.interface_declarations.values();
  for (std::size_t index = 0; index < description.interfaces.size(); ++index) {
    const auto identity = interface_ids[index];
    if (identity == DeclarationId{}) {
      continue;
    }
    const auto [entry, inserted] = identities.interfaces.try_emplace(identity, nullptr);
    if (inserted) {
      entry->second = isolate.CreateInterfaceType(identity);
    }
    cache.interfaces.emplace(description.interfaces[index], entry->second);
  }
}

std::vector<ClassLayoutOptions> ReloadableClassOptions(const NativeImage& image,
                                                       layout::Program& description,
                                                       Isolate& isolate,
                                                       NativeTypeIdentities& identities,
                                                       LayoutCache& cache) {
  RegisterInterfaces(image, description, isolate, identities, cache);
  const auto classes = image.classes.values();
  std::vector<ClassLayoutOptions> result(classes.size());
  for (std::size_t index = 0; index < classes.size(); ++index) {
    const auto& type = classes[index];
    const auto kind = static_cast<layout::Class::Kind>(type.kind);
    if (kind == layout::Class::Kind::Host) {
      auto* layout = isolate.FindNativeClass(type.native_key.text())->layout;
      identities.classes.try_emplace(type.declaration, &layout->nominal_type());
      continue;
    }
    if (type.declaration == DeclarationId{} || kind == layout::Class::Kind::RuntimeError ||
        kind == layout::Class::Kind::DateParts) {
      continue;
    }
    const auto [entry, inserted] = identities.classes.try_emplace(type.declaration, nullptr);
    if (inserted) {
      std::vector<const InterfaceType*> interfaces;
      for (const auto interface : type.interfaces.values()) {
        interfaces.push_back(cache.interfaces.at(description.interfaces[interface]));
      }
      entry->second = isolate.CreateNominalType({
          .kind = ClassNominalKind(description.classes[index]),
          .interfaces = std::move(interfaces),
          .declaration = type.declaration,
      });
    }
    auto& options = result[index];
    options.nominal = entry->second;
    if (kind == layout::Class::Kind::Instance && type.callable_function == kNoNativeIndex) {
      auto& fields = identities.fields.try_emplace(type.declaration).first->second;
      BindReloadableFields(description.classes[index], type, image, fields, options);
    }
  }
  return result;
}

void BindMemberIndices(NativeProgramState& state) {
  const auto& image = *state.image;
  state.class_name_indices.reserve(state.layouts.classes.size());
  const auto classes = image.classes.values();
  for (std::size_t index = 0; index < state.layouts.classes.size(); ++index) {
    auto* type = state.layouts.classes[index];
    if (type->callable() != nullptr) {
      type->BindCodeIdentity(*state.code_identity);
    }
    const auto* nominal = &type->nominal_type();
    state.class_indices.emplace(nominal, static_cast<std::uint32_t>(index));
    const auto& class_description = classes[index];
    state.class_name_indices.emplace(class_description.name.text(),
                                     static_cast<std::uint32_t>(index));
    const auto names = class_description.enum_members.values();
    for (std::size_t ordinal = 0; ordinal < names.size(); ++ordinal) {
      state.enum_members.emplace(std::pair(nominal, names[ordinal].text()),
                                 static_cast<std::uint32_t>(ordinal));
    }
  }
  const auto interfaces = image.interfaces.values();
  state.interface_name_indices.reserve(interfaces.size());
  for (std::size_t index = 0; index < interfaces.size(); ++index) {
    state.interface_name_indices.emplace(interfaces[index].text(),
                                         static_cast<std::uint32_t>(index));
  }
}

std::vector<MemberTable::Member> DescribeMembers(const NativeImage& image,
                                                 const ProgramLayouts& layouts) {
  std::vector<MemberTable::Member> members;
  members.reserve(image.members.size);
  for (const auto& member : image.members.values()) {
    auto target = member.target;
    if (member.kind == static_cast<std::uint32_t>(MemberKind::Field)) {
      const auto& receiver = image.types.values()[member.receiver_type];
      const auto* layout = layouts.classes[receiver.index];
      if (!layout->IsStruct()) {
        const auto fields = image.classes.values()[receiver.index].fields.values();
        if (layout->storage() == ClassStorage::Reloadable) {
          target = RequireFieldIndex(*layout, fields[target].declaration);
        } else {
          std::uint32_t offset = 0;
          for (const auto& field : fields.first(target)) {
            offset += NativeFieldSlots(image, field);
          }
          target = offset;
        }
      }
    }
    members.push_back({
        .receiver_type = member.receiver_type,
        .name = member.name.text(),
        .kind = static_cast<MemberKind>(member.kind),
        .target = target,
        .type = OptionalIndex(member.type),
        .setter = OptionalIndex(member.setter),
        .is_read_only = member.read_only != 0,
    });
  }
  return members;
}

void BindClassValueFields(const NativeImage& image,
                          const ProgramLayouts& layouts,
                          std::size_t index) {
  const auto& description = image.classes.values()[index];
  auto& layout = *layouts.classes[index];
  std::vector<ValueField> fields;
  if (!layout.IsStruct()) {
    fields.resize(layout.field_count());
    for (std::uint32_t slot = 0; slot < fields.size(); ++slot) {
      fields[slot].offset = slot;
    }
  }
  std::uint32_t offset = 0;
  for (const auto& field : description.fields.values()) {
    const auto& type = layouts.types[field.type];
    const auto* nominal = type.nominal;
    const auto* nested =
        (field.flags & kNativeComputedField) == 0 && nominal != nullptr && nominal->IsStruct()
            ? nominal->fixed_layout()
            : nullptr;
    if (layout.storage() == ClassStorage::Reloadable) {
      offset = RequireFieldIndex(layout, field.declaration);
    }
    auto reactivity = Reactivity::None;
    if ((field.flags & kNativeComputedField) != 0) {
      reactivity = Reactivity::Computed;
    } else if ((field.flags & kNativeSignalField) != 0) {
      reactivity = Reactivity::Signal;
    }
    const ValueField value{
        .offset = offset,
        .layout = nested,
        .nullable = type.nullable,
        .declaration = field.declaration,
        .reactivity = reactivity,
    };
    if (layout.IsStruct()) {
      fields.push_back(value);
      // struct 内部只保存叶子和可空存在位；空嵌套值没有对象字段的占位槽。
      offset += nested == nullptr ? 1U : nested->field_count() + (type.nullable ? 1U : 0U);
    } else {
      fields[offset] = value;
      offset += NativeFieldSlots(image, field);
    }
  }
  layout.BindValueFields(std::move(fields));
}

void BindValueFields(const NativeImage& image, const ProgramLayouts& layouts) {
  const auto descriptions = image.classes.values();
  for (std::size_t index = 0; index < descriptions.size(); ++index) {
    const auto& layout = *layouts.classes[index];
    const auto kind = static_cast<layout::Class::Kind>(descriptions[index].kind);
    if ((kind == layout::Class::Kind::Struct || kind == layout::Class::Kind::Instance) &&
        layout.value_fields().empty()) {
      BindClassValueFields(image, layouts, index);
    }
  }
}

CallSignature DescribeCall(const NativeFunctionDescription& source) {
  CallSignature result{
      .parameters =
          ConvertTable<CallSignature::Parameter>(source.parameters,
                                                 [](const NativeCallParameter& parameter) {
                                                   return CallSignature::Parameter{
                                                       .name = Text(parameter.name),
                                                       .type = parameter.type,
                                                       .optional = parameter.IsOptional(),
                                                       .rest = parameter.IsRest(),
                                                       .has_default = parameter.HasDefault(),
                                                   };
                                                 }),
      .result = OptionalIndex(source.result_type),
      .hidden_parameters = static_cast<std::uint8_t>(source.hidden_parameters),
      .receiver = OptionalIndex(source.receiver_type),
      .parameter_name_order = {},
  };
  result.IndexParameters();
  return result;
}

}  // namespace

std::string_view NativeRuntimeAbiIdentity() noexcept {
  return kNativeBuildIdentity;
}

std::string_view NativeTargetIdentity() noexcept {
  return kNativeTargetIdentity;
}

const CallSignature& NativeInstance::call_signature(std::size_t function) const noexcept {
  auto& signature = data_->call_signatures[function];
  if (signature == nullptr) {
    signature = data_->call_signature_pool.Create(DescribeCall(data_->image->function(function)));
  }
  return *signature;
}

NativeInstance::NativeInstance(NativeProgramState& data,
                               Value anchor,
                               std::optional<ExternalResourceKind> root_owner)
    : data_(&data), anchor_(anchor), anchor_root_(data.isolate->heap(), &anchor_, 1, root_owner) {}

[[clang::always_inline]] NativeInstance NativeInstance::Borrow(HeapObject& state) {
  return {Heap::NativeProgram(state), Value::Object(&state), std::nullopt};
}

NativeInstance::NativeInstance(NativeProgramState& data, Value anchor) noexcept
    : data_(&data), anchor_(anchor), anchor_root_(std::nullopt) {}

NativeInstance NativeInstance::BorrowRooted(HeapObject& state) noexcept {
  return {Heap::NativeProgram(state), Value::Object(&state)};
}

std::expected<Value, ExecutionStatus> NativeInstance::InitializeGlobal(NativeExecution& execution,
                                                                       std::size_t index) {
  auto& state = data_->global_state(index);
  const auto& image = *data_->image;
  const auto function = image.global_initializers.values()[index];
  const auto entry = image.function(function).entry;
  auto& storage = *data_->values[NativeProgramState::kGlobals].AsObject();
  return internal::InitializeNativeGlobal(execution, entry, storage, index, state,
                                          image.global_flags.values()[index]);
}

std::expected<void, NativeInstantiationError> NativeInstance::BindImports(
    const layout::Program& description) {
  for (const auto& type : description.classes) {
    if (type.kind != layout::Class::Kind::Host) {
      continue;
    }
    const auto* binding = data_->isolate->FindNativeClass(type.native_key);
    if (binding == nullptr) {
      return std::unexpected(NativeInstantiationError{
          .status = NativeInstantiationStatus::MissingImport,
          .message = "unregistered native class '" + type.native_key + "'",
      });
    }
    if (binding->description->contract != type.native_contract) {
      return std::unexpected(NativeInstantiationError{
          .status = NativeInstantiationStatus::ImportSignatureMismatch,
          .message = "external class contract does not match registered native class '" +
                     type.native_key + "'",
      });
    }
  }
  const auto functions = data_->image->functions.values();
  data_->call_signatures.resize(functions.size());
  data_->imports = AllocateNativeArray<const NativeFunction::AotEntry*>(data_->isolate->heap(),
                                                                        functions.size());
  if (!functions.empty() && data_->imports == nullptr) {
    return OutOfMemory("out of memory creating native import bindings");
  }
  const auto imports = std::span(data_->imports, functions.size());
  for (const auto index : data_->image->imported_functions.values()) {
    const auto& function = functions[index];
    const auto symbol = function.native_symbol.text();
    auto binding = data_->isolate->FindNative(symbol);
    if (binding == nullptr) {
      return std::unexpected(NativeInstantiationError{
          .status = NativeInstantiationStatus::MissingImport,
          .message = "unregistered native function '" + std::string(symbol) + "'",
      });
    }
    if (!binding->IsSignatureCompatible(DescribeCall(function), description)) {
      return std::unexpected(NativeInstantiationError{
          .status = NativeInstantiationStatus::ImportSignatureMismatch,
          .message = "external declaration does not match native signature for '" +
                     std::string(symbol) + "'",
      });
    }
    imports[index] = &binding->aot_entry();
    data_->import_owners.push_back(std::move(binding));
  }
  return {};
}

namespace {

std::size_t ConstantSlotCount(const NativeImage& image) {
  std::size_t readers = 0;
  for (const auto& type : image.classes.values()) {
    if (type.shared_reader_slot != kNoNativeIndex) {
      readers = std::max(readers, static_cast<std::size_t>(type.shared_reader_slot) + 1);
    }
  }
  return image.strings.size + readers;
}

std::expected<void, NativeInstantiationError> InstallSharedReaders(const NativeProgramState& state,
                                                                   HeapObject& anchor) {
  const auto& image = *state.image;
  auto& heap = state.isolate->heap();
  auto& constants = *state.values[NativeProgramState::kConstants].AsObject();
  const auto classes = image.classes.values();
  for (std::size_t index = 0; index < classes.size(); ++index) {
    const auto& type = classes[index];
    if (type.shared_reader_slot == kNoNativeIndex) {
      continue;
    }
    auto* reader = heap.AllocateInstance(*state.layouts.classes[index]);
    if (reader == nullptr) {
      return OutOfMemory("out of memory creating shared constant reader");
    }
    // 无捕获句柄随当前映像安装一次，由程序常量池和外部保留的句柄共同保活。
    heap.SetNativeEnvironment(*reader, anchor, type.callable_function);
    heap.SetValueSlot(constants, image.strings.size + type.shared_reader_slot,
                      Value::Object(reader));
  }
  return {};
}

}  // namespace

std::expected<void, NativeInstantiationError> NativeInstance::InitializeConstants() {
  const auto& image = *data_->image;
  auto& heap = data_->isolate->heap();
  if (image.IsReloadable()) {
    // 程序锚点已保根，分配时类型图和规范布局均由该状态持有。
    const auto initialized = InitializeDirectFieldLayouts(*data_);
    if (!initialized) {
      return initialized;
    }
  }
  auto* constants = heap.AllocateValueSlots(ConstantSlotCount(image));
  if (constants == nullptr) {
    return OutOfMemory("out of memory creating native constant slots");
  }
  heap.SetNativeProgramSlot(*anchor_.AsObject(), NativeProgramState::kConstants,
                            Value::Object(constants));
  if (!image.IsReloadable()) {
    const auto global_count = image.global_initializers.size;
    data_->global_states = AllocateNativeArray<NativeProgramState::GlobalState>(heap, global_count);
    if (global_count != 0 && data_->global_states == nullptr) {
      return OutOfMemory("out of memory creating native global states");
    }
    auto* globals = heap.AllocateValueSlots(global_count);
    if (globals == nullptr) {
      return OutOfMemory("out of memory creating native program state");
    }
    heap.SetNativeProgramSlot(*anchor_.AsObject(), NativeProgramState::kGlobals,
                              Value::Object(globals));
    data_->global_values = Heap::ValueSlots(*globals).data();
  } else {
    const auto global_count = image.global_initializers.size;
    data_->global_caches = AllocateNativeArray<NativeGlobalCache>(heap, global_count);
    if (global_count != 0 && data_->global_caches == nullptr) {
      return OutOfMemory("out of memory creating reloadable global bindings");
    }
  }
  const auto strings = image.strings.values();
  for (std::size_t index = 0; index < strings.size(); ++index) {
    auto* string = heap.AllocateNativeString(strings[index], data_->image_owner);
    if (string == nullptr) {
      return OutOfMemory("out of memory creating native string constants");
    }
    heap.SetValueSlot(*constants, index, Value::String(string));
  }
  return InstallSharedReaders(*data_, *anchor_.AsObject());
}

std::optional<std::uint32_t> NativeInstance::FindFunction(std::string_view name) const noexcept {
  const auto functions = image().functions.values();
  for (std::size_t index = 0; index < functions.size(); ++index) {
    if (functions[index].name.text() == name) {
      return static_cast<std::uint32_t>(index);
    }
  }
  return std::nullopt;
}

std::expected<std::unique_ptr<NativeInstance>, NativeInstantiationError>
NativeInstance::Instantiate(Isolate& isolate, const NativeImage& image) {
  return Instantiate(isolate, image, {}, nullptr);
}

std::expected<std::unique_ptr<NativeInstance>, NativeInstantiationError>
NativeInstance::Instantiate(Isolate& isolate, std::shared_ptr<const NativeImage> image) {
  const auto& description = *image;
  return Instantiate(isolate, description, std::move(image), nullptr);
}

namespace {

void BindNominalBases(const NativeImage& image, const ProgramLayouts& layouts) {
  const auto classes = image.classes.values();
  if (std::ranges::none_of(classes,
                           [](const auto& type) { return type.base_class != DeclarationId{}; })) {
    return;
  }
  absl::flat_hash_map<DeclarationId, const NominalType*> nominal_types;
  for (std::size_t index = 0; index < classes.size(); ++index) {
    nominal_types.emplace(classes[index].declaration, &layouts.classes[index]->nominal_type());
  }
  for (std::size_t index = 0; index < classes.size(); ++index) {
    const auto base = classes[index].base_class;
    if (base != DeclarationId{}) {
      layouts.classes[index]->nominal_type().BindBase(*nominal_types.at(base));
    }
  }
}

}  // namespace

std::expected<std::unique_ptr<NativeInstance>, NativeInstantiationError>
NativeInstance::Instantiate(Isolate& isolate,
                            const NativeImage& image,
                            std::shared_ptr<const NativeImage> owner,
                            NativeTypeIdentities* identities) {
  if (const auto validated = ValidateImage(image, identities); !validated) {
    return std::unexpected(validated.error());
  }
  std::unique_ptr<NativeProgramState> data(new (std::nothrow)
                                               NativeProgramState(CurrentNativeHostTarget()));
  if (data == nullptr) {
    return OutOfMemory("out of memory creating native program state");
  }
  data->isolate = &isolate;
  data->image = &image;
  data->image_owner = std::move(owner);
  const auto closed = !image.IsReloadable();
  if (!closed) {
    if (const auto prepared = PrepareFieldCaches(*data); !prepared) {
      return std::unexpected(prepared.error());
    }
  }
  std::unique_ptr<NativeInstance> instance(new (std::nothrow) NativeInstance(
      *data, Value::Null(), ExternalResourceKind::NativeInstance));
  if (instance == nullptr) {
    return OutOfMemory("out of memory creating native program instance");
  }
  auto& state = *instance->data_;
  auto description = DescribeLayouts(image);
  const auto bound = instance->BindImports(description);
  if (!bound) {
    return std::unexpected(bound.error());
  }
  LayoutTransaction transaction(isolate, LayoutLifetime::Collectible);
  const auto existing = isolate.native_images_.find(&image);
  const auto has_owner = state.image_owner != nullptr;
  const auto can_reuse = closed && existing != isolate.native_images_.end() &&
                         existing->second.static_lifetime == !has_owner &&
                         (!has_owner || !existing->second.owner.expired());
  if (can_reuse) {
    state.layouts = existing->second.layouts;
    state.code_identity = existing->second.code_identity;
  } else {
    LayoutCache cache;
    cache.code_identity = isolate.CreateCodeIdentity();
    std::vector<ClassLayoutOptions> class_options;
    if (!closed) {
      class_options = ReloadableClassOptions(image, description, isolate, *identities, cache);
    }
    state.layouts = InstantiateLayouts(description, isolate, cache, class_options);
    state.code_identity = cache.code_identity;
    BindNominalBases(image, state.layouts);
  }
  BindValueFields(image, state.layouts);
  auto members = DescribeMembers(image, state.layouts);
  state.members = MemberTable(isolate.layout_buffers(), state.layouts.types, members);
  BindMemberIndices(state);
  auto* anchor = isolate.heap().AllocateNativeProgram(std::move(data));
  if (anchor == nullptr) {
    return OutOfMemory("out of memory publishing native program state");
  }
  instance->anchor_ = Value::Object(anchor);
  const auto initialized = instance->InitializeConstants();
  if (!initialized) {
    // 常量对象尚未逃逸；先清除候选根并回收其对象，再回滚被它们借用的布局。
    instance.reset();
    isolate.heap().Collect();
    return std::unexpected(initialized.error());
  }
  if (closed && !can_reuse) {
    isolate.native_images_.insert_or_assign(&image, Isolate::NativeImageCache{
                                                        .layouts = state.layouts,
                                                        .code_identity = state.code_identity,
                                                        .owner = state.image_owner,
                                                        .static_lifetime = !has_owner,
                                                    });
  }
  if (closed && !has_owner) {
    transaction.CommitStaticImage(*anchor);
  } else if (closed) {
    transaction.CommitImage();
  } else {
    transaction.CommitNative(*anchor);
  }
  return instance;
}

}  // namespace vela::runtime
