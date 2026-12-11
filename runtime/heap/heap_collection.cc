#include "runtime/heap/heap.h"
#include "runtime/reflection/reflection_handle.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <type_traits>
#include <utility>

#include <absl/hash/hash.h>

#include "base/execution_status.h"
#include "base/inline_layout.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/gc_work_budget.h"
#include "runtime/heap/instance_storage.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"
#include "vela/types.h"

namespace vela::runtime {
namespace {

constexpr auto kEmpty = std::numeric_limits<std::uint32_t>::max();
constexpr auto kDeleted = kEmpty - 1;
constexpr std::uint32_t kInitialCapacity = 8;
constexpr std::uint32_t kMaximumCapacity = 1U << (std::numeric_limits<std::uint32_t>::digits - 2U);

struct BufferLayout final {
  std::size_t key_bytes = 0;
  std::size_t value_offset = 0;
  std::size_t value_bytes = 0;
  std::size_t hashes_offset = 0;
  std::size_t buckets_offset = 0;
  std::size_t previous_offset = 0;
  std::size_t next_offset = 0;
  std::size_t bytes = 0;
};

BufferLayout LayoutFor(const CollectionLayout& type, std::size_t capacity) noexcept {
  BufferLayout layout;
  layout.key_bytes = capacity * type.keys.element_size();
  layout.value_offset = AlignInline(layout.key_bytes, alignof(Value));
  layout.value_bytes = type.values ? capacity * type.values->element_size() : 0;
  layout.hashes_offset =
      AlignInline(layout.value_offset + layout.value_bytes, alignof(std::size_t));
  layout.buckets_offset = layout.hashes_offset + (capacity * sizeof(std::size_t));
  layout.previous_offset = layout.buckets_offset + (capacity * 2 * sizeof(std::uint32_t));
  layout.next_offset = layout.previous_offset + (capacity * sizeof(std::uint32_t));
  layout.bytes = layout.next_offset + (capacity * sizeof(std::uint32_t));
  return layout;
}

enum class BucketIndex : std::uint8_t { Hash, Integer, FirstIntegerField };

bool HasIntegerFirstField(const NominalType& nominal) noexcept {
  const auto* layout = nominal.fixed_layout();
  if (layout == nullptr || !layout->IsStruct()) {
    return false;
  }
  const auto slots = layout->value_layout().slots();
  // 直接索引读取展开后的第零个存储槽，与 LoadField 和借用结构体查询保持一致。
  return !slots.empty() && slots.front().kind == InlineSlotKind::Integer;
}

BucketIndex InitialIndex(const ArrayLayout& keys) noexcept {
  const auto& element = keys.element;
  if (!keys.HasTaggedElements()) {
    if (element.kind == ValueKind::Integer) {
      return BucketIndex::Integer;
    }
    if (!element.nullable && element.nominal != nullptr && HasIntegerFirstField(*element.nominal)) {
      return BucketIndex::FirstIntegerField;
    }
  }
  return BucketIndex::Hash;
}

struct Table final {
  std::span<std::byte> keys;
  std::span<std::byte> values;
  std::span<std::size_t> hashes;
  std::span<std::uint32_t> buckets;
  std::span<std::uint32_t> previous;
  std::span<std::uint32_t> next;
  // 非空整数键落在桶数组范围内时，可直接用键定位桶。越界插入时重建散列索引。
  BucketIndex index = BucketIndex::Hash;
};

struct CollectionStorage final {
  std::uint64_t mutation = 0;
  std::byte* data = nullptr;
  std::size_t bytes = 0;
  // 视图借用本缓冲区；分配和扩容同时构造，普通读写不再计算分区或元素宽度。
  Table table;
  std::uint32_t capacity = 0;
  std::uint32_t used = 0;
  std::uint32_t size = 0;
  std::uint32_t head = kEmpty;
  std::uint32_t tail = kEmpty;
  // 只保留命中桶号，不借用查询 key。setter 消费一次并验证当前桶中的真实 key；
  // 删除、clear 和重新插入不会让旧提示更新其他条目，扩容随整个存储一起清空提示。
  std::uint32_t read_bucket = kEmpty;
};

template <typename T>
std::span<T> Section(std::span<std::byte> bytes, std::size_t offset, std::size_t count) noexcept {
  void* data = bytes.subspan(offset, count * sizeof(T)).data();
  return {static_cast<T*>(data), count};
}

Table View(std::span<std::byte> bytes, const BufferLayout& layout, std::size_t capacity) noexcept {
  return {
      .keys = bytes.first(layout.key_bytes),
      .values = bytes.subspan(layout.value_offset, layout.value_bytes),
      .hashes = Section<std::size_t>(bytes, layout.hashes_offset, capacity),
      .buckets = Section<std::uint32_t>(bytes, layout.buckets_offset, capacity * 2),
      .previous = Section<std::uint32_t>(bytes, layout.previous_offset, capacity),
      .next = Section<std::uint32_t>(bytes, layout.next_offset, capacity),
  };
}

template <class H>
H CombineKey(H hash, std::int64_t integer) noexcept {
  return H::combine(std::move(hash), integer);
}

template <class H>
H CombineKey(H hash, StringObject* string) noexcept {
  return H::combine(std::move(hash), ValueKind::String, string->value());
}

template <class H>
H CombineKey(H hash, double number) noexcept {
  auto canonical = number;
  if (number == 0.0) {
    canonical = 0.0;
  } else if (std::isnan(number)) {
    canonical = std::numeric_limits<double>::quiet_NaN();
  }
  return H::combine(std::move(hash), ValueKind::Double, std::bit_cast<std::uint64_t>(canonical));
}

template <class H>
H CombineScalarKey(H hash, Value value) noexcept {
  switch (value.kind()) {
    case ValueKind::Null:
      return H::combine(std::move(hash), value.kind());
    case ValueKind::Boolean:
      return H::combine(std::move(hash), value.kind(), value.AsBoolean());
    case ValueKind::Integer:
      // 整数直接作为哈希输入；相等判断仍区分所有标签，其他标量保留类型域。
      return CombineKey(std::move(hash), value.AsInteger());
    case ValueKind::Double:
      return CombineKey(std::move(hash), value.AsDouble());
    case ValueKind::String:
      return CombineKey(std::move(hash), value.AsString());
    case ValueKind::Object:
      std::unreachable();
  }
  std::unreachable();
}

struct IdentityKey final {
  HeapObject* object;

