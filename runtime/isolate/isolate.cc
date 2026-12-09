#include "runtime/isolate/isolate.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/hash/hash.h>
#include "runtime/exceptions/error.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/library/date.h"
#include "runtime/library/standard_library.h"
#include "runtime/native/native_class.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_metadata_marks.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

template <class T>
void MarkCreatedMetadata(std::optional<NativeMetadataTracer>& tracer, const T* value) {
  if (tracer) {
    tracer->Mark(value);
  }
}

template <class T>
const T* InternLayout(T layout,
                      absl::flat_hash_map<T, const T*>& index,
                      std::vector<std::unique_ptr<T>>& storage) {
  const auto [entry, inserted] = index.try_emplace(layout, nullptr);
  if (inserted) {
    auto owned = std::make_unique<T>(std::move(layout));
    entry->second = owned.get();
    storage.push_back(std::move(owned));
  }
  return entry->second;
}

}  // namespace

template <class T>
void Isolate::TrackCreatedFixedMetadata(const T* value, NativeMetadataMarks& entries) {
  if (native_layout_transactions_ == 0) {
    entries.Erase(value);
    MarkCreatedMetadata(metadata_tracer_, value);
  }
}

NativeBindings Isolate::FreezeBindings() {
  NativeBindings result;
  result.functions_ = natives_;
  for (const auto& [key, binding] : native_classes_) {
    result.classes_.emplace(key, binding.description);
  }
  bindings_frozen_ = true;
  return result;
}

std::shared_ptr<const NativeFunction> Isolate::FindNative(std::string_view name) const {
  const auto found = natives_.find(name);
  return found == natives_.end() ? FindStandardNative(name) : found->second;
}

Isolate::Isolate(std::size_t gc_threshold, GcScheduling scheduling, GcStrategy strategy) noexcept
    : dynamic_array_layout_(
          CreateArrayLayout({.element = {.category = TypeConstraint::Category::Dynamic}})),
      dynamic_map_layout_(CreateCollectionLayout({
          .keys = {.element = {.kind = ValueKind::String}},
          .values = *dynamic_array_layout_,
      })),
      heap_(*this, gc_threshold, scheduling, strategy),
      native_dispatch_(*this) {
  scheduler_.reactivity_ = &reactivity_;
  scheduler_.heap_ = &heap_;
  constexpr auto references = std::to_array({kErrorMessageField, kErrorCodeField});
  error_layout_ = CreateClassLayout(kErrorFieldCount, references);
  date_parts_layout_ = CreateClassLayout(kDatePartsFieldCount, {});
}

Isolate::Isolate(NativeBindings bindings,
                 std::size_t gc_threshold,
                 GcScheduling scheduling,
                 GcStrategy strategy) noexcept
    : Isolate(gc_threshold, scheduling, strategy) {
  natives_ = std::move(bindings.functions_);
  for (auto& [key, description] : bindings.classes_) {
    native_classes_.emplace(key, NativeClassBinding{
                                     .description = std::move(description),
                                     .layout = CreateNativeClassLayout(),
                                 });
  }
  bindings_frozen_ = true;
}

Isolate::~Isolate() {
  reactivity_.Shutdown();
  // 先释放排队回调的根，再销毁堆；堆中挂起帧的析构仍可访问调度器。
  scheduler_.Shutdown();
  native_dispatch_.Close();
}

std::vector<ExternalResourceInfo> Isolate::ReloadBlockers() const {
  std::vector<ExternalResourceInfo> result;
  heap_.AppendExternalRoots(result);
  scheduler_.AppendExternalResources(result);
  return result;
}

std::expected<void, std::vector<ExternalResourceInfo>> Isolate::TryStop() {
  auto blockers = ReloadBlockers();
  if (!blockers.empty()) {
    return std::unexpected(std::move(blockers));
  }
  native_control_.RequestStop();
  reactivity_.Shutdown();
  native_dispatch_.Close();
  scheduler_.Shutdown();
  heap_.Collect();
  return {};
}

std::ostream& Isolate::output() noexcept {
  return output_ != nullptr ? *output_ : std::cout;
}

void Isolate::SetOutput(std::ostream& output) noexcept {
  output_ = &output;
}

