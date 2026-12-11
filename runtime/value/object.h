#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include <absl/container/flat_hash_map.h>
#include <absl/container/inlined_vector.h>

#include "base/callable.h"
#include "base/declaration.h"
#include "base/inline_layout.h"
#include "base/reactivity.h"
#include "runtime/isolate/layout_buffer_pool.h"
#include "runtime/value/value.h"

namespace vela::runtime {

class Isolate;
template <class T>
class LayoutPool;
class ReactiveList;
class ReactiveListJournal;
class Future;
struct TypeSignature;
struct HeapObject;
struct InstanceStorage;
// Isolate 持有的名义接口身份；不占用可分配类的布局索引。
struct InterfaceType final {
  DeclarationId declaration;
};
// 同一增量会话共享代码身份；函数编号只在该身份内有意义。
struct alignas(void*) CodeIdentity final {};
class ClassLayout;

// 逻辑字段映射到展开后的存储槽；嵌套值借用同一 Isolate 的固定布局。
struct ValueField final {
  std::uint32_t offset{};
  const ClassLayout* layout = nullptr;
  bool nullable = false;
  DeclarationId declaration;
  Reactivity reactivity = Reactivity::None;
};

enum class NominalKind : std::uint8_t { Class, Enum, Callable, Struct, ReactiveRead };
struct NominalTypeOptions final {
  NominalKind kind = NominalKind::Class;
  std::vector<const InterfaceType*> interfaces;
  DeclarationId declaration;
};

// 名义身份独立于布局版本。只有固定存储类型保留可用于分配的 fixed_layout；
// 可重载用户类型的字段与方法布局由发布快照和实际实例分别拥有。
class NominalType final {
 public:
  NominalType(const NominalType&) = delete;
  NominalType& operator=(const NominalType&) = delete;
  NominalType(NominalType&&) = delete;
  NominalType& operator=(NominalType&&) = delete;
  ~NominalType() = default;
  [[nodiscard]] bool IsEnum() const noexcept { return kind_ == NominalKind::Enum; }
  [[nodiscard]] bool IsStruct() const noexcept { return kind_ == NominalKind::Struct; }
  [[nodiscard]] bool IsCallable() const noexcept { return kind_ == NominalKind::Callable; }
  [[nodiscard]] bool IsReactiveRead() const noexcept { return kind_ == NominalKind::ReactiveRead; }
  [[nodiscard]] bool IsImplementing(const InterfaceType& interface) const noexcept;
  [[nodiscard]] bool IsSubtypeOf(const NominalType& target) const noexcept;
  [[nodiscard]] const NominalType* base() const noexcept { return base_; }
  void BindBase(const NominalType& base) noexcept;
  [[nodiscard]] std::span<const InterfaceType* const> interfaces() const noexcept {
    return interfaces_;
  }
  [[nodiscard]] const ClassLayout* fixed_layout() const noexcept { return fixed_layout_; }
  [[nodiscard]] DeclarationId declaration() const noexcept { return declaration_; }

 private:
  friend class Isolate;
  friend class Heap;
  friend class LayoutTransaction;
  friend class LayoutPool<NominalType>;
  explicit NominalType(NominalTypeOptions options);
  NominalKind kind_;
  std::vector<const InterfaceType*> interfaces_;
  ClassLayout* fixed_layout_ = nullptr;
  DeclarationId declaration_;
  const NominalType* base_ = nullptr;
  // Heap 管理的弱实例链；稳定身份覆盖实例寿命，登记无需分配哈希节点。
  InstanceStorage* instances_ = nullptr;
};

enum class ClassStorage : std::uint8_t { Inline, Reloadable, Host, ReactiveComputation };

struct ClassLayoutOptions final {
  std::optional<CallableTarget> callable;
  std::vector<const InterfaceType*> interfaces;
  bool is_metadata = false;
  bool reflection_identity = false;
  NominalType* nominal = nullptr;
  ClassStorage storage = ClassStorage::Inline;
  std::vector<DeclarationId> field_declarations;
  std::vector<InlineSlotKind> value_slots;
};

class ClassLayout final {
 public:
  ClassLayout(const ClassLayout&) = delete;
  ClassLayout& operator=(const ClassLayout&) = delete;
  ClassLayout(ClassLayout&&) = delete;
  ClassLayout& operator=(ClassLayout&&) = delete;
  ~ClassLayout() = default;

