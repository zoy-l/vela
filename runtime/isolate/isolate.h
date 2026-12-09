#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <iosfwd>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/flat_hash_set.h>

#include "base/declaration.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/external_resources.h"
#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/isolate/layout_pool.h"
#include "runtime/isolate/program_layouts.h"
#include "runtime/library/random.h"
#include "runtime/native/native_class.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_dispatch.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_metadata.h"
#include "runtime/native/native_metadata_marks.h"
#include "runtime/reactivity/context.h"
#include "runtime/value/object.h"

namespace vela::runtime {

struct NativeImage;
class NativeInstance;
class HostData;

enum class NativeRegistrationError : std::uint8_t {
  InvalidName,
  DuplicateName,
  BindingsFrozen,
  InvalidClass,
  InvalidMember,
  UnknownClass,
  TypeMismatch,
};

// 会话内固定的宿主实现与签名；复制快照只共享不可变 NativeFunction 包装。
class NativeBindings final {
 public:
  NativeBindings() = default;

 private:
  friend class Isolate;
  absl::flat_hash_map<std::string, std::shared_ptr<const NativeFunction>> functions_;
  absl::flat_hash_map<std::string, std::shared_ptr<const NativeClass>> classes_;
};

struct LayoutCounts final {
  std::size_t classes = 0;
  std::size_t arrays = 0;
  std::size_t collections = 0;
  std::size_t signatures = 0;
  std::size_t interfaces = 0;
  std::size_t code_identities = 0;
  std::size_t nominal_types = 0;
  bool operator==(const LayoutCounts&) const = default;
};

class Isolate final {
 public:
  explicit Isolate(std::size_t gc_threshold = kDefaultGcThreshold,
                   GcScheduling scheduling = GcScheduling::kAutomatic,
                   GcStrategy strategy = GcStrategy::kIncremental) noexcept;
  explicit Isolate(NativeBindings bindings,
                   std::size_t gc_threshold = kDefaultGcThreshold,
                   GcScheduling scheduling = GcScheduling::kAutomatic,
                   GcStrategy strategy = GcStrategy::kIncremental) noexcept;
  ~Isolate();

  Isolate(Isolate&&) = delete;
  Isolate& operator=(Isolate&&) = delete;
  Isolate(const Isolate&) = delete;
  Isolate& operator=(const Isolate&) = delete;

  [[nodiscard]] Heap& heap() noexcept { return heap_; }
  [[nodiscard]] const Heap& heap() const noexcept { return heap_; }
  [[nodiscard]] LayoutBufferPool& layout_buffers() noexcept { return layout_buffer_pool_; }
  [[nodiscard]] const ArrayLayout& dynamic_array_layout() const noexcept {
    return *dynamic_array_layout_;
  }
  [[nodiscard]] const CollectionLayout& dynamic_map_layout() const noexcept {
    return *dynamic_map_layout_;
  }
  [[nodiscard]] ClassLayout& error_layout() noexcept { return *error_layout_; }
  [[nodiscard]] const ClassLayout& error_layout() const noexcept { return *error_layout_; }
  [[nodiscard]] ClassLayout& date_parts_layout() noexcept { return *date_parts_layout_; }
  [[nodiscard]] const ClassLayout& date_parts_layout() const noexcept {
    return *date_parts_layout_;
  }
  [[nodiscard]] Random& random() noexcept { return random_; }
  [[nodiscard]] FutureScheduler& scheduler() noexcept { return scheduler_; }
  [[nodiscard]] NativeDispatch& native_dispatch() noexcept { return native_dispatch_; }
  [[nodiscard]] NativeControl& native_control() noexcept { return native_control_; }
  [[nodiscard]] ReactiveContext& reactivity() noexcept { return reactivity_; }
  [[nodiscard]] ExternalResources& external_resources() noexcept {
    return scheduler_.external_resources();
  }
  [[nodiscard]] std::vector<ExternalResourceInfo> ReloadBlockers() const;
  // 宿主先停止产生新借用并释放句柄；拒绝时不关闭端点、不丢弃排队任务。
  [[nodiscard]] std::expected<void, std::vector<ExternalResourceInfo>> TryStop();
  [[nodiscard]] std::ostream& output() noexcept;
  void SetOutput(std::ostream& output) noexcept;

  [[nodiscard]] ClassLayout* CreateClassLayout(std::uint32_t field_count,
                                               std::span<const std::uint32_t> reference_fields,
                                               ClassLayoutOptions options = {});
  [[nodiscard]] const ArrayLayout* CreateArrayLayout(ArrayLayout layout);
  [[nodiscard]] const CollectionLayout* CreateCollectionLayout(CollectionLayout layout);
  [[nodiscard]] const TypeSignature* CreateTypeSignature(const TypeSignature& signature);
  [[nodiscard]] const InterfaceType* CreateInterfaceType(DeclarationId declaration = {});
  [[nodiscard]] const CodeIdentity* CreateCodeIdentity();
  [[nodiscard]] NominalType* CreateNominalType(NominalTypeOptions options);
  [[nodiscard]] std::expected<void, NativeRegistrationError> RegisterNative(
      NativeFunction function);
  [[nodiscard]] std::shared_ptr<const NativeFunction> FindNative(std::string_view name) const;
  [[nodiscard]] NativeBindings FreezeBindings();
  [[nodiscard]] std::expected<void, NativeRegistrationError> RegisterNativeModule(
      std::vector<NativeClass> classes);
  [[nodiscard]] const NativeClassBinding* FindNativeClass(std::string_view key) const noexcept;
  [[nodiscard]] LayoutCounts layout_counts() const noexcept;