  template <class H>
  friend H AbslHashValue(H hash, IdentityKey key) noexcept {
    return H::combine(std::move(hash), std::bit_cast<std::uintptr_t>(key.object));
  }
};

const ClassLayout* FindValueKeyLayout(const HeapObject& object) noexcept {
  const auto* layout = Heap::ClassOf(object);
  return layout != nullptr &&
                 (layout->HasReflectionIdentity() || layout->IsEnum() || layout->IsStruct())
             ? layout
             : nullptr;
}

template <class Action>
auto WithObjectKey(HeapObject* key, const Action& action) noexcept {
  return FindValueKeyLayout(*key) == nullptr ? action(IdentityKey{.object = key})
                                             : action(Value::Object(key));
}

template <class H>
H CombineObjectKey(H hash, HeapObject& object) noexcept;

template <class H>
H CombineKey(H hash, Value value) noexcept {
  return value.IsObject() ? CombineObjectKey(std::move(hash), *value.AsObject())
                          : CombineScalarKey(std::move(hash), value);
}

template <class H>
H CombineFirstStructField(H hash, const NominalType& nominal, std::int64_t integer) noexcept {
  const auto seed = std::bit_cast<std::uintptr_t>(&nominal) ^ std::bit_cast<std::uint64_t>(integer);
  return H::combine(std::move(hash), seed);
}

template <class H>
H CombineFirstStructField(H hash, const NominalType& nominal, Value value) noexcept {
  return value.IsInteger() ? CombineFirstStructField(std::move(hash), nominal, value.AsInteger())
                           : CombineKey(H::combine(std::move(hash), &nominal), value);
}

template <class H, class Read>
H CombineStructFields(H hash, const NominalType& nominal, std::size_t count, Read read) noexcept {
  if (count == 0) {
    return H::combine(std::move(hash), &nominal);
  }
  hash = CombineFirstStructField(std::move(hash), nominal, read(0));
  for (std::size_t field = 1; field < count; ++field) {
    hash = CombineKey(std::move(hash), read(field));
  }
  return hash;
}

template <class H>
H CombineObjectKey(H hash, HeapObject& object) noexcept {
  const auto* layout = FindValueKeyLayout(object);
  if (layout == nullptr) {
    return AbslHashValue(std::move(hash), IdentityKey{.object = &object});
  }
  if (layout->HasReflectionIdentity()) {
    return H::combine(std::move(hash), HashReflectionIdentity(object));
  }
  if (layout->IsEnum()) {
    return H::combine(std::move(hash), &layout->nominal_type(), EnumOrdinal(object));
  }
  const auto count = layout->field_count();
  const auto storage = ObjectFieldStorage(std::as_const(object));
  return CombineStructFields(
      std::move(hash), layout->nominal_type(), count, [&](std::size_t field) {
        return FieldStorage::Load(storage, count, static_cast<std::uint32_t>(field));
      });
}

struct Slot final {
  std::uint32_t bucket = kEmpty;
  std::uint32_t entry = kEmpty;
  bool found = false;
};

Slot IntegerSlot(const Table& table, std::int64_t key) noexcept {
  if (key < 0 || std::cmp_greater_equal(key, table.buckets.size())) {
    return {};
  }
  const auto bucket = static_cast<std::uint32_t>(key);
  const auto entry = table.buckets[bucket];
  return {.bucket = bucket, .entry = entry, .found = entry != kEmpty};
}

std::uint32_t EmptyHashBucket(const Table& table, std::size_t hash) noexcept {
  const auto mask = static_cast<std::uint32_t>(table.buckets.size() - 1);
  auto bucket = static_cast<std::uint32_t>(hash) & mask;
  while (table.buckets[bucket] != kEmpty) {
    bucket = (bucket + 1) & mask;
  }
  return bucket;
}

template <class Fields = std::span<const Value>>
struct BorrowedStructKey final {
  const NominalType* nominal;
  Fields fields;

  [[nodiscard]] Value FieldValue(std::size_t index) const noexcept {
    if constexpr (std::is_same_v<typename Fields::value_type, Value>) {
      return fields[index];
    } else {
      return Value::Integer(fields[index]);
    }
  }

  template <class H>
  friend H AbslHashValue(H hash, BorrowedStructKey key) noexcept {
    return CombineStructFields(std::move(hash), *key.nominal, key.fields.size(),
                               [&](std::size_t field) { return key.fields[field]; });
  }
};

template <class Key>
struct CollectionHashKey final {
  Key value;