  [[nodiscard]] std::uint32_t field_count() const noexcept { return field_count_; }
  [[nodiscard]] std::uint64_t id() const noexcept { return id_; }
  [[nodiscard]] const CallableTarget* callable() const noexcept {
    return callable_ ? &*callable_ : nullptr;
  }
  [[nodiscard]] const NominalType& nominal_type() const noexcept { return *nominal_; }
  [[nodiscard]] NominalType& nominal_type() noexcept { return *nominal_; }
  [[nodiscard]] ClassStorage storage() const noexcept { return storage_; }
  [[nodiscard]] bool IsMetadata() const noexcept { return is_metadata_; }
  [[nodiscard]] bool HasReflectionIdentity() const noexcept { return reflection_identity_; }
  [[nodiscard]] std::optional<std::uint32_t> FieldIndex(DeclarationId field) const noexcept;
  [[nodiscard]] std::span<const DeclarationId> field_declarations() const noexcept {
    return field_declarations_;
  }
  [[nodiscard]] bool IsImplementing(const InterfaceType& interface) const noexcept;
  [[nodiscard]] bool IsEnum() const noexcept { return nominal_->IsEnum(); }
  [[nodiscard]] bool IsStruct() const noexcept { return nominal_->IsStruct(); }
  [[nodiscard]] const InlineLayout& value_layout() const noexcept { return value_layout_; }
  [[nodiscard]] std::span<const ValueField> value_fields() const noexcept { return value_fields_; }
  void BindValueFields(std::vector<ValueField> fields);
  [[nodiscard]] const TypeSignature* callable_type() const noexcept { return callable_type_; }
  void BindCallableType(const TypeSignature& type) noexcept;
  [[nodiscard]] const CodeIdentity* code_identity() const noexcept { return code_identity_; }
  void BindCodeIdentity(const CodeIdentity& identity) noexcept;
  [[nodiscard]] std::span<const std::uint32_t> reference_fields() const noexcept {
    return reference_fields_;
  }

 private:
  friend class Isolate;
  friend class LayoutTransaction;
  friend class Heap;
  friend struct NativeMemoryLayout;
  friend class LayoutPool<ClassLayout>;

  ClassLayout(std::uint32_t field_count, std::vector<std::uint32_t> reference_fields);

  std::uint32_t field_count_;
  std::uint64_t id_ = 0;
  std::vector<std::uint32_t> reference_fields_;
  InlineLayout value_layout_;
  std::vector<ValueField> value_fields_;
  std::optional<CallableTarget> callable_;
  NominalType* nominal_ = nullptr;
  ClassStorage storage_ = ClassStorage::Inline;
  bool is_metadata_ = false;
  bool reflection_identity_ = false;
  std::vector<DeclarationId> field_declarations_;
  absl::flat_hash_map<DeclarationId, std::uint32_t> field_indices_;
  const TypeSignature* callable_type_ = nullptr;
  const CodeIdentity* code_identity_ = nullptr;
  // 版本布局由 GC 程序状态拥有；实例通过此边追踪其扫描描述的生命周期。
  HeapObject* program_owner_ = nullptr;
};

enum class ObjectKind : std::uint8_t {
  Instance,
  Host,
  Array,
  String,
  MutableString,
  Collection,
  Exception,
  Future,
  Completer,
  Timer,
  CancellationToken,
  ByteArray,
  ByteData,
  RegExp,
  RegExpMatch,
  ValueSlots,
  NativeProgram,
  Reflection,
  ReactiveList,
  ReactiveDependencyBlock,
};

struct CollectionLayout;
struct ArrayLayout;

[[nodiscard]] constexpr bool IsLeafObject(ObjectKind kind) noexcept {
  return kind == ObjectKind::String || kind == ObjectKind::MutableString ||
         kind == ObjectKind::ByteArray || kind == ObjectKind::Timer ||
         kind == ObjectKind::CancellationToken || kind == ObjectKind::Host;
}

[[nodiscard]] constexpr bool HasFuturePayload(ObjectKind kind) noexcept {
  return kind == ObjectKind::Future || kind == ObjectKind::Completer;
}

// 尾部存储与头部在同一次分配中；调用者负责容量、对象生命周期及动态长度。
template <class T, class Header>
[[nodiscard]] auto* StorageAfter(Header& header) noexcept {
  using Element = std::conditional_t<std::is_const_v<Header>, const T, T>;
  using Bytes = std::conditional_t<std::is_const_v<Header>, const void, void>;
  static_assert(sizeof(Header) % alignof(T) == 0);
  Bytes* storage = std::span(&header, 1).last(0).data();
  return static_cast<Element*>(storage);
}

struct TypeConstraint final {
  enum class Category : std::uint8_t { Value, Dynamic, Never, ReactiveRead };
  ValueKind kind = ValueKind::Null;
  ObjectKind object_kind = ObjectKind::Instance;
  const NominalType* nominal = nullptr;
  const ArrayLayout* array = nullptr;
  const CollectionLayout* collection = nullptr;
  const InterfaceType* interface = nullptr;
  bool nullable = false;
  bool callable = false;
  Category category = Category::Value;
  const TypeSignature* signature = nullptr;