ClassLayout* Isolate::CreateClassLayout(std::uint32_t field_count,
                                        std::span<const std::uint32_t> reference_fields,
                                        ClassLayoutOptions options) {
  const auto* supplied_nominal = options.nominal;
  auto* fixed_layout = supplied_nominal != nullptr ? supplied_nominal->fixed_layout_ : nullptr;
  if (supplied_nominal != nullptr &&
      (supplied_nominal->IsEnum() || supplied_nominal->IsStruct() || options.is_metadata) &&
      fixed_layout != nullptr) {
    TrackCreatedFixedMetadata(fixed_layout, native_metadata_.classes);
    return fixed_layout;
  }
  std::vector<std::uint32_t> references(reference_fields.begin(), reference_fields.end());
  std::ranges::sort(references);
  const auto duplicates = std::ranges::unique(references);
  references.erase(duplicates.begin(), duplicates.end());
  assert(references.empty() || references.back() < field_count);

  auto layout = class_layout_pool_.Create(field_count, std::move(references));
  ClassLayout* result = layout.get();
  // 布局地址可被 GC 或回滚后的新分配复用；编号在本 Isolate 内单调递增。
  result->id_ = ++next_class_layout_id_;
  result->callable_ = options.callable;
  auto* nominal = options.nominal;
  if (nominal == nullptr) {
    nominal = CreateNominalType({
        .kind = options.callable ? NominalKind::Callable : NominalKind::Class,
        .interfaces = std::move(options.interfaces),
        .declaration = {},
    });
  }
  result->nominal_ = nominal;
  result->value_layout_ = InlineLayout(options.value_slots);
  result->storage_ = options.storage;
  result->is_metadata_ = options.is_metadata;
  result->reflection_identity_ = options.reflection_identity;
  result->field_declarations_ = std::move(options.field_declarations);
  const auto declarations = result->field_declarations();
  for (std::size_t index = 0; index < declarations.size(); ++index) {
    const auto field = declarations.subspan(index).front();
    if (field != DeclarationId{}) {
      result->field_indices_.emplace(field, static_cast<std::uint32_t>(index));
    }
  }
  if (options.storage != ClassStorage::Reloadable && nominal->fixed_layout_ == nullptr) {
    // 名义身份由本 Isolate 创建；仅在它的第一个固定布局建立时绑定分配描述。
    nominal->fixed_layout_ = result;
  }
  class_layouts_.push_back(std::move(layout));
  MarkCreatedMetadata(metadata_tracer_, result);
  return result;
}

NominalType* Isolate::CreateNominalType(NominalTypeOptions options) {
  auto identity = nominal_type_pool_.Create(std::move(options));
  auto* result = identity.get();
  nominal_types_.push_back(std::move(identity));
  MarkCreatedMetadata(metadata_tracer_, result);
  return result;
}

const ArrayLayout* Isolate::CreateArrayLayout(ArrayLayout layout) {
  const auto* result = InternLayout(layout, array_layout_index_, array_layouts_);
  TrackCreatedFixedMetadata(result, native_metadata_.arrays);
  return result;
}

const CollectionLayout* Isolate::CreateCollectionLayout(CollectionLayout layout) {
  const auto* result = InternLayout(layout, collection_layout_index_, collection_layouts_);
  TrackCreatedFixedMetadata(result, native_metadata_.collections);
  return result;
}

const TypeSignature* Isolate::CreateTypeSignature(const TypeSignature& signature) {
  const auto hash = absl::HashOf(signature);
  const auto existing =
      type_signature_index_.find(TypeSignatureEntry{.hash = hash, .signature = &signature});
  const TypeSignature* result = nullptr;
  if (existing == type_signature_index_.end()) {
    auto owner = type_signature_pool_.Create(TypeSignature{
        .parameters = TypeSignature::Parameters(
            signature.parameters,
            LayoutBufferAllocator<TypeSignature::Parameter>(layout_buffer_pool_)),
        .result = signature.result,
        .narrowed_parameter = signature.narrowed_parameter,
        .false_narrowed_parameter = signature.false_narrowed_parameter,
        .interned_hash = hash,
    });
    result = owner.get();
    type_signature_index_.insert(TypeSignatureEntry{.hash = hash, .signature = result});
    type_signatures_.push_back(std::move(owner));
  } else {
    result = existing->signature;
  }
  TrackCreatedFixedMetadata(result, native_metadata_.signatures);
  return result;
}

const InterfaceType* Isolate::CreateInterfaceType(DeclarationId declaration) {
  auto type = std::make_unique<InterfaceType>(declaration);
  const auto* result = type.get();
  interface_types_.push_back(std::move(type));
  MarkCreatedMetadata(metadata_tracer_, result);
  return result;
}

const CodeIdentity* Isolate::CreateCodeIdentity() {
  auto identity = std::make_unique<CodeIdentity>();
  const auto* result = identity.get();
  code_identities_.push_back(std::move(identity));
  MarkCreatedMetadata(metadata_tracer_, result);
  return result;
}

LayoutCounts Isolate::PersistentLayoutCounts() const noexcept {
  return {
      .classes = class_layouts_.size(),
      .arrays = array_layouts_.size(),
      .collections = collection_layouts_.size(),
      .signatures = type_signatures_.size(),
      .interfaces = interface_types_.size(),
      .code_identities = code_identities_.size(),
      .nominal_types = nominal_types_.size(),
  };
}

LayoutCounts Isolate::layout_counts() const noexcept {
  auto counts = PersistentLayoutCounts();
  heap_.AccumulateNativeLayouts(counts);
  return counts;
}

}  // namespace vela::runtime