  template <class H>
  friend H AbslHashValue(H hash, CollectionHashKey key) noexcept {
    return CombineKey(std::move(hash), key.value);
  }
};

template <class Key>
std::size_t HashKey(Key value) noexcept {
  return absl::HashOf(CollectionHashKey{.value = value});
}

std::size_t HashKey(IdentityKey key) noexcept {
  return absl::HashOf(key);
}

template <class Fields>
std::size_t HashKey(BorrowedStructKey<Fields> key) noexcept {
  return absl::HashOf(key);
}

template <class Key>
std::size_t IndexHash(const HeapObject& object, Key key) noexcept {
  const auto& table = StorageAfter<CollectionStorage>(object)->table;
  return table.index == BucketIndex::Hash ? HashKey(key) : 0;
}

std::size_t StoredKeyHash(const Table& table, std::uint32_t entry, Value key) noexcept {
  return table.index == BucketIndex::Hash ? table.hashes[entry] : HashKey(key);
}

template <class Fields>
bool IsSameStructFields(const HeapObject& stored, BorrowedStructKey<Fields> searched) noexcept {
  const auto* layout = Heap::ClassOf(stored);
  if (layout == nullptr || &layout->nominal_type() != searched.nominal ||
      layout->field_count() != searched.fields.size()) {
    return false;
  }
  const auto count = static_cast<std::uint32_t>(searched.fields.size());
  const auto storage = ObjectFieldStorage(stored);
  if constexpr (std::is_same_v<typename Fields::value_type, std::int64_t>) {
    if (layout->storage() == ClassStorage::Inline) {
      const auto searched_bytes = std::as_bytes(searched.fields);
      const auto kinds = storage.subspan(FieldStorage::KindOffset(count, 0), count);
      if (std::ranges::all_of(kinds, [](std::byte kind) {
            return kind == static_cast<std::byte>(ValueKind::Integer);
          })) {
        return std::memcmp(storage.data(), searched_bytes.data(), searched_bytes.size()) == 0;
      }
    }
  }
  for (std::uint32_t field = 0; field < count; ++field) {
    if (!IsSameValueZero(searched.FieldValue(field), FieldStorage::Load(storage, count, field))) {
      return false;
    }
  }
  return true;
}

template <class Fields>
bool IsSameCollectionKey(const HeapObject* stored, BorrowedStructKey<Fields> searched) noexcept {
  return stored != nullptr && IsSameStructFields(*stored, searched);
}

bool IsSameCollectionKey(Value stored, BorrowedStructKey<> searched) noexcept {
  return stored.IsObject() && IsSameCollectionKey(stored.AsObject(), searched);
}

template <class Predicate>
Slot FindSlot(const Table& table, std::size_t hash, const Predicate& same_key) noexcept {
  const auto mask = static_cast<std::uint32_t>(table.buckets.size() - 1);
  auto bucket = static_cast<std::uint32_t>(hash) & mask;
  auto deleted = kEmpty;
  // 已使用项不超过 entry capacity，桶数为其两倍，因此探测必然遇到空桶。
  while (true) {
    const auto entry = table.buckets[bucket];
    if (entry == kEmpty) {
      return {.bucket = deleted == kEmpty ? bucket : deleted, .entry = kEmpty, .found = false};
    }
    if (entry == kDeleted) {
      if (deleted == kEmpty) {
        deleted = bucket;
      }
    } else if (table.hashes[entry] == hash && same_key(entry)) {
      return {.bucket = bucket, .entry = entry, .found = true};
    }
    bucket = (bucket + 1) & mask;
  }
}

template <class T>
bool IsSameCollectionKey(T left, T right) noexcept {
  if constexpr (std::is_same_v<T, Value>) {
    return IsSameValueZero(left, right);
  } else if constexpr (std::is_same_v<T, double>) {
    return left == right || (std::isnan(left) && std::isnan(right));
  } else if constexpr (std::is_pointer_v<T>) {
    if (left == nullptr || right == nullptr) {
      return left == right;
    }
    if constexpr (std::is_same_v<T, StringObject*>) {
      return IsEqualString(*left, *right);
    } else {
      return IsSameValueZero(Value::Object(left), Value::Object(right));
    }
  } else {
    return left == right;
  }
}

bool IsSameCollectionKey(Value stored, std::int64_t searched) noexcept {
  return stored.IsInteger() && stored.AsInteger() == searched;
}

bool IsSameCollectionKey(Value stored, double searched) noexcept {
  return stored.IsDouble() && IsSameCollectionKey(stored.AsDouble(), searched);
}

bool IsSameCollectionKey(Value stored, StringObject* searched) noexcept {
  return stored.IsString() && IsEqualString(*stored.AsString(), *searched);
}

template <class Key>
Slot StructFieldSlot(const Table& table, Value first, Key key) noexcept {
  if (!first.IsInteger()) {
    return {};
  }
  const auto slot = IntegerSlot(table, first.AsInteger());
  if (slot.found) {
    const auto keys = ElementSlots<HeapObject*>(std::span<const std::byte>(table.keys));
    if (!IsSameCollectionKey(keys[slot.entry], key)) {
      return {};
    }
  }
  return slot;
}

Slot FindSlot(const Table& table,
              const CollectionLayout& layout,
              Value key,
              std::size_t hash) noexcept {
  if (table.index == BucketIndex::Integer) {
    return IntegerSlot(table, key.AsInteger());
  }
  if (table.index == BucketIndex::FirstIntegerField) {
    auto* object = key.AsObject();
    return Heap::ClassOf(*object)->field_count() == 0
               ? Slot{}
               : StructFieldSlot(table, Heap::LoadField(*object, 0), object);
  }
  const std::span<const std::byte> key_bytes = table.keys;
  return VisitElementStorage(layout.keys, key_bytes, [&]<class T>(std::span<const T> keys) {
    const auto target = ElementValue<T>(key);
    return FindSlot(table, hash,
                    [&](std::uint32_t entry) { return IsSameCollectionKey(keys[entry], target); });
  });
}

template <class Fields>
Slot FindNominalStructSlot(const Table& table,
                           BorrowedStructKey<Fields> key,
                           std::size_t hash) noexcept {
  if (table.index == BucketIndex::FirstIntegerField) {
    return key.fields.empty() ? Slot{} : StructFieldSlot(table, key.FieldValue(0), key);
  }
  const auto keys = ElementSlots<HeapObject*>(std::span<const std::byte>(table.keys));
  return FindSlot(table, hash,
                  [&](std::uint32_t entry) { return IsSameCollectionKey(keys[entry], key); });
}

template <class Fields>
  requires std::is_same_v<typename Fields::value_type, std::int64_t>
Slot FindSlot(const Table& table,
              const CollectionLayout& /*layout*/,
              BorrowedStructKey<Fields> key,
              std::size_t hash) noexcept {
  return FindNominalStructSlot(table, key, hash);
}

Slot FindSlot(const Table& table,
              const CollectionLayout& layout,
              BorrowedStructKey<> key,
              std::size_t hash) noexcept {
  const std::span<const std::byte> key_bytes = table.keys;
  if (layout.keys.HasTaggedElements()) {
    const auto keys = ElementSlots<Value>(key_bytes);
    return FindSlot(table, hash,
                    [&](std::uint32_t entry) { return IsSameCollectionKey(keys[entry], key); });
  }
  if (layout.keys.element.nominal == key.nominal) {
    return FindNominalStructSlot(table, key, hash);
  }
  const auto keys = ElementSlots<HeapObject*>(key_bytes);
  return FindSlot(table, hash,
                  [&](std::uint32_t entry) { return IsSameCollectionKey(keys[entry], key); });
}

Slot FindSlot(const Table& table,
              const CollectionLayout& layout,
              IdentityKey key,
              std::size_t hash) noexcept {
  const std::span<const std::byte> bytes = table.keys;
  if (layout.keys.HasTaggedElements()) {
    const auto keys = ElementSlots<Value>(bytes);
    return FindSlot(table, hash, [&](std::uint32_t entry) {
      return keys[entry].AsObjectOrNull() == key.object;
    });
  }
  const auto keys = ElementSlots<HeapObject*>(bytes);
  return FindSlot(table, hash, [&](std::uint32_t entry) { return keys[entry] == key.object; });
}

template <class Key>
Slot FindSlot(const Table& table,
              const CollectionLayout& layout,
              Key key,
              std::size_t hash) noexcept {
  static_assert(std::is_same_v<Key, std::int64_t> || std::is_same_v<Key, double> ||
                std::is_same_v<Key, StringObject*>);
  if constexpr (std::is_same_v<Key, std::int64_t>) {
    if (table.index == BucketIndex::Integer) {
      return IntegerSlot(table, key);
    }
  }
  const std::span<const std::byte> key_bytes = table.keys;
  // Typed IR 的非空整数/字符串键只可能进入对应的标量表示或 tagged 表示。
  // 保留查询类型直到探测阶段；可空和 dynamic 集合仍检查实际存储标签。
  if (layout.keys.HasTaggedElements()) {
    const auto keys = ElementSlots<Value>(key_bytes);
    return FindSlot(table, hash,
                    [&](std::uint32_t entry) { return IsSameCollectionKey(keys[entry], key); });
  }
  const auto keys = ElementSlots<Key>(key_bytes);
  return FindSlot(table, hash,
                  [&](std::uint32_t entry) { return IsSameCollectionKey(keys[entry], key); });
}

struct CollectionLookup final {
  // 查找本身不分配；仅由本次 Get/Remove 借用，不能跨扩容或 GC 保留。
  const Table* table = nullptr;
  Slot slot;
};

template <class Key>
Heap::MapLookup ProbeInsertion(const HeapObject& object,
                               const CollectionLayout& layout,
                               Key key,
                               std::size_t hash) noexcept {
  const auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto slot = storage.capacity == 0 ? Slot{} : FindSlot(storage.table, layout, key, hash);
  return {.hash = hash, .bucket = slot.bucket, .entry = slot.entry, .integer_value = nullptr};
}

template <class Key>
CollectionLookup FindTypedEntry(const HeapObject& object,
                                const CollectionLayout& layout,
                                Key key) noexcept {
  const auto& storage = *StorageAfter<CollectionStorage>(object);
  if (storage.size == 0) {
    return {};
  }
  const auto& table = storage.table;
  return {.table = &table, .slot = FindSlot(table, layout, key, IndexHash(object, key))};
}

std::expected<CollectionLookup, ExecutionStatus> FindEntry(const HeapObject& object,
                                                           Value key) noexcept {
  const auto* layout = Heap::CollectionTypeOf(object);
  if (layout == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (!Heap::IsValueOfType(key, layout->keys.element)) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return FindTypedEntry(object, *layout, key);
}

Value ReadMapEntry(const CollectionLayout& layout, const CollectionLookup& entry) noexcept {
  const auto& values = layout.values;
  if (!values) {
    std::unreachable();
  }
  const auto& slot = entry.slot;
  return slot.found ? LoadElementStorage(*values, entry.table->values, slot.entry) : Value::Null();
}

template <class Key>
Value LoadTypedMapValue(HeapObject& object, const CollectionLayout& layout, Key key) noexcept {
  const auto entry = FindTypedEntry(object, layout, key);
  StorageAfter<CollectionStorage>(object)->read_bucket =
      entry.slot.found ? entry.slot.bucket : kEmpty;
  return ReadMapEntry(layout, entry);
}

void LinkTail(CollectionStorage& storage, const Table& table, std::uint32_t entry) noexcept {
  table.previous[entry] = storage.tail;
  table.next[entry] = kEmpty;
  if (storage.tail != kEmpty) {
    table.next[storage.tail] = entry;
  } else {
    storage.head = entry;
  }
  storage.tail = entry;
}

std::uint32_t AppendEntry(CollectionStorage& storage, std::uint32_t bucket) noexcept {
  const auto entry = storage.used++;
  const auto& table = storage.table;
  table.buckets[bucket] = entry;
  LinkTail(storage, table, entry);
  ++storage.size;
  ++storage.mutation;
  return entry;
}

std::optional<Insertion> WriteIndexedInteger(CollectionStorage& storage,
                                             std::int64_t key,
                                             std::optional<std::int64_t> value) noexcept {
  const auto& table = storage.table;
  if (table.index != BucketIndex::Integer) {
    return std::nullopt;
  }
  const auto slot = IntegerSlot(table, key);
  if (slot.bucket == kEmpty) {
    return std::nullopt;
  }
  auto entry = slot.entry;
  const bool inserted = !slot.found;
  if (inserted) {
    if (storage.used == storage.capacity) {
      return std::nullopt;
    }
    entry = AppendEntry(storage, slot.bucket);
    ElementSlots<std::int64_t>(table.keys)[entry] = key;
  }
  if (value) {
    ElementSlots<std::int64_t>(table.values)[entry] = *value;
  }
  return inserted ? Insertion::Inserted : Insertion::Existing;
}

void CopyOrderedElements(const CollectionStorage& storage,
                         const ArrayLayout& layout,
                         std::span<const std::byte> source,
                         std::span<std::byte> target) noexcept {
  // 条目只向物理尾部追加，活跃链的索引严格递增；首尾覆盖 size 项即为连续区间。
  const auto stride = layout.element_size();
  if (storage.tail - storage.head + 1 == storage.size) {
    std::memmove(target.data(), source.subspan(storage.head * stride).data(), target.size());
  } else if (layout.value_layout != nullptr || layout.record_fields != 0) {
    std::size_t offset = 0;
    for (auto entry = storage.head; entry != kEmpty; entry = storage.table.next[entry]) {
      std::memmove(target.subspan(offset).data(), source.subspan(entry * stride).data(), stride);
      offset += stride;
    }
  } else {
    VisitElementStorage(layout, source, [&]<class T>(std::span<const T> elements) {
      const auto output = ElementSlots<T>(target);
      std::uint32_t index = 0;
      for (auto entry = storage.head; entry != kEmpty; entry = storage.table.next[entry]) {
        output[index++] = elements[entry];
      }
    });
  }
}

bool HasBoxedWordFields(const ArrayLayout& source, const ArrayLayout& target) noexcept {
  if (source.value_layout != nullptr || target.value_layout == nullptr || target.element.nullable ||
      source.element != target.element) {
    return false;
  }
  const auto slots = target.value_layout->value_layout().slots();
  return !slots.empty() && std::ranges::all_of(slots, [](const InlineLayout::Slot& slot) {
    return slot.kind == InlineSlotKind::Integer || slot.kind == InlineSlotKind::Double;
  });
}

}  // namespace

HeapObject* Heap::AllocateCollection(const CollectionLayout& layout,
                                     std::uint32_t capacity) noexcept {
  if (capacity > kMaximumCapacity) {
    return nullptr;
  }
  const auto buffer = LayoutFor(layout, kInitialCapacity);
  const auto header = sizeof(HeapObject) + sizeof(CollectionStorage);
  const auto inline_bytes = buffer.bytes <= kSizeClasses.back() - header ? buffer.bytes : 0;
  auto* collection =
      AllocateObject(ObjectKind::Collection, header + inline_bytes, [&](HeapObject& object) {
        object.SetTypeMetadata(&layout);
        auto& storage = *std::construct_at(StorageAfter<CollectionStorage>(object));
        if (inline_bytes != 0) {
          storage.data = StorageAfter<std::byte>(storage);
          storage.bytes = inline_bytes;
          storage.capacity = kInitialCapacity;
          storage.table = View({storage.data, inline_bytes}, buffer, kInitialCapacity);
          storage.table.index = InitialIndex(layout.keys);
          std::ranges::fill(storage.table.buckets, kEmpty);
        }
      });
  if (collection != nullptr && capacity > kInitialCapacity) {
    const auto owner = Value::Object(collection);
    const RootRange root(*this, &owner, 1, std::nullopt);
    if (!ResizeCollection(*collection, std::bit_ceil(capacity))) {
      return nullptr;
    }
  }
  return collection;
}

std::expected<void, ExecutionStatus> Heap::ResizeCollection(HeapObject& object,
                                                            std::uint32_t capacity) noexcept {
  auto& current = *StorageAfter<CollectionStorage>(object);
  const auto& layout = *object.collection_layout();
  const auto buffer = LayoutFor(layout, capacity);
  const auto bytes = buffer.bytes;
  auto* memory = current.data;
  if (capacity != current.capacity) {
    MaybeCollect(bytes);
    const auto replaced = current.data == StorageAfter<std::byte>(current) ? 0 : current.bytes;
    memory = static_cast<std::byte*>(AllocateExternal(bytes, replaced));
    if (memory == nullptr) {
      return std::unexpected(ExecutionStatus::OutOfMemory);
    }
  }
  CollectionStorage replacement{
      .mutation = current.mutation,
      .data = memory,
      .bytes = bytes,
      .table = View({memory, bytes}, buffer, capacity),
      .capacity = capacity,
  };
  auto& target = replacement.table;
  target.index = current.capacity == 0 ? InitialIndex(layout.keys) : current.table.index;
  if (current.size != 0) {
    const auto& source = current.table;
    CopyOrderedElements(current, layout.keys, source.keys,
                        target.keys.first(current.size * layout.keys.element_size()));
    if (layout.values) {
      CopyOrderedElements(current, *layout.values, source.values,
                          target.values.first(current.size * layout.values->element_size()));
    }
  }
  std::ranges::fill(target.buckets, kEmpty);
  if (current.size != 0) {
    const auto& source = current.table;
    for (auto entry = current.head; entry != kEmpty;) {
      // 原地压实时目标索引不大于源索引；先保存后继，避免 LinkTail 覆盖当前链接。
      const auto following = source.next[entry];
      const auto next = replacement.used++;
      std::uint32_t bucket = 0;
      if (target.index == BucketIndex::Integer) {
        bucket = static_cast<std::uint32_t>(ElementSlots<std::int64_t>(target.keys)[next]);
      } else {
        const auto hash = source.hashes[entry];
        target.hashes[next] = hash;
        bucket = target.index == BucketIndex::Hash ? EmptyHashBucket(target, hash)
                                                   : static_cast<std::uint32_t>(hash);
      }
      target.buckets[bucket] = next;
      LinkTail(replacement, target, next);
      ++replacement.size;
      entry = following;
    }
  }
  if (memory != current.data && current.data != StorageAfter<std::byte>(current)) {
    ReleaseExternalStorage(current.data, current.bytes);
  }
  current = replacement;
  return {};
}

std::expected<Insertion, ExecutionStatus> Heap::InsertCollection(HeapObject& object,
                                                                 Value key,
                                                                 Value value) noexcept {
  if (object.kind != ObjectKind::Collection) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& layout = *object.collection_layout();
  if (!IsValueOfType(key, layout.keys.element) ||
      (layout.values && !IsValueOfType(value, layout.values->element))) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return InsertCollectionHashed(object, key, IndexHash(object, key), value);
}

std::expected<Insertion, ExecutionStatus> Heap::InsertSetKey(HeapObject& object,
                                                             Value key) noexcept {
  return InsertCollectionHashed(object, key, IndexHash(object, key), Value::Null());
}

std::expected<Insertion, ExecutionStatus> Heap::InsertSetKey(HeapObject& object,
                                                             std::int64_t key) noexcept {
  if (const auto indexed =
          WriteIndexedInteger(*StorageAfter<CollectionStorage>(object), key, std::nullopt)) {
    return *indexed;
  }
  return InsertTypedSetKey(object, key, Value::Integer(key));
}

std::expected<Insertion, ExecutionStatus> Heap::InsertSetKey(HeapObject& object,
                                                             StringObject* key) noexcept {
  return InsertTypedSetKey(object, key, Value::String(key));
}

std::expected<Insertion, ExecutionStatus> Heap::InsertSetKey(HeapObject& object,
                                                             HeapObject* key) noexcept {
  return WithObjectKey(
      key, [&](auto typed) { return InsertTypedSetKey(object, typed, Value::Object(key)); });
}

template <class Key>
std::expected<Insertion, ExecutionStatus> Heap::InsertTypedSetKey(HeapObject& object,
                                                                  Key key,
                                                                  Value stored) noexcept {
  return InsertCollectionLocated(
      object, stored, Value::Null(),
      ProbeInsertion(object, *object.collection_layout(), key, IndexHash(object, key)));
}

std::expected<void, ExecutionStatus> Heap::StoreMapValue(HeapObject& object,
                                                         Value key,
                                                         Value value) noexcept {
  auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto& layout = *object.collection_layout();
  const auto& values = layout.values;
  if (key.IsInteger() && value.IsInteger() && values && !values->HasTaggedElements() &&
      WriteIndexedInteger(storage, key.AsInteger(), value.AsInteger())) {
    return {};
  }
  return StoreTypedMapValue(object, key, value);
}

std::expected<void, ExecutionStatus> Heap::StoreMapValue(HeapObject& object,
                                                         double key,
                                                         Value value) noexcept {
  const auto& layout = *object.collection_layout();
  if (layout.keys.element.kind != ValueKind::Double || layout.keys.HasTaggedElements()) {
    return StoreMapValue(object, Value::Double(key), value);
  }
  return StoreTypedMapValue(object, key, value);
}

template <class Key>
std::expected<void, ExecutionStatus> Heap::StoreTypedMapValue(HeapObject& object,
                                                              Key key,
                                                              Value value) noexcept {
  auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto& layout = *object.collection_layout();
  const auto bucket = std::exchange(storage.read_bucket, kEmpty);
  const auto& table = storage.table;
  if (bucket != kEmpty) {
    const auto entry = table.buckets[bucket];
    const auto same_key = [&] {
      if constexpr (std::is_same_v<Key, double>) {
        return IsSameCollectionKey(ElementSlots<double>(table.keys)[entry], key);
      } else {
        return IsSameCollectionKey(LoadElementStorage(layout.keys, table.keys, entry), key);
      }
    };
    if (entry < storage.used && same_key()) {
      StoreCollectionEntry(object, entry, value);
      return {};
    }
  }
  const auto hash = IndexHash(object, key);
  const auto lookup = ProbeInsertion(object, layout, key, hash);
  const auto stored = [&] {
    if constexpr (std::is_same_v<Key, double>) {
      return Value::Double(key);
    } else {
      return key;
    }
  }();
  return InsertCollectionLocated(object, stored, value, lookup).transform([](auto) {});
}

Value Heap::LoadMapValue(HeapObject& object, Value key) noexcept {
  return LoadTypedMapValue(object, *object.collection_layout(), key);
}

Value Heap::LoadMapValue(HeapObject& object, std::int64_t key) noexcept {
  return LoadTypedMapValue(object, *object.collection_layout(), key);
}

Value Heap::LoadMapValue(HeapObject& object, double key) noexcept {
  return LoadTypedMapValue(object, *object.collection_layout(), key);
}

Value Heap::LoadMapValue(HeapObject& object, StringObject* key) noexcept {
  return LoadTypedMapValue(object, *object.collection_layout(), key);
}

Value Heap::LoadMapValue(HeapObject& object,
                         const ClassLayout& type,
                         std::span<const Value> fields) noexcept {
  return LoadTypedMapValue(object, *object.collection_layout(),
                           BorrowedStructKey{.nominal = &type.nominal_type(), .fields = fields});
}

Value Heap::ResolveStringMapValue(HeapObject& object,
                                  StringObject* key,
                                  MapLookup& lookup) noexcept {
  const auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto& layout = *object.collection_layout();
  const auto& table = storage.table;
  const auto hash = HashKey(Value::String(key));
  const auto slot = storage.capacity == 0 ? Slot{} : FindSlot(table, layout, key, hash);
  const auto& value_layout = layout.values;
  if (!value_layout) {
    std::unreachable();
  }
  const auto& values = *value_layout;
  auto* integer =
      slot.found && !values.HasTaggedElements() && values.element.kind == ValueKind::Integer
          ? &ElementSlots<std::int64_t>(table.values)[slot.entry]
          : nullptr;
  lookup = {.hash = hash, .bucket = slot.bucket, .entry = slot.entry, .integer_value = integer};
  return ReadMapEntry(layout, {.table = &table, .slot = slot});
}

std::expected<void, ExecutionStatus> Heap::StoreMapValue(HeapObject& object,
                                                         Value key,
                                                         Value value,
                                                         MapLookup lookup) noexcept {
  return InsertCollectionLocated(object, key, value, lookup).transform([](auto) {});
}

void Heap::StoreCollectionEntry(HeapObject& object, std::uint32_t entry, Value value) noexcept {
  const auto& layout = *object.collection_layout();
  const auto& values = layout.values;
  if (!values) {
    std::unreachable();
  }
  StoreElementStorage(*values, StorageAfter<CollectionStorage>(object)->table.values, entry, value);
  if (value.IsReference()) {
    WriteBarrier(object, value);
  }
}

std::expected<Insertion, ExecutionStatus> Heap::InsertCollectionHashed(HeapObject& object,
                                                                       Value key,
                                                                       std::size_t hash,
                                                                       Value value) noexcept {
  return InsertCollectionLocated(object, key, value,
                                 ProbeInsertion(object, *object.collection_layout(), key, hash));
}

std::expected<Insertion, ExecutionStatus> Heap::InsertCollectionLocated(HeapObject& object,
                                                                        Value key,
                                                                        Value value,
                                                                        MapLookup lookup) noexcept {
  const auto& layout = *object.collection_layout();
  auto& storage = *StorageAfter<CollectionStorage>(object);
  auto& table = storage.table;
  auto hash = lookup.hash;
  Slot slot{.bucket = lookup.bucket, .entry = lookup.entry, .found = lookup.entry != kEmpty};
  if (slot.found) {
    if (layout.values) {
      StoreCollectionEntry(object, slot.entry, value);
    }
    return Insertion::Existing;
  }
  if (storage.used == storage.capacity) {
    auto capacity = storage.capacity;
    if (capacity == 0) {
      capacity = kInitialCapacity;
    } else if (storage.size > capacity / 2) {
      if (capacity >= kMaximumCapacity) {
        return std::unexpected(ExecutionStatus::OutOfMemory);
      }
      capacity *= 2;
    }
    const auto grown = ResizeCollection(object, capacity);
    if (!grown) {
      return std::unexpected(grown.error());
    }
    slot = FindSlot(table, layout, key, hash);
  }
  if (slot.bucket == kEmpty) {
    // 直接索引期间不计算哈希，首次越界插入时按活动键重建；条目和顺序保持稳定。
    table.index = BucketIndex::Hash;
    storage.read_bucket = kEmpty;
    std::ranges::fill(table.buckets, kEmpty);
    for (auto entry = storage.head; entry != kEmpty; entry = table.next[entry]) {
      const auto stored_hash = HashKey(LoadElementStorage(layout.keys, table.keys, entry));
      table.hashes[entry] = stored_hash;
      table.buckets[EmptyHashBucket(table, stored_hash)] = entry;
    }
    hash = HashKey(key);
    slot.bucket = EmptyHashBucket(table, hash);
  }
  const auto entry = AppendEntry(storage, slot.bucket);
  StoreElementStorage(layout.keys, table.keys, entry, key);
  if (layout.values) {
    StoreElementStorage(*layout.values, table.values, entry, value);
  }
  if (table.index != BucketIndex::Integer) {
    table.hashes[entry] = table.index == BucketIndex::Hash ? hash : slot.bucket;
  }
  if (key.IsReference()) {
    WriteBarrier(object, key);
  }
  if (layout.values && value.IsReference()) {
    WriteBarrier(object, value);
  }
  return Insertion::Inserted;
}

std::expected<bool, ExecutionStatus> Heap::HasCollectionKey(const HeapObject& object,
                                                            Value key) noexcept {
  return FindEntry(object, key).transform([](const auto& entry) { return entry.slot.found; });
}

bool Heap::HasTypedCollectionKey(const HeapObject& object, Value key) noexcept {
  return FindTypedEntry(object, *object.collection_layout(), key).slot.found;
}

bool Heap::HasTypedCollectionKey(const HeapObject& object, std::int64_t key) noexcept {
  return FindTypedEntry(object, *object.collection_layout(), key).slot.found;
}

bool Heap::HasTypedCollectionKey(const HeapObject& object, StringObject* key) noexcept {
  return FindTypedEntry(object, *object.collection_layout(), key).slot.found;
}

bool Heap::HasTypedCollectionKey(const HeapObject& object, HeapObject* key) noexcept {
  const auto& layout = *object.collection_layout();
  return WithObjectKey(
      key, [&](auto typed) { return FindTypedEntry(object, layout, typed).slot.found; });
}

bool Heap::HasIdentityCollectionKey(const HeapObject& object, HeapObject* key) noexcept {
  return FindTypedEntry(object, *object.collection_layout(), IdentityKey{.object = key}).slot.found;
}

bool Heap::HasTypedCollectionKey(const HeapObject& object,
                                 const ClassLayout& type,
                                 std::span<const Value> fields) noexcept {
  return FindTypedEntry(object, *object.collection_layout(),
                        BorrowedStructKey{.nominal = &type.nominal_type(), .fields = fields})
      .slot.found;
}

bool Heap::HasIntegerStructKey(const HeapObject& object,
                               std::int64_t first,
                               std::int64_t last,
                               std::uint32_t field_count) noexcept {
  const auto& layout = *object.collection_layout();
  const std::array fields{first, last};
  const auto contains = [&](auto values) {
    return FindTypedEntry(
               object, layout,
               BorrowedStructKey{.nominal = layout.keys.element.nominal, .fields = values})
        .slot.found;
  };
  const std::span values(fields);
  return field_count == 1 ? contains(values.first<1>()) : contains(values);
}

std::expected<Value, ExecutionStatus> Heap::GetCollectionValue(const HeapObject& object,
                                                               Value key) noexcept {
  return FindCollectionValue(object, key).transform([](const auto& value) {
    return value.value_or(Value::Null());
  });
}

std::expected<std::optional<Value>, ExecutionStatus> Heap::FindCollectionValue(
    const HeapObject& object,
    Value key) noexcept {
  const auto entry = FindEntry(object, key);
  if (!entry) {
    return std::unexpected(entry.error());
  }
  const auto& layout = *object.collection_layout();
  if (!layout.values) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (!entry->slot.found) {
    return std::nullopt;
  }
  return ReadMapEntry(layout, *entry);
}

namespace {

Removal UnlinkEntry(HeapObject& object, const CollectionLookup& entry) noexcept {
  const auto& slot = entry.slot;
  if (!slot.found) {
    return Removal::Missing;
  }
  auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto& table = *entry.table;
  const auto previous = table.previous[slot.entry];
  const auto next = table.next[slot.entry];
  if (previous == kEmpty) {
    storage.head = next;
  } else {
    table.next[previous] = next;
  }
  if (next == kEmpty) {
    storage.tail = previous;
  } else {
    table.previous[next] = previous;
  }
  table.buckets[slot.bucket] = table.index == BucketIndex::Hash ? kDeleted : kEmpty;
  --storage.size;
  ++storage.mutation;
  return Removal::Removed;
}

}  // namespace

std::expected<Removal, ExecutionStatus> Heap::RemoveCollection(HeapObject& object,
                                                               Value key) noexcept {
  return FindEntry(object, key).transform([&](const CollectionLookup& entry) {
    return UnlinkEntry(object, entry);
  });
}

Removal Heap::RemoveCollection(HeapObject& object, std::int64_t key) noexcept {
  return UnlinkEntry(object, FindTypedEntry(object, *object.collection_layout(), key));
}

Removal Heap::RemoveCollection(HeapObject& object, HeapObject* key) noexcept {
  const auto& layout = *object.collection_layout();
  const auto entry =
      WithObjectKey(key, [&](auto typed) { return FindTypedEntry(object, layout, typed); });
  return UnlinkEntry(object, entry);
}

Removal Heap::RemoveCollection(HeapObject& object,
                               const ClassLayout& type,
                               std::span<const Value> fields) noexcept {
  return UnlinkEntry(
      object, FindTypedEntry(object, *object.collection_layout(),
                             BorrowedStructKey{.nominal = &type.nominal_type(), .fields = fields}));
}

std::expected<void, ExecutionStatus> Heap::ClearCollection(HeapObject& object) noexcept {
  if (object.kind != ObjectKind::Collection) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto& storage = *StorageAfter<CollectionStorage>(object);
  if (storage.size != 0) {
    ++storage.mutation;
  }
  std::ranges::fill(storage.table.buckets, kEmpty);
  storage.used = 0;
  storage.size = 0;
  storage.head = kEmpty;
  storage.tail = kEmpty;
  return {};
}

std::expected<HeapObject*, ExecutionStatus> Heap::CombineSets(const HeapObject& left,
                                                              const HeapObject& right,
                                                              SetOperation operation) noexcept {
  if (left.kind != ObjectKind::Collection || right.kind != ObjectKind::Collection) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& layout = *left.collection_layout();
  if (layout.values || left.collection_layout() != right.collection_layout()) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  auto* result = AllocateCollection(layout);
  if (result == nullptr) {
    return std::unexpected(ExecutionStatus::OutOfMemory);
  }
  const auto rooted = Value::Object(result);
  RootRange root(*this, &rooted, 1, std::nullopt);
  const auto& right_storage = *StorageAfter<CollectionStorage>(right);
  const auto& right_table = right_storage.table;
  const auto& result_storage = *StorageAfter<CollectionStorage>(*result);
  const auto include = [&](Value key, std::size_t hash) {
    if (operation == SetOperation::Union) {
      return true;
    }
    const auto found = right_storage.size != 0 && FindSlot(right_table, layout, key, hash).found;
    return found == (operation == SetOperation::Intersection);
  };
  const auto append = [&](const HeapObject& input) -> std::expected<void, ExecutionStatus> {
    const auto& storage = *StorageAfter<CollectionStorage>(input);
    const auto& table = storage.table;
    for (auto entry = storage.head; entry != kEmpty; entry = table.next[entry]) {
      const auto key = LoadElementStorage(layout.keys, table.keys, entry);
      // 直接索引不消费哈希；目标表越界转为 Hash 时，插入路径负责重建和计算当前键。
      const auto needs_hash = (operation != SetOperation::Union && right_storage.size != 0 &&
                               right_table.index == BucketIndex::Hash) ||
                              result_storage.table.index == BucketIndex::Hash;
      std::size_t hash = 0;
      if (needs_hash) {
        hash = StoredKeyHash(table, entry, key);
      }
      if (!include(key, hash)) {
        continue;
      }
      const auto inserted = InsertCollectionHashed(*result, key, hash, Value::Null());
      if (!inserted) {
        return std::unexpected(inserted.error());
      }
    }
    return {};
  };
  const auto first = append(left);
  if (!first) {
    return std::unexpected(first.error());
  }
  if (operation == SetOperation::Union) {
    const auto second = append(right);
    if (!second) {
      return std::unexpected(second.error());
    }
  }
  return result;
}

std::expected<std::uint32_t, ExecutionStatus> Heap::CollectionLength(
    const HeapObject& object) noexcept {
  if (object.kind != ObjectKind::Collection) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  return StorageAfter<CollectionStorage>(object)->size;
}

std::expected<CollectionIterator, ExecutionStatus> Heap::IterateCollection(
    const HeapObject& object) noexcept {
  if (object.kind != ObjectKind::Collection) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto& table = storage.table;
  CollectionIterator iterator;
  iterator.object_ = &object;
  iterator.mutation_ = storage.mutation;
  iterator.next_ = storage.head;
  iterator.keys_ = table.keys;
  iterator.values_ = table.values;
  iterator.links_ = table.next;
  return iterator;
}

std::expected<std::optional<CollectionEntry>, ExecutionStatus> CollectionIterator::Next() noexcept {
  if (object_ == nullptr) {
    return std::nullopt;
  }
  if (StorageAfter<CollectionStorage>(*object_)->mutation != mutation_) {
    return std::unexpected(ExecutionStatus::ConcurrentModification);
  }
  if (next_ == kEmpty) {
    return std::nullopt;
  }
  const auto& layout = *Heap::CollectionTypeOf(*object_);
  const auto index = next_;
  next_ = links_[index];
  return CollectionEntry{
      .key = LoadElementStorage(layout.keys, keys_, index),
      .value = layout.values ? LoadElementStorage(*layout.values, values_, index) : Value::Null(),
  };
}

std::expected<void, ExecutionStatus> Heap::CopyCollection(
    const HeapObject& object,
    HeapObject& array,
    CollectionProjection projection) noexcept {
  if (object.kind != ObjectKind::Collection) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto& layout = *object.collection_layout();
  const auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto length = ArrayLength(array);
  if (!length || *length != storage.size) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  const auto* element_layout = layout.element_layout(projection);
  if (element_layout == nullptr) {
    return std::unexpected(ExecutionStatus::TypeError);
  }
  if (storage.size == 0) {
    return {};
  }
  const auto& table = storage.table;
  const std::span<const std::byte> elements =
      projection == CollectionProjection::Keys ? table.keys : table.values;
  const auto& target_layout = *array.array_layout();
  if (target_layout == *element_layout) {
    const auto target = internal::ElementBytes(array, target_layout, storage.size);
    CopyOrderedElements(storage, target_layout, elements, target);
    internal::ArrayBuffer(array).integer_range = internal::IntegerArrayRange::Unknown;
    WriteBarrier(array, target_layout, target);
    return {};
  }
  if (HasBoxedWordFields(*element_layout, target_layout)) {
    // 盒装字段的连续载荷与目标的字长标量槽同形，插入已检查名义类型。标签区不属于结果。
    const auto objects = ElementSlots<HeapObject*>(elements);
    const auto stride = target_layout.element_size();
    auto target = internal::ElementBytes(array, target_layout, storage.size);
    for (auto entry = storage.head; entry != kEmpty; entry = table.next[entry]) {
      const auto fields = ObjectFieldStorage(std::as_const(*objects[entry]));
      std::memcpy(target.data(), fields.data(), stride);
      target = target.subspan(stride);
    }
    return {};
  }
  std::uint32_t index = 0;
  for (auto entry = storage.head; entry != kEmpty; entry = table.next[entry]) {
    const auto value = LoadElementStorage(*element_layout, elements, entry);
    if (const auto stored = SetElement(array, index++, value); !stored) {
      return std::unexpected(ArrayExecutionStatus(stored.error()));
    }
  }
  return {};
}

void Heap::BeginCollectionScan() noexcept {
  const auto& storage = *StorageAfter<CollectionStorage>(*scanning_object_);
  object_scan_mutation_ = storage.mutation;
  object_scan_index_ = storage.head;
  object_scan_field_index_ = 0;
  object_scan_projection_ = CollectionProjection::Keys;
}

void Heap::TraceCollectionStep() noexcept {
  const auto& object = *scanning_object_;
  const auto& layout = *object.collection_layout();
  const auto& storage = *StorageAfter<CollectionStorage>(object);
  const auto& value_layout = layout.values;
  if (!layout.keys.HasReferences() && (!value_layout || !value_layout->HasReferences())) {
    scanning_object_ = nullptr;
    return;
  }
  if (object_scan_mutation_ != storage.mutation) {
    // 删除、压实与重新插入会改变物理索引；只借用当前表重新追踪，写屏障覆盖新边。
    BeginCollectionScan();
  }
  if (layout.keys.value_layout != nullptr ||
      (value_layout && value_layout->value_layout != nullptr)) {
    TraceInlineCollectionStep();
    return;
  }
  const auto limit = CollectionTraceLimit(layout);
  auto& indices = trace_indices_;
  std::size_t count = 0;
  while (count < limit && object_scan_index_ != kEmpty) {
    const auto entry = object_scan_index_;
    indices[count++] = entry;
    object_scan_index_ = storage.table.next[entry];
  }
  const auto entries = std::span(indices).first(count);
  const auto mark = [this, entries](const ArrayLayout& elements, std::span<const std::byte> bytes) {
    VisitReferenceStorage(elements, bytes, [this, entries](auto values) {
      using Element = decltype(values)::value_type;
      MarkReferenceSequence<Element>(entries.size(),
                                     [&](std::size_t index) { return values[entries[index]]; });
    });
  };
  mark(layout.keys, storage.table.keys);
  if (value_layout) {
    mark(*value_layout, storage.table.values);
  }
  if (object_scan_index_ == kEmpty) {
    scanning_object_ = nullptr;
  }
}

std::size_t Heap::CollectionTraceLimit(const CollectionLayout& layout) noexcept {
  const auto stride =
      layout.keys.element_size() + (layout.values ? layout.values->element_size() : 0);
  return std::min(internal::kGcTraceBytesPerStep / sizeof(Value),
                  std::max<std::size_t>(1, internal::kGcTraceBytesPerStep / stride));
}

void Heap::TraceInlineCollectionStep() noexcept {
  const auto& object = *scanning_object_;
  const auto& layout = *object.collection_layout();
  const auto& storage = *StorageAfter<CollectionStorage>(object);
  constexpr auto kMaximumEntries = internal::kGcTraceBytesPerStep / sizeof(Value);
  const auto limit = CollectionTraceLimit(layout);
  auto reference_budget = kMaximumEntries;
  for (std::size_t count = 0;
       count < limit && reference_budget != 0 && object_scan_index_ != kEmpty; ++count) {
    const auto* elements = layout.element_layout(object_scan_projection_);
    const auto bytes = object_scan_projection_ == CollectionProjection::Keys ? storage.table.keys
                                                                             : storage.table.values;
    const auto width = elements->element_size();
    if (TraceElementStep(*elements, bytes.subspan(object_scan_index_ * width, width),
                         reference_budget) == TraceProgress::Pending) {
      return;
    }
    if (object_scan_projection_ == CollectionProjection::Keys && layout.values) {
      object_scan_projection_ = CollectionProjection::Values;
    } else {
      object_scan_projection_ = CollectionProjection::Keys;
      object_scan_index_ = storage.table.next[object_scan_index_];
    }
  }
  if (object_scan_index_ == kEmpty) {
    scanning_object_ = nullptr;
  }
}

void Heap::ReleaseCollection(HeapObject& object) noexcept {
  auto& storage = *StorageAfter<CollectionStorage>(object);
  if (storage.data != StorageAfter<std::byte>(storage)) {
    ReleaseExternalStorage(storage.data, storage.bytes);
  }
  std::destroy_at(&storage);
}

}  // namespace vela::runtime