  [[nodiscard]] bool IsDynamic() const noexcept { return category == Category::Dynamic; }
  [[nodiscard]] bool IsNever() const noexcept { return category == Category::Never; }
  [[nodiscard]] bool IsReactiveRead() const noexcept { return category == Category::ReactiveRead; }
  [[nodiscard]] bool IsSubtypeOf(const TypeConstraint& target) const noexcept;

  bool operator==(const TypeConstraint&) const = default;
  template <typename H>
  friend H AbslHashValue(H hash, const TypeConstraint& type) {
    return H::combine(std::move(hash), type.kind, type.object_kind, type.nominal, type.array,
                      type.collection, type.interface, type.nullable, type.callable, type.category,
                      type.signature);
  }
};

// 结构中的名义类型借用同一个 Isolate 的稳定身份，不借用某一版本的字段布局。
struct TypeSignature final {
  struct Parameter final {
    TypeConstraint type;
    bool optional = false;
    bool rest = false;
    bool operator==(const Parameter&) const = default;
    template <typename H>
    friend H AbslHashValue(H hash, const Parameter& parameter) {
      return H::combine(std::move(hash), parameter.type, parameter.optional, parameter.rest);
    }
  };
  using Parameters = absl::InlinedVector<Parameter, 1, LayoutBufferAllocator<Parameter>>;
  Parameters parameters;
  std::optional<TypeConstraint> result = std::nullopt;
  std::optional<TypeConstraint> narrowed_parameter = std::nullopt;
  std::optional<TypeConstraint> false_narrowed_parameter = std::nullopt;
  // 由 Isolate 在 intern 时写入；缓存不参与签名的结构相等或哈希。
  std::size_t interned_hash = 0;
  [[nodiscard]] std::optional<TypeConstraint> FlattenedResult() const noexcept;
  [[nodiscard]] bool IsSubtypeOf(const TypeSignature& target) const noexcept;
  bool operator==(const TypeSignature& other) const {
    return parameters == other.parameters && result == other.result &&
           narrowed_parameter == other.narrowed_parameter &&
           false_narrowed_parameter == other.false_narrowed_parameter;
  }
  template <typename H>
  friend H AbslHashValue(H hash, const TypeSignature& signature) {
    return H::combine(std::move(hash), signature.parameters, signature.result,
                      signature.narrowed_parameter, signature.false_narrowed_parameter);
  }
};

// layout 由 Isolate 持有，生命周期覆盖所有数组与编译结果。
struct ArrayLayout final {
  TypeConstraint element{.kind = ValueKind::Integer};
  std::uint32_t record_fields = 0;
  const ClassLayout* value_layout = nullptr;

  [[nodiscard]] bool HasTaggedElements() const noexcept {
    if (element.IsNever()) {
      return true;
    }
    if (element.kind == ValueKind::Object || element.kind == ValueKind::String) {
      return element.IsDynamic();
    }
    return element.nullable || element.IsDynamic();
  }

  [[nodiscard]] std::size_t element_size() const noexcept;
  [[nodiscard]] bool HasReferences() const noexcept {
    if (value_layout != nullptr) {
      return value_layout->value_layout().HasReferences();
    }
    return record_fields == 0 && (element.IsDynamic() || element.kind == ValueKind::Object ||
                                  element.kind == ValueKind::String);
  }
  [[nodiscard]] TypeConstraint value_type() const noexcept {
    auto type = element;
    if (type.nominal != nullptr && type.nominal->IsEnum()) {
      type.kind = ValueKind::Object;
    }
    return type;
  }
  bool operator==(const ArrayLayout&) const = default;
  template <typename H>
  friend H AbslHashValue(H hash, const ArrayLayout& layout) {
    return H::combine(std::move(hash), layout.element, layout.record_fields, layout.value_layout);
  }
};

enum class CollectionProjection : std::uint8_t { Keys, Values };

struct CollectionLayout final {
  ArrayLayout keys;
  std::optional<ArrayLayout> values = std::nullopt;
  [[nodiscard]] const ArrayLayout* element_layout(CollectionProjection projection) const noexcept {
    if (projection == CollectionProjection::Keys) {
      return &keys;
    }
    return values ? &*values : nullptr;
  }
  bool operator==(const CollectionLayout&) const = default;
  template <typename H>
  friend H AbslHashValue(H hash, const CollectionLayout& layout) {
    return H::combine(std::move(hash), layout.keys, layout.values);
  }
};

struct HeapObject final {
 private:
  friend class Heap;
  friend class HostIndex;
  friend class ReactiveList;
  friend class ReactiveListJournal;
  friend class ReactiveSources;
  friend class StringObject;
  friend struct GcMarkColor;
  friend struct NativeMemoryLayout;
  friend class InstanceMigration;
  friend void* HostObjectPointer(const HeapObject& object) noexcept;
  friend std::span<std::byte> ObjectFieldStorage(HeapObject& object) noexcept;
  friend std::span<const std::byte> ObjectFieldStorage(const HeapObject& object) noexcept;
  friend std::span<std::byte> InlineObjectFieldStorage(HeapObject& object) noexcept;
  friend std::span<const std::byte> InlineObjectFieldStorage(const HeapObject& object) noexcept;