 private:
  friend class Heap;
  [[nodiscard]] ClassLayout* CreateNativeClassLayout();
  template <class T>
  void TrackCreatedFixedMetadata(const T* value, NativeMetadataMarks& entries);
  friend class LayoutTransaction;
  friend class NativeInstance;
  [[nodiscard]] LayoutCounts PersistentLayoutCounts() const noexcept;
  enum class MetadataProgress : std::uint8_t { Pending, Complete };
  MetadataProgress CollectNativeMetadata();
  void InvalidateNativeMetadataScan() noexcept;
  enum class MetadataStage : std::uint8_t {
    Images,
    Classes,
    Nominals,
    Arrays,
    Collections,
    Signatures,
    Interfaces,
    CodeIdentities,
    Dispatch,
    Heap,
    SweepArrays,
    SweepCollections,
    SweepSignatures,
    SweepClasses,
    SweepNominals,
    SweepInterfaces,
    SweepCodeIdentities,
    Complete,
  };
  void AdvanceMetadataStage() noexcept;
  void TraceNativeImagesStep(NativeMetadataTracer& tracer);
  LayoutBufferPool layout_buffer_pool_;
  NativeMetadataSet native_metadata_{layout_buffer_pool_};
  std::optional<NativeMetadataTracer> metadata_tracer_;
  MetadataStage metadata_stage_ = MetadataStage::Images;
  std::size_t metadata_scan_index_ = 0;
  std::size_t layout_transactions_ = 0;
  std::size_t native_layout_transactions_ = 0;
  bool metadata_collection_pending_ = false;
  std::uint64_t next_class_layout_id_ = 0;
  LayoutPool<ClassLayout> class_layout_pool_;
  LayoutPool<NominalType> nominal_type_pool_;
  LayoutPool<TypeSignature> type_signature_pool_;
  std::vector<LayoutPool<ClassLayout>::Owner> class_layouts_;
  std::vector<LayoutPool<NominalType>::Owner> nominal_types_;
  std::vector<std::unique_ptr<ArrayLayout>> array_layouts_;
  std::vector<std::unique_ptr<CollectionLayout>> collection_layouts_;
  std::vector<LayoutPool<TypeSignature>::Owner> type_signatures_;
  std::vector<std::unique_ptr<InterfaceType>> interface_types_;
  std::vector<std::unique_ptr<CodeIdentity>> code_identities_;
  absl::flat_hash_map<ArrayLayout, const ArrayLayout*> array_layout_index_;
  absl::flat_hash_map<CollectionLayout, const CollectionLayout*> collection_layout_index_;
  struct TypeSignatureEntry final {
    std::size_t hash;
    const TypeSignature* signature;
  };
  struct TypeSignatureHash final {
    std::size_t operator()(TypeSignatureEntry entry) const noexcept { return entry.hash; }
  };
  struct TypeSignatureEqual final {
    bool operator()(TypeSignatureEntry left, TypeSignatureEntry right) const noexcept {
      return left.signature == right.signature || *left.signature == *right.signature;
    }
  };
  absl::flat_hash_set<TypeSignatureEntry, TypeSignatureHash, TypeSignatureEqual>
      type_signature_index_;
  absl::flat_hash_map<std::string, std::shared_ptr<const NativeFunction>> natives_;
  absl::flat_hash_map<std::string, NativeClassBinding> native_classes_;
  bool bindings_frozen_ = false;
  struct NativeImageCache final {
    // 封闭映像的编号不再变化；缓存实例化结果，不保留解析期间按名称建立的索引。
    ProgramLayouts layouts;
    const CodeIdentity* code_identity = nullptr;
    std::weak_ptr<const NativeImage> owner;
    bool static_lifetime = true;
  };
  absl::flat_hash_map<const NativeImage*, NativeImageCache> native_images_;
  decltype(native_images_)::iterator metadata_image_cursor_;
  const ArrayLayout* dynamic_array_layout_;
  const CollectionLayout* dynamic_map_layout_;
  ClassLayout* error_layout_ = nullptr;
  ClassLayout* date_parts_layout_ = nullptr;
  Random random_;
  FutureScheduler scheduler_;
  std::ostream* output_ = nullptr;
  friend class HostData;
  HostData* host_data_ = nullptr;
  ReactiveContext reactivity_{*this};
  Heap heap_;
  NativeControl native_control_{scheduler_.wakeup()};
  NativeDispatch native_dispatch_;
};

}  // namespace vela::runtime