  ObjectKind kind = ObjectKind::Instance;
  // 低位是标记代数；分代策略复用高位记录老对象和记忆集成员，不扩大对象头。
  std::uint8_t mark_bit = 0;
  std::uint8_t size_class = 0;
  // 零表示没有内联字段；普通实例复用尾部元数据槽，可调用环境保留该槽。
  std::uint8_t inline_field_offset = 0;
  std::uint32_t allocation_size = 0;
  const ClassLayout* layout = nullptr;
  HeapObject* next = nullptr;
  HeapObject* gray_next = nullptr;
  struct StringPosition final {
    std::uint32_t index{};
    std::uint32_t offset = 0;
  };
  // length：String 为 UTF-8 字节数，MutableString 为已用字节数，Array/ValueSlots
  // 为元素数，ByteArray/ByteData 为可见字节数；native callable 的 Instance 为函数编号。
  // 非 callable Instance 和 ReactiveList 保存一基的弱源句柄，零表示尚未登记。
  // Host 保存弱身份索引的稳定键哈希；Collection 的大小存于尾部 CollectionStorage。
  // RegExpMatch 保存整场匹配的起始码点位置。其他 kind 不使用本槽。
  std::uint32_t length = 0;
  // 字符串逻辑长度、内联实例的物理字段数或新构造 Host 的内联载荷字节数。
  // 外部 unique/shared Host 为零，内联 Host 不再重复核算这段载荷的外部预算。
  // Future 记录普通载荷、尾部原生激活或 Completer 视图的存储形态。
  // RegExpMatch 保存整场匹配的结束码点位置。
  std::uint32_t auxiliary_length = 0;
  // kind 区分互斥的元数据；与 Value 一样以对象表示保存，避免 inactive union 读取。
  // 字符串仅在此保存整数位置，GC 不将其视为引用。其他 kind 的原生载荷指针
  // 与类型元数据互斥；普通内联实例不使用两者，将此字节区交给字段存储。
  alignas(const void*) mutable std::array<std::byte, sizeof(const void*)> type_metadata = {};
  void SetTypeMetadata(const void* metadata) noexcept {
    type_metadata = std::bit_cast<decltype(type_metadata)>(metadata);
  }
  [[nodiscard]] const ArrayLayout* array_layout() const noexcept {
    return static_cast<const ArrayLayout*>(std::bit_cast<const void*>(type_metadata));
  }
  [[nodiscard]] const CollectionLayout* collection_layout() const noexcept {
    return static_cast<const CollectionLayout*>(std::bit_cast<const void*>(type_metadata));
  }
  [[nodiscard]] const TypeSignature* future_signature() const noexcept {
    return static_cast<const TypeSignature*>(std::bit_cast<const void*>(type_metadata));
  }
  // native_payload：reloadable Instance 持有 InstanceStorage；native callable 借用
  // NativeProgram 对象；CancellationToken 拥有对应句柄；
  // ValueSlots 拥有 Value 数组；NativeProgram 拥有 NativeProgramState；ByteData 借用
  // 其保根 ByteArray 中的固定字节地址。
  // 其他 kind 不使用。
  // Future、Completer 和 Timer 的内部载荷位于对象头之后；实例字段块与 callable 环境互斥。
  // Heap 按 kind 追踪引用并销毁其拥有的存储。
  void SetNativePayload(void* payload) noexcept { SetTypeMetadata(payload); }
  [[nodiscard]] void* native_payload() const noexcept {
    return std::bit_cast<void*>(type_metadata);
  }
};

static_assert(alignof(HeapObject) >= alignof(Value));

// 调用者已验证宿主种类并保根包装；借用期间只需固定位置的一次指针读取。
[[nodiscard]] inline void* HostObjectPointer(const HeapObject& object) noexcept {
  return object.native_payload();
}

static_assert(sizeof(HeapObject) % alignof(Value) == 0);

}  // namespace vela::runtime
