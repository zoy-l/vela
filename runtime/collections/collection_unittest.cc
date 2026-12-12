#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "base/execution_status.h"
#include "base/inline_layout.h"
#include "gtest/gtest.h"

#include "runtime/heap/array_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/testing/gc_test_support.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "vela/types.h"

namespace vela::runtime {
namespace {

constexpr auto kIntegerKeyTypes = std::to_array<TypeConstraint>({
    {.kind = ValueKind::Integer},
    {.kind = ValueKind::Integer, .nullable = true},
    {.category = TypeConstraint::Category::Dynamic},
});
constexpr auto kStringKeyTypes = std::to_array<TypeConstraint>({
    {.kind = ValueKind::String},
    {.kind = ValueKind::String, .nullable = true},
    {.category = TypeConstraint::Category::Dynamic},
});

class OrderedCollectionTest : public testing::Test {
 protected:
  static constexpr std::uint32_t kEntryCount = 512;

  void SetUp() override {
    const auto* layout = isolate_.CreateCollectionLayout({
        .keys = {.element = {.kind = ValueKind::Integer}},
        .values = ArrayLayout{.element = {.kind = ValueKind::Integer}},
    });
    map_ = Value::Object(isolate_.heap().AllocateCollection(*layout));
    ASSERT_NE(map_.AsObject(), nullptr);
  }

  HeapObject& map() { return *map_.AsObject(); }
  Heap& heap() { return isolate_.heap(); }
  Isolate& isolate() { return isolate_; }

  void ExpectInteger(Value key, std::int64_t expected) {
    const auto value = Heap::GetCollectionValue(map(), key);
    ASSERT_TRUE(value);
    EXPECT_EQ(value->AsInteger(), expected);
  }

  void InsertEntries(std::uint32_t stride = 1) {
    auto& heap = isolate_.heap();
    auto& collection = map();
    for (std::uint32_t index = 0; index < kEntryCount; index += stride) {
      ASSERT_EQ(
          heap.InsertCollection(collection, Value::Integer(index), Value::Integer(index + 1000)),
          Insertion::Inserted);
    }
  }

  void VerifySnapshotOrder() {
    constexpr auto kHalfEntries = kEntryCount / 2;
    auto& heap = isolate_.heap();
    const auto* integers = isolate_.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
    const auto value = Value::Object(heap.AllocateArray(*integers, kEntryCount));
    const RootRange roots(heap, &value, 1);
    auto& snapshot = *value.AsObject();
    ASSERT_TRUE(heap.CopyCollection(map(), snapshot, CollectionProjection::Keys));
    for (std::uint32_t index = 0; index < kHalfEntries; ++index) {
      EXPECT_EQ(heap.GetElement(snapshot, index)->AsInteger(), (index * 2) + 1);
      EXPECT_EQ(heap.GetElement(snapshot, index + kHalfEntries)->AsInteger(), index * 2);
    }
  }

 private:
  Isolate isolate_{1};
  Value map_;
  RootRange root_{isolate_.heap(), &map_, 1};
};

TEST_F(OrderedCollectionTest, PreservesOrderAcrossGrowthDeletionAndReinsertion) {
  ASSERT_NO_FATAL_FAILURE(InsertEntries());
  auto& collection = map();
  for (std::uint32_t index = 0; index < kEntryCount; index += 2) {
    ASSERT_EQ(Heap::RemoveCollection(collection, Value::Integer(index)), Removal::Removed);
  }
  ASSERT_NO_FATAL_FAILURE(InsertEntries(2));
  ASSERT_EQ(heap().InsertCollection(collection, Value::Integer(1), Value::Integer(42)),
            Insertion::Existing);
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(Value::Integer(1), 42));
  VerifySnapshotOrder();
}

TEST_F(OrderedCollectionTest, SnapshotsCopyContiguousMiddleAndSparseEntriesIndependently) {
  ASSERT_NO_FATAL_FAILURE(InsertEntries());
  constexpr auto kHalf = kEntryCount / 2;
  auto& collection = map();
  for (std::uint32_t index = 0; index < kHalf; ++index) {
    ASSERT_EQ(Heap::RemoveCollection(collection, Value::Integer(index)), Removal::Removed);
  }
  const auto* integers = isolate().CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  std::array<Value, 2> snapshots;
  const RootRange roots(heap(), snapshots.data(), snapshots.size());
  snapshots[0] = Value::Object(heap().AllocateArray(*integers, kHalf));
  ASSERT_NE(snapshots[0].AsObject(), nullptr);
  ASSERT_TRUE(
      heap().CopyCollection(collection, *snapshots[0].AsObject(), CollectionProjection::Values));
  ASSERT_TRUE(heap().StoreMapValue(collection, Value::Integer(kHalf), Value::Integer(-1)));
  ASSERT_EQ(Heap::RemoveCollection(collection, Value::Integer(kHalf + 1)), Removal::Removed);
  snapshots[1] = Value::Object(heap().AllocateArray(*integers, kHalf - 1));
  ASSERT_NE(snapshots[1].AsObject(), nullptr);
  ASSERT_TRUE(
      heap().CopyCollection(collection, *snapshots[1].AsObject(), CollectionProjection::Keys));
  for (std::uint32_t index = 0; index < kHalf; ++index) {
    EXPECT_EQ(heap().GetElement(*snapshots[0].AsObject(), index)->AsInteger(),
              kHalf + index + 1000);
  }
  for (std::uint32_t index = 0; index < kHalf - 1; ++index) {
    EXPECT_EQ(heap().GetElement(*snapshots[1].AsObject(), index)->AsInteger(),
              kHalf + index + (index == 0 ? 0 : 1));
  }
}

TEST_F(OrderedCollectionTest, SnapshotPreservesWideIntegersAndConvertsDifferentLayouts) {
  constexpr auto kWide = std::numeric_limits<std::int64_t>::max();
  auto& collection = map();
  ASSERT_TRUE(heap().InsertCollection(collection, Value::Integer(-1), Value::Integer(kWide)));
  const auto* integers = isolate().CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  const auto* dynamic =
      isolate().CreateArrayLayout({.element = {.category = TypeConstraint::Category::Dynamic}});
  std::array<Value, 2> snapshots;
  const RootRange roots(heap(), snapshots.data(), snapshots.size());
  snapshots[0] = Value::Object(heap().AllocateArray(*integers, 1));
  snapshots[1] = Value::Object(heap().AllocateArray(*dynamic, 1));
  ASSERT_NE(snapshots[0].AsObject(), nullptr);
  ASSERT_NE(snapshots[1].AsObject(), nullptr);
  auto& scalar = *snapshots[0].AsObject();
  ASSERT_TRUE(heap().CopyCollection(collection, scalar, CollectionProjection::Values));
  EXPECT_EQ(heap().GetElement(scalar, 0)->AsInteger(), kWide);
  EXPECT_EQ(internal::ArrayBuffer(scalar).integer_range, internal::IntegerArrayRange::Unknown);
  ASSERT_TRUE(
      heap().CopyCollection(collection, *snapshots[1].AsObject(), CollectionProjection::Keys));
  EXPECT_EQ(heap().GetElement(*snapshots[1].AsObject(), 0)->AsInteger(), -1);
}

TEST_F(OrderedCollectionTest, SparseIntegerKeyAfterDenseDeletionKeepsOrderAndUpdates) {
  auto& collection = map();
  auto& storage = heap();
  constexpr auto kSparse = std::numeric_limits<std::int64_t>::min();
  constexpr auto kInitial = std::to_array<std::int64_t>({0, 7, 3, 1});
  for (const auto key : kInitial) {
    ASSERT_TRUE(storage.StoreMapValue(collection, Value::Integer(key), Value::Integer(key)));
  }
  EXPECT_EQ(Heap::RemoveCollection(collection, std::int64_t{7}), Removal::Removed);
  EXPECT_EQ(Heap::RemoveCollection(collection, std::int64_t{7}), Removal::Missing);
  EXPECT_EQ(Heap::LoadMapValue(collection, std::int64_t{3}).AsInteger(), 3);
  storage.SetAllocationCountLimit(0);
  ASSERT_TRUE(storage.StoreMapValue(collection, Value::Integer(kSparse), Value::Integer(42)));
  ASSERT_TRUE(storage.StoreMapValue(collection, Value::Integer(3), Value::Integer(42)));
  ASSERT_TRUE(storage.StoreMapValue(collection, Value::Integer(7), Value::Integer(42)));
  auto iterator = Heap::IterateCollection(collection);
  ASSERT_TRUE(iterator);
  for (const auto key : std::to_array<std::int64_t>({0, 3, 1, kSparse, 7})) {
    const auto next = iterator->Next();
    ASSERT_TRUE(next);
    const auto& entry = *next;
    ASSERT_TRUE(entry);
    EXPECT_EQ(entry->key.AsInteger(), key);
    EXPECT_EQ(entry->value.AsInteger(), key == 0 || key == 1 ? key : 42);
    EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, key));
  }
  EXPECT_EQ(iterator->Next(), std::nullopt);
  EXPECT_EQ(Heap::RemoveCollection(collection, kSparse), Removal::Removed);
}

TEST_F(OrderedCollectionTest, CompactsExistingCapacityWithoutAllocatingAndInvalidatesIterators) {
  ASSERT_NO_FATAL_FAILURE(InsertEntries());
  constexpr std::uint32_t kStride = 4;
  auto& collection = map();
  for (std::uint32_t index = 0; index < kEntryCount; ++index) {
    if (index % kStride != 0) {
      ASSERT_EQ(Heap::RemoveCollection(collection, Value::Integer(index)), Removal::Removed);
    }
  }
  auto iterator = Heap::IterateCollection(collection);
  ASSERT_TRUE(iterator);
  constexpr auto kRemaining = (kEntryCount / kStride) + 1;
  const auto* integers = isolate().CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  const auto snapshot = Value::Object(heap().AllocateArray(*integers, kRemaining));
  ASSERT_NE(snapshot.AsObject(), nullptr);
  const RootRange root(heap(), &snapshot, 1);
  heap().SetAllocationCountLimit(0);
  ASSERT_EQ(heap().InsertCollection(collection, Value::Integer(kEntryCount), Value::Integer(42)),
            Insertion::Inserted);
  EXPECT_EQ(iterator->Next().error(), ExecutionStatus::ConcurrentModification);
  ASSERT_TRUE(heap().CopyCollection(collection, *snapshot.AsObject(), CollectionProjection::Keys));
  for (std::uint32_t index = 0; index < kRemaining; ++index) {
    EXPECT_EQ(heap().GetElement(*snapshot.AsObject(), index)->AsInteger(), index * kStride);
  }
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(Value::Integer(kEntryCount), 42));
}

TEST_F(OrderedCollectionTest, ReusesCapacityWhenExactlyHalfOfTheIntegerKeysRemain) {
  ASSERT_NO_FATAL_FAILURE(InsertEntries());
  auto& collection = map();
  for (std::uint32_t key = 0; key < kEntryCount; key += 2) {
    ASSERT_EQ(Heap::RemoveCollection(collection, key), Removal::Removed);
  }
  heap().SetAllocationCountLimit(0);
  ASSERT_NO_FATAL_FAILURE(InsertEntries(2));
  EXPECT_EQ(Heap::CollectionLength(collection), kEntryCount);
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(Value::Integer(0), 1000));
}

TEST(OrderedStringMapTest, LocatedUpdatesPreserveEqualStringsNullableValuesAndGrowthUnderGc) {
  for (const auto nullable : std::array{false, true}) {
    Isolate isolate(1);
    auto& heap = isolate.heap();
    const auto* layout = isolate.CreateCollectionLayout({
        .keys = {.element = {.kind = ValueKind::String}},
        .values = ArrayLayout{.element = {.kind = ValueKind::Integer, .nullable = nullable}},
    });
    std::array<Value, 2> roots;
    const RootRange range(heap, roots.data(), roots.size());
    roots[0] = Value::Object(heap.AllocateCollection(*layout));
    auto* map = roots[0].AsObject();
    ASSERT_NE(map, nullptr);
    constexpr std::int64_t kKeys = 257;
    constexpr std::int64_t kRounds = 4;
    for (std::int64_t index = 0; index < kKeys * kRounds; ++index) {
      // 每次分配不同对象，重复键必须按内容命中，不能只比较字符串指针。
      roots[1] = Value::String(heap.AllocateString(std::to_string(index % kKeys)));
      auto* key = roots[1].AsString();
      ASSERT_NE(key, nullptr);
      Heap::MapLookup lookup{};
      const auto previous = Heap::ResolveStringMapValue(*map, key, lookup);
      EXPECT_EQ(previous.IsNull(), index < kKeys);
      const auto count = previous.IsNull() ? 0 : previous.AsInteger();
      EXPECT_EQ(count, index / kKeys);
      ASSERT_TRUE(heap.StoreMapValue(*map, roots[1], Value::Integer(count + 1), lookup));
      heap.Collect();
    }
    if (nullable) {
      ASSERT_TRUE(heap.StoreMapValue(*map, roots[1], Value::Null()));
      Heap::MapLookup lookup{};
      EXPECT_TRUE(Heap::ResolveStringMapValue(*map, roots[1].AsString(), lookup).IsNull());
      EXPECT_EQ(lookup.integer_value, nullptr);
    }
  }
}

TEST(OrderedStringMapTest, LocatedStringUpdatesUseTaggedKeyLayout) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateCollectionLayout({
      .keys = {.element = {.category = TypeConstraint::Category::Dynamic}},
      .values = ArrayLayout{.element = {.kind = ValueKind::Integer}},
  });
  std::array roots{Value::Object(heap.AllocateCollection(*layout)), Value::Null(), Value::Null()};
  const RootRange range(heap, roots.data(), roots.size());
  auto& map = *roots[0].AsObject();
  roots[1] = Value::String(heap.AllocateString("key"));
  roots[2] = Value::String(heap.AllocateString("key"));
  ASSERT_TRUE(heap.StoreMapValue(map, Value::Integer(1), Value::Integer(2)));
  ASSERT_TRUE(heap.StoreMapValue(map, roots[1], Value::Integer(3)));
  Heap::MapLookup lookup{};
  EXPECT_EQ(Heap::ResolveStringMapValue(map, roots[2].AsString(), lookup).AsInteger(), 3);
  ASSERT_TRUE(heap.StoreMapValue(map, roots[2], Value::Integer(4), lookup));
  EXPECT_EQ(Heap::LoadMapValue(map, roots[1]).AsInteger(), 4);
  EXPECT_EQ(Heap::LoadMapValue(map, std::int64_t{1}).AsInteger(), 2);
}

TEST_F(OrderedCollectionTest, IteratorRejectsGrowthBeforeReadingCachedStorage) {
  ASSERT_NO_FATAL_FAILURE(InsertEntries());
  auto iterator = Heap::IterateCollection(map());
  ASSERT_TRUE(iterator);
  ASSERT_TRUE(heap().InsertCollection(map(), Value::Integer(kEntryCount), Value::Integer(42)));
  EXPECT_EQ(iterator->Next().error(), ExecutionStatus::ConcurrentModification);
}

TEST_F(OrderedCollectionTest, IteratorSeesValueUpdates) {
  ASSERT_TRUE(heap().InsertCollection(map(), Value::Integer(1), Value::Integer(10)));
  auto iterator = Heap::IterateCollection(map());
  ASSERT_TRUE(iterator);
  ASSERT_EQ(heap().InsertCollection(map(), Value::Integer(1), Value::Integer(42)),
            Insertion::Existing);
  const auto entry = iterator->Next();
  ASSERT_TRUE(entry);
  const auto current = entry.value();
  if (!current) {
    FAIL() << "iterator ended before returning the updated entry";
    return;
  }
  EXPECT_EQ(current->key.AsInteger(), 1);
  EXPECT_EQ(current->value.AsInteger(), 42);
}

TEST_F(OrderedCollectionTest, TypedUpdatesUseCurrentKeysAfterDeletionClearGrowthAndGc) {
  ASSERT_NO_FATAL_FAILURE(InsertEntries());
  const auto first = Value::Integer(1);
  const auto second = Value::Integer(2);
  EXPECT_EQ(Heap::LoadMapValue(map(), first).AsInteger(), 1001);
  ASSERT_TRUE(heap().StoreMapValue(map(), second, Value::Integer(42)));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(first, 1001));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(second, 42));

  EXPECT_EQ(Heap::LoadMapValue(map(), first).AsInteger(), 1001);
  ASSERT_EQ(Heap::RemoveCollection(map(), first), Removal::Removed);
  ASSERT_TRUE(heap().StoreMapValue(map(), first, Value::Integer(50)));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(first, 50));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(second, 42));

  EXPECT_EQ(Heap::LoadMapValue(map(), second).AsInteger(), 42);
  ASSERT_TRUE(Heap::ClearCollection(map()));
  ASSERT_TRUE(heap().StoreMapValue(map(), second, Value::Integer(60)));
  EXPECT_TRUE(Heap::GetCollectionValue(map(), first)->IsNull());
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(second, 60));

  EXPECT_EQ(Heap::LoadMapValue(map(), second).AsInteger(), 60);
  for (std::uint32_t index = 0; index < kEntryCount * 2; ++index) {
    ASSERT_TRUE(
        heap().InsertCollection(map(), Value::Integer(index + 1000), Value::Integer(index)));
  }
  ASSERT_TRUE(heap().StoreMapValue(map(), second, Value::Integer(70)));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(second, 70));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(Value::Integer(1000), 0));

  EXPECT_EQ(Heap::LoadMapValue(map(), second).AsInteger(), 70);
  heap().Collect();
  ASSERT_TRUE(heap().StoreMapValue(map(), second, Value::Integer(80)));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(second, 80));
  EXPECT_TRUE(Heap::LoadMapValue(map(), first).IsNull());
  ASSERT_TRUE(heap().StoreMapValue(map(), first, Value::Integer(90)));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(first, 90));
}

TEST_F(OrderedCollectionTest, IteratorRejectsStructuralChangesAfterEnd) {
  auto iterator = Heap::IterateCollection(map());
  ASSERT_TRUE(iterator);
  const auto end = iterator->Next();
  ASSERT_TRUE(end);
  EXPECT_FALSE(*end);
  ASSERT_TRUE(heap().InsertCollection(map(), Value::Integer(1), Value::Integer(10)));
  EXPECT_EQ(iterator->Next().error(), ExecutionStatus::ConcurrentModification);
}

TEST_F(OrderedCollectionTest, ClearsEntriesAndAllowsReuse) {
  ASSERT_TRUE(heap().InsertCollection(map(), Value::Integer(1), Value::Integer(42)));
  ASSERT_TRUE(Heap::ClearCollection(map()));
  EXPECT_EQ(Heap::CollectionLength(map()), 0U);
  EXPECT_FALSE(*Heap::HasCollectionKey(map(), Value::Integer(1)));
  EXPECT_FALSE(Heap::HasTypedCollectionKey(map(), Value::Integer(1)));
  EXPECT_EQ(Heap::RemoveCollection(map(), Value::Integer(1)), Removal::Missing);
  ASSERT_EQ(heap().InsertCollection(map(), Value::Integer(42), Value::Integer(42)),
            Insertion::Inserted);
  EXPECT_EQ(Heap::CollectionLength(map()), 1U);
  EXPECT_TRUE(Heap::HasTypedCollectionKey(map(), Value::Integer(42)));
}

TEST_F(OrderedCollectionTest, TypedMembershipLeavesAllocationAndIterationUnchanged) {
  const auto key = Value::Integer(1);
  ASSERT_TRUE(heap().InsertCollection(map(), key, Value::Integer(42)));
  auto iterator = Heap::IterateCollection(map());
  ASSERT_TRUE(iterator);
  const auto allocated = heap().allocated_bytes();
  EXPECT_TRUE(Heap::HasTypedCollectionKey(map(), key));
  EXPECT_FALSE(Heap::HasTypedCollectionKey(map(), Value::Integer(2)));
  EXPECT_EQ(heap().allocated_bytes(), allocated);
  EXPECT_TRUE(iterator->Next());
}

TEST(CollectionTest, ScalarIntegerMembershipUsesTheActualNullableOrDynamicStorage) {
  const auto keys = std::to_array<std::int64_t>({
      std::numeric_limits<std::int64_t>::min(),
      -7,
      0,
      42,
      std::numeric_limits<std::int64_t>::max(),
  });
  for (const auto& type : kIntegerKeyTypes) {
    Isolate isolate(1);
    auto& heap = isolate.heap();
    const auto* layout = isolate.CreateCollectionLayout({.keys = {.element = type}});
    const auto owner = Value::Object(heap.AllocateCollection(*layout));
    const RootRange roots(heap, &owner, 1);
    auto& collection = *owner.AsObject();
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, std::int64_t{42}));
    for (const auto key : keys) {
      ASSERT_EQ(heap.InsertCollection(collection, Value::Integer(key)), Insertion::Inserted);
      EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, key));
      EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, Value::Integer(key)));
      EXPECT_EQ(Heap::HasCollectionKey(collection, Value::Integer(key)), true);
    }
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, std::int64_t{1}));
    if (type.nullable || type.IsDynamic()) {
      ASSERT_EQ(heap.InsertCollection(collection, Value::Null()), Insertion::Inserted);
      EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, Value::Null()));
      EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, std::int64_t{0}));
    }
    ASSERT_EQ(Heap::RemoveCollection(collection, Value::Integer(42)), Removal::Removed);
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, std::int64_t{42}));
    ASSERT_TRUE(Heap::ClearCollection(collection));
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, std::int64_t{0}));
  }
}

TEST(CollectionTest, ScalarStringMembershipUsesTheActualNullableOrDynamicStorage) {
  for (const auto& type : kStringKeyTypes) {
    Isolate isolate(1);
    auto& heap = isolate.heap();
    const auto* layout = isolate.CreateCollectionLayout({.keys = {.element = type}});
    std::array<Value, 3> values;
    const RootRange roots(heap, values.data(), values.size());
    values[0] = Value::Object(heap.AllocateCollection(*layout));
    values[1] = Value::String(heap.AllocateString("same"));
    values[2] = Value::String(heap.AllocateString("same"));
    auto& collection = *values[0].AsObject();
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, values[2].AsString()));
    ASSERT_EQ(heap.InsertCollection(collection, values[1]), Insertion::Inserted);
    EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, values[2].AsString()));
    EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, values[2]));
    EXPECT_EQ(Heap::HasCollectionKey(collection, values[2]), true);
    if (type.nullable || type.IsDynamic()) {
      ASSERT_EQ(heap.InsertCollection(collection, Value::Null()), Insertion::Inserted);
      EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, Value::Null()));
    }
    ASSERT_EQ(Heap::RemoveCollection(collection, values[1]), Removal::Removed);
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, values[2].AsString()));
    values[2] = Value::String(heap.AllocateString("other"));
    ASSERT_EQ(heap.InsertCollection(collection, values[2]), Insertion::Inserted);
    EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, values[2].AsString()));
    ASSERT_TRUE(Heap::ClearCollection(collection));
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, values[2].AsString()));
  }
}

TEST(CollectionTest, ScalarIntegerMapReadsPreserveNullValuesAndUpdateHints) {
  for (const auto& key_type : kIntegerKeyTypes) {
    for (const auto nullable : {false, true}) {
      Isolate isolate(1);
      auto& heap = isolate.heap();
      const auto* layout = isolate.CreateCollectionLayout({
          .keys = {.element = key_type},
          .values = ArrayLayout{.element = {.kind = ValueKind::Integer, .nullable = nullable}},
      });
      const auto owner = Value::Object(heap.AllocateCollection(*layout));
      const RootRange roots(heap, &owner, 1);
      auto& map = *owner.AsObject();
      const auto number = std::int64_t{7};
      const auto key = Value::Integer(number);
      EXPECT_TRUE(Heap::LoadMapValue(map, number).IsNull());
      ASSERT_EQ(heap.InsertCollection(map, key, Value::Integer(40)), Insertion::Inserted);
      EXPECT_EQ(Heap::LoadMapValue(map, number).AsInteger(), 40);
      EXPECT_EQ(Heap::LoadMapValue(map, key).AsInteger(), 40);
      const auto allocated = heap.allocated_bytes();
      EXPECT_TRUE(Heap::LoadMapValue(map, std::int64_t{0}).IsNull());
      EXPECT_EQ(heap.allocated_bytes(), allocated);
      if (nullable) {
        ASSERT_TRUE(heap.StoreMapValue(map, key, Value::Null()));
        EXPECT_TRUE(Heap::LoadMapValue(map, number).IsNull());
        EXPECT_TRUE(Heap::HasTypedCollectionKey(map, number));
      }
      ASSERT_TRUE(heap.StoreMapValue(map, key, Value::Integer(42)));
      EXPECT_EQ(Heap::LoadMapValue(map, number).AsInteger(), 42);
      ASSERT_EQ(Heap::RemoveCollection(map, key), Removal::Removed);
      EXPECT_TRUE(Heap::LoadMapValue(map, number).IsNull());
      ASSERT_TRUE(heap.StoreMapValue(map, key, Value::Integer(2)));
      EXPECT_EQ(Heap::LoadMapValue(map, number).AsInteger(), 2);
    }
  }
}

TEST(CollectionTest, ScalarStringMapReadsPreserveNullValuesAndUpdateHints) {
  for (const auto& key_type : kStringKeyTypes) {
    for (const auto nullable : {false, true}) {
      Isolate isolate(1);
      auto& heap = isolate.heap();
      const auto* layout = isolate.CreateCollectionLayout({
          .keys = {.element = key_type},
          .values = ArrayLayout{.element = {.kind = ValueKind::Integer, .nullable = nullable}},
      });
      std::array<Value, 4> values;
      const RootRange roots(heap, values.data(), values.size());
      values[0] = Value::Object(heap.AllocateCollection(*layout));
      values[1] = Value::String(heap.AllocateString("same"));
      values[2] = Value::String(heap.AllocateString("same"));
      values[3] = Value::String(heap.AllocateString("other"));
      auto& map = *values[0].AsObject();
      auto* key = values[2].AsString();
      EXPECT_TRUE(Heap::LoadMapValue(map, key).IsNull());
      ASSERT_EQ(heap.InsertCollection(map, values[1], Value::Integer(40)), Insertion::Inserted);
      EXPECT_EQ(Heap::LoadMapValue(map, key).AsInteger(), 40);
      EXPECT_EQ(Heap::LoadMapValue(map, values[2]).AsInteger(), 40);
      const auto allocated = heap.allocated_bytes();
      EXPECT_TRUE(Heap::LoadMapValue(map, values[3].AsString()).IsNull());
      EXPECT_EQ(heap.allocated_bytes(), allocated);
      if (nullable) {
        ASSERT_TRUE(heap.StoreMapValue(map, values[2], Value::Null()));
        EXPECT_TRUE(Heap::LoadMapValue(map, key).IsNull());
        EXPECT_TRUE(Heap::HasTypedCollectionKey(map, key));
      }
      ASSERT_TRUE(heap.StoreMapValue(map, values[2], Value::Integer(42)));
      EXPECT_EQ(Heap::LoadMapValue(map, key).AsInteger(), 42);
      ASSERT_EQ(Heap::RemoveCollection(map, values[2]), Removal::Removed);
      EXPECT_TRUE(Heap::LoadMapValue(map, key).IsNull());
      ASSERT_TRUE(heap.StoreMapValue(map, values[2], Value::Integer(2)));
      EXPECT_EQ(Heap::LoadMapValue(map, key).AsInteger(), 2);
    }
  }
}

TEST_F(OrderedCollectionTest, ReusesDeletedBucketsAcrossRepeatedEmptyTransitions) {
  ASSERT_NO_FATAL_FAILURE(InsertEntries());
  for (std::uint32_t index = 0; index < kEntryCount; ++index) {
    ASSERT_EQ(Heap::RemoveCollection(map(), Value::Integer(index)), Removal::Removed);
  }
  for (std::uint32_t index = 0; index < kEntryCount * 4; ++index) {
    const auto key = Value::Integer(index);
    ASSERT_TRUE(heap().StoreMapValue(map(), key, Value::Integer(42)));
    EXPECT_EQ(Heap::LoadMapValue(map(), key).AsInteger(), 42);
    ASSERT_EQ(Heap::RemoveCollection(map(), key), Removal::Removed);
    EXPECT_EQ(Heap::CollectionLength(map()), 0U);
    EXPECT_TRUE(Heap::LoadMapValue(map(), key).IsNull());
  }
  heap().Collect();
  ASSERT_TRUE(heap().StoreMapValue(map(), Value::Integer(1), Value::Integer(42)));
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(Value::Integer(1), 42));
}

TEST_F(OrderedCollectionTest, RejectsWrongKeyTypesBeforeEmptyAndPopulatedLookups) {
  auto& collection = map();
  const auto check_wrong_key = [&collection] {
    const auto wrong = Value::Boolean(true);
    EXPECT_EQ(Heap::HasCollectionKey(collection, wrong).error(), ExecutionStatus::TypeError);
    EXPECT_EQ(Heap::GetCollectionValue(collection, wrong).error(), ExecutionStatus::TypeError);
    EXPECT_EQ(Heap::RemoveCollection(collection, wrong).error(), ExecutionStatus::TypeError);
  };
  check_wrong_key();
  const auto key = Value::Integer(1);
  ASSERT_TRUE(heap().InsertCollection(collection, key, Value::Integer(42)));
  check_wrong_key();
  EXPECT_EQ(Heap::CollectionLength(collection), 1U);
  ASSERT_NO_FATAL_FAILURE(ExpectInteger(key, 42));
}

TEST(CollectionTest, CanonicalizesNanAndSignedZeroKeyEquality) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout =
      isolate.CreateCollectionLayout({.keys = {.element = {.kind = ValueKind::Double}}});
  Value value = Value::Object(heap.AllocateCollection(*layout));
  RootRange root(heap, &value, 1);
  auto& set = *value.AsObject();
  EXPECT_EQ(heap.InsertCollection(set, Value::Double(0.0)), Insertion::Inserted);
  EXPECT_EQ(heap.InsertCollection(set, Value::Double(-0.0)), Insertion::Existing);
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  EXPECT_EQ(heap.InsertCollection(set, Value::Double(nan)), Insertion::Inserted);
  EXPECT_EQ(heap.InsertCollection(set, Value::Double(-nan)), Insertion::Existing);
  EXPECT_EQ(Heap::CollectionLength(set), 2U);
  EXPECT_TRUE(*Heap::HasCollectionKey(set, Value::Double(nan)));
  EXPECT_TRUE(Heap::HasTypedCollectionKey(set, Value::Double(-nan)));
  EXPECT_TRUE(Heap::HasTypedCollectionKey(set, Value::Double(-0.0)));
  EXPECT_EQ(Heap::RemoveCollection(set, Value::Double(-0.0)), Removal::Removed);
  EXPECT_FALSE(*Heap::HasCollectionKey(set, Value::Double(0.0)));
  EXPECT_FALSE(Heap::HasTypedCollectionKey(set, Value::Double(-0.0)));
}

TEST(CollectionTest, BorrowedStructKeysPreserveHashEqualityAndReadHintsWithoutAllocation) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto create_key_type = [&] {
    return isolate.CreateClassLayout(
        3, std::array<std::uint32_t, 1>{2},
        {
            .callable = {},
            .interfaces = {},
            .nominal = isolate.CreateNominalType(
                {.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}}),
            .field_declarations = {},
            .value_slots = {InlineSlotKind::Double, InlineSlotKind::Double, InlineSlotKind::String},
        });
  };
  const auto* type = create_key_type();
  const auto* other_type = create_key_type();
  std::array<Value, 4> roots;
  const RootRange root_range(heap, roots.data(), roots.size());
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  roots[0] = Value::Object(heap.AllocateInstance(*type));
  roots[1] = Value::String(heap.AllocateString("same"));
  roots[2] = Value::String(heap.AllocateString("same"));
  auto& stored = *roots[0].AsObject();
  ASSERT_TRUE(heap.SetField(stored, 0, Value::Double(nan)));
  ASSERT_TRUE(heap.SetField(stored, 1, Value::Double(-0.0)));
  ASSERT_TRUE(heap.SetField(stored, 2, roots[1]));
  std::array fields{Value::Double(-nan), Value::Double(0.0), roots[2]};
  const auto* nominal = &type->nominal_type();
  for (const auto key_type : std::to_array<TypeConstraint>({
           {.kind = ValueKind::Object, .nominal = nominal},
           {.kind = ValueKind::Object, .nominal = nominal, .nullable = true},
           {.category = TypeConstraint::Category::Dynamic},
       })) {
    const auto* layout = isolate.CreateCollectionLayout({
        .keys = {.element = key_type},
        .values = ArrayLayout{.element = {.kind = ValueKind::Integer}},
    });
    roots[3] = Value::Object(heap.AllocateCollection(*layout));
    auto& map = *roots[3].AsObject();
    ASSERT_EQ(heap.InsertCollection(map, roots[0], Value::Integer(42)), Insertion::Inserted);
    heap.SetAllocationCountLimit(0);
    EXPECT_TRUE(Heap::HasTypedCollectionKey(map, *type, fields));
    EXPECT_EQ(Heap::LoadMapValue(map, *type, fields).AsInteger(), 42);
    EXPECT_FALSE(Heap::HasTypedCollectionKey(map, *other_type, fields));
    EXPECT_TRUE(Heap::LoadMapValue(map, *other_type, fields).IsNull());
    fields[1] = Value::Double(1.0);
    EXPECT_FALSE(Heap::HasTypedCollectionKey(map, *type, fields));
    EXPECT_TRUE(Heap::LoadMapValue(map, *type, fields).IsNull());
    fields[1] = Value::Double(0.0);
    EXPECT_EQ(Heap::LoadMapValue(map, *type, fields).AsInteger(), 42);
    ASSERT_TRUE(heap.StoreMapValue(map, roots[0], Value::Integer(7)));
    EXPECT_EQ(Heap::LoadMapValue(map, *type, fields).AsInteger(), 7);
    heap.SetAllocationCountLimit(std::numeric_limits<std::size_t>::max());
    ASSERT_EQ(Heap::RemoveCollection(map, roots[0]), Removal::Removed);
    EXPECT_FALSE(Heap::HasTypedCollectionKey(map, *type, fields));
  }
}

TEST(CollectionTest, SmallIntegerStructMembershipUsesTheBoxedKeyContract) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
  constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
  for (const auto count : {1U, 2U}) {
    const auto* type = isolate.CreateClassLayout(
        count, {},
        {
            .callable = {},
            .interfaces = {},
            .nominal = isolate.CreateNominalType(
                {.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}}),
            .field_declarations = {},
            .value_slots = std::vector(count, InlineSlotKind::Integer),
        });
    const auto* layout = isolate.CreateCollectionLayout({
        .keys = {.element = {.kind = ValueKind::Object, .nominal = &type->nominal_type()}},
        .values = std::nullopt,
    });
    std::array<Value, 2> roots;
    const RootRange root_range(heap, roots.data(), roots.size());
    roots[0] = Value::Object(heap.AllocateCollection(*layout));
    roots[1] = Value::Object(heap.AllocateInstance(*type));
    auto& set = *roots[0].AsObject();
    auto& key = *roots[1].AsObject();
    // 先覆盖首字段直接索引，再用极小值触发散列索引。两个路径都必须比较实际标签。
    ASSERT_TRUE(heap.SetField(key, 0, Value::Integer(1)));
    if (count == 2) {
      ASSERT_TRUE(heap.SetField(key, 1, Value::Integer(maximum)));
    }
    ASSERT_EQ(heap.InsertCollection(set, roots[1]), Insertion::Inserted);
    EXPECT_TRUE(Heap::HasIntegerStructKey(set, 1, maximum, count));
    EXPECT_EQ(Heap::HasIntegerStructKey(set, 1, minimum, count), count == 1);
    const auto field_index = count - 1;
    const auto payload = count == 1 ? std::int64_t{1} : maximum;
    ASSERT_TRUE(heap.SetField(key, field_index, Value::Double(std::bit_cast<double>(payload))));
    EXPECT_FALSE(Heap::HasIntegerStructKey(set, 1, maximum, count));
    ASSERT_TRUE(heap.SetField(key, field_index, Value::Integer(payload)));
    ASSERT_EQ(Heap::RemoveCollection(set, roots[1]), Removal::Removed);
    const std::array fields{Value::Integer(minimum), Value::Integer(maximum)};
    for (std::uint32_t field = 0; field < count; ++field) {
      ASSERT_TRUE(heap.SetField(key, field, fields[field]));
    }
    EXPECT_FALSE(Heap::HasIntegerStructKey(set, minimum, maximum, count));
    ASSERT_EQ(heap.InsertCollection(set, roots[1]), Insertion::Inserted);
    EXPECT_TRUE(Heap::HasTypedCollectionKey(set, *type, std::span(fields).first(count)));
    EXPECT_TRUE(Heap::HasIntegerStructKey(set, minimum, maximum, count));
    EXPECT_FALSE(Heap::HasIntegerStructKey(set, maximum, minimum, count));
    EXPECT_EQ(Heap::HasIntegerStructKey(set, minimum, minimum, count), count == 1);
    ASSERT_TRUE(heap.SetField(key, 0, Value::Double(std::bit_cast<double>(minimum))));
    EXPECT_FALSE(Heap::HasIntegerStructKey(set, minimum, maximum, count));
    ASSERT_TRUE(heap.SetField(key, 0, Value::Integer(minimum)));
    EXPECT_TRUE(Heap::HasIntegerStructKey(set, minimum, maximum, count));
  }
}

TEST(CollectionTest, TypedObjectSetKeysKeepIdentityDuplicatesAndReinsertionOrder) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* type = isolate.CreateClassLayout(1, {});
  const auto* layout = isolate.CreateCollectionLayout({
      .keys = {.element = {.kind = ValueKind::Object, .nominal = &type->nominal_type()}},
  });
  std::array<Value, 3> roots;
  const RootRange retained(heap, roots.data(), roots.size());
  roots[0] = Value::Object(heap.AllocateCollection(*layout));
  roots[1] = Value::Object(heap.AllocateInstance(*type));
  roots[2] = Value::Object(heap.AllocateInstance(*type));
  auto& set = *roots[0].AsObject();
  auto* first = roots[1].AsObject();
  auto* second = roots[2].AsObject();
  ASSERT_TRUE(heap.SetField(*first, 0, Value::Integer(42)));
  ASSERT_TRUE(heap.SetField(*second, 0, Value::Integer(42)));
  EXPECT_EQ(heap.InsertSetKey(set, first), Insertion::Inserted);
  EXPECT_EQ(heap.InsertSetKey(set, first), Insertion::Existing);
  EXPECT_EQ(heap.InsertSetKey(set, second), Insertion::Inserted);
  EXPECT_EQ(Heap::RemoveCollection(set, first), Removal::Removed);
  EXPECT_EQ(Heap::RemoveCollection(set, first), Removal::Missing);
  EXPECT_EQ(heap.InsertSetKey(set, first), Insertion::Inserted);
  heap.Collect();
  EXPECT_TRUE(Heap::HasTypedCollectionKey(set, first));
  EXPECT_TRUE(Heap::HasTypedCollectionKey(set, second));
  EXPECT_TRUE(Heap::HasIdentityCollectionKey(set, first));
  EXPECT_TRUE(Heap::HasIdentityCollectionKey(set, second));
  auto visited = Heap::IterateCollection(set);
  ASSERT_TRUE(visited);
  for (const auto* expected : {second, first}) {
    const auto entry = visited->Next();
    ASSERT_TRUE(entry);
    ASSERT_TRUE(*entry);
    EXPECT_EQ((*entry)->key.AsObject(), expected);
  }
  const auto finished = visited->Next();
  ASSERT_TRUE(finished);
  EXPECT_FALSE(*finished);
}

TEST(CollectionTest, TypedDoubleMapKeysPreserveNaNZeroAndNumericTagsAcrossGrowth) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  constexpr auto kNaNBits = std::uint64_t{0x7ff8000000000001};
  constexpr std::int64_t kIntegerKeys = 128;
  const auto nan = std::bit_cast<double>(kNaNBits);
  for (const auto key_type : std::to_array<TypeConstraint>({
           {.kind = ValueKind::Double},
           {.kind = ValueKind::Double, .nullable = true},
           {.category = TypeConstraint::Category::Dynamic},
       })) {
    const auto* layout = isolate.CreateCollectionLayout({
        .keys = {.element = key_type},
        .values = ArrayLayout{.element = {.kind = ValueKind::Integer}},
    });
    const auto retained = Value::Object(heap.AllocateCollection(*layout));
    ASSERT_NE(retained.AsObject(), nullptr);
    const RootRange root(heap, &retained, 1);
    auto& map = *retained.AsObject();
    ASSERT_TRUE(heap.StoreMapValue(map, nan, Value::Integer(1)));
    ASSERT_TRUE(heap.StoreMapValue(map, -nan, Value::Integer(4)));
    ASSERT_TRUE(heap.StoreMapValue(map, -0.0, Value::Integer(2)));
    ASSERT_TRUE(heap.StoreMapValue(map, 0.0, Value::Integer(3)));
    EXPECT_EQ(Heap::CollectionLength(map), 2U);
    EXPECT_EQ(Heap::LoadMapValue(map, nan).AsInteger(), 4);
    EXPECT_EQ(Heap::LoadMapValue(map, Value::Double(-0.0)).AsInteger(), 3);
    for (std::int64_t key = 1; key < kIntegerKeys; ++key) {
      ASSERT_TRUE(heap.StoreMapValue(map, static_cast<double>(key), Value::Integer(key)));
    }
    if (key_type.IsDynamic()) {
      ASSERT_EQ(heap.InsertCollection(map, Value::Integer(1), Value::Integer(999)),
                Insertion::Inserted);
      EXPECT_EQ(Heap::LoadMapValue(map, Value::Integer(1)).AsInteger(), 999);
      ASSERT_TRUE(heap.StoreMapValue(map, 1.0, Value::Integer(55)));
      EXPECT_EQ(Heap::LoadMapValue(map, 1.0).AsInteger(), 55);
      ASSERT_TRUE(heap.StoreMapValue(map, Value::Integer(1), Value::Integer(22)));
      EXPECT_EQ(Heap::LoadMapValue(map, std::int64_t{1}).AsInteger(), 22);
      ASSERT_TRUE(heap.StoreMapValue(map, 1.0, Value::Integer(1)));
      EXPECT_EQ(Heap::LoadMapValue(map, 1.0).AsInteger(), 1);
      EXPECT_EQ(Heap::LoadMapValue(map, Value::Integer(1)).AsInteger(), 22);
      EXPECT_EQ(Heap::CollectionLength(map), kIntegerKeys + 2);
    }
    heap.Collect();
    EXPECT_EQ(Heap::LoadMapValue(map, -nan).AsInteger(), 4);
    EXPECT_EQ(Heap::LoadMapValue(map, -0.0).AsInteger(), 3);
    ASSERT_TRUE(Heap::ClearCollection(map));
    ASSERT_TRUE(heap.StoreMapValue(map, nan, Value::Integer(42)));
    EXPECT_EQ(Heap::LoadMapValue(map, nan).AsInteger(), 42);
    EXPECT_EQ(Heap::CollectionLength(map), 1U);
  }
}

TEST(CollectionTest, NestedStructMembershipSharesBoxedAndBorrowedHashState) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* inner = isolate.CreateClassLayout(
      1, std::array<std::uint32_t, 0>{},
      {
          .callable = {},
          .interfaces = {},
          .nominal = isolate.CreateNominalType(
              {.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}}),
          .field_declarations = {},
          .value_slots = {InlineSlotKind::Double},
      });
  const auto* outer = isolate.CreateClassLayout(
      2, std::array<std::uint32_t, 1>{0},
      {
          .callable = {},
          .interfaces = {},
          .nominal = isolate.CreateNominalType(
              {.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}}),
          .field_declarations = {},
          .value_slots = {InlineSlotKind::Dynamic, InlineSlotKind::Integer},
      });
  constexpr std::size_t kCollectionSlot = 4;
  std::array<Value, kCollectionSlot + 1> values;
  const RootRange roots(heap, values.data(), values.size());
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  values[0] = Value::Object(heap.AllocateInstance(*inner));
  ASSERT_NE(values[0].AsObject(), nullptr);
  ASSERT_TRUE(heap.SetField(*values[0].AsObject(), 0, Value::Double(nan)));
  values[1] = Value::Object(heap.AllocateInstance(*inner));
  ASSERT_NE(values[1].AsObject(), nullptr);
  ASSERT_TRUE(heap.SetField(*values[1].AsObject(), 0, Value::Double(-nan)));
  for (std::size_t index = 2; index < kCollectionSlot; ++index) {
    values[index] = Value::Object(heap.AllocateInstance(*outer));
    ASSERT_NE(values[index].AsObject(), nullptr);
    ASSERT_TRUE(heap.SetField(*values[index].AsObject(), 0, values[index - 2]));
    ASSERT_TRUE(heap.SetField(*values[index].AsObject(), 1, Value::Integer(42)));
  }
  const auto* nominal = &outer->nominal_type();
  for (const auto key_type : std::to_array<TypeConstraint>({
           {.kind = ValueKind::Object, .nominal = nominal},
           {.kind = ValueKind::Object, .nominal = nominal, .nullable = true},
           {.category = TypeConstraint::Category::Dynamic},
       })) {
    const auto* layout = isolate.CreateCollectionLayout({.keys = {.element = key_type}});
    values[kCollectionSlot] = Value::Object(heap.AllocateCollection(*layout));
    ASSERT_NE(values[kCollectionSlot].AsObject(), nullptr);
    auto& collection = *values[kCollectionSlot].AsObject();
    ASSERT_EQ(heap.InsertCollection(collection, values[2]), Insertion::Inserted);
    heap.Collect();
    const std::array fields{values[1], Value::Integer(42)};
    EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, *outer, fields));
    EXPECT_TRUE(Heap::HasTypedCollectionKey(collection, values[3]));
    EXPECT_EQ(heap.InsertCollection(collection, values[3]), Insertion::Existing);
    EXPECT_EQ(Heap::RemoveCollection(collection, values[3]), Removal::Removed);
    EXPECT_FALSE(Heap::HasTypedCollectionKey(collection, *outer, fields));
  }
}

TEST(CollectionTest, TracesLiveEntriesAndReclaimsRemovedCyclesAndBuffers) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const std::array<std::uint32_t, 1> references = {0};
  auto* instance = isolate.CreateClassLayout(1, references);
  const auto* layout = isolate.CreateCollectionLayout({
      .keys = {.element = {.kind = ValueKind::Object, .nominal = &instance->nominal_type()}},
      .values = ArrayLayout{.element = {.kind = ValueKind::String}},
  });
  std::array<Value, 3> values;
  RootRange roots(heap, values.data(), values.size());
  values.at(0) = Value::Object(heap.AllocateCollection(*layout));
  values.at(1) = Value::Object(heap.AllocateInstance(*instance));
  values.at(2) = Value::String(heap.AllocateString("payload"));
  ASSERT_TRUE(heap.SetField(*values.at(1).AsObject(), 0, values.at(0)));
  ASSERT_TRUE(heap.InsertCollection(*values.at(0).AsObject(), values.at(1), values.at(2)));
  const auto key = values.at(1);
  values.at(1) = Value::Null();
  values.at(2) = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 3U);
  ASSERT_EQ(Heap::RemoveCollection(*values.at(0).AsObject(), key), Removal::Removed);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
  values.at(0) = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

class CollectionBarrierTest : public testing::TestWithParam<GcPhase> {};

TEST_P(CollectionBarrierTest, SnapshotsPublishReferencesBeforeTheSourceIsCleared) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateCollectionLayout({
      .keys = {.element = {.kind = ValueKind::String}},
      .values = ArrayLayout{.element = {.kind = ValueKind::String}},
  });
  const auto* strings = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  std::array<Value, 3> values;
  const RootRange roots(heap, values.data(), values.size());
  values[0] = Value::Object(heap.AllocateCollection(*layout));
  values[1] = Value::Object(heap.AllocateArray(*strings, 1));
  values[2] = Value::Object(heap.AllocateArray(*strings, 1));
  ASSERT_NE(values[0].AsObject(), nullptr);
  ASSERT_NE(values[1].AsObject(), nullptr);
  ASSERT_NE(values[2].AsObject(), nullptr);
  const auto key = Value::String(heap.AllocateString("snapshot-key"));
  Value value;
  {
    const RootRange key_root(heap, &key, 1);
    value = Value::String(heap.AllocateString("snapshot-value"));
    ASSERT_TRUE(heap.InsertCollection(*values[0].AsObject(), key, value));
  }
  heap.StartCollection();
  if (GetParam() == GcPhase::Sweep) {
    test::FinishMarking(heap);
  }
  ASSERT_EQ(heap.phase(), GetParam());
  auto& collection = *values[0].AsObject();
  ASSERT_TRUE(heap.CopyCollection(collection, *values[1].AsObject(), CollectionProjection::Keys));
  ASSERT_TRUE(heap.CopyCollection(collection, *values[2].AsObject(), CollectionProjection::Values));
  ASSERT_TRUE(Heap::ClearCollection(collection));
  values[0] = Value::Null();
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 4U);
  EXPECT_EQ(heap.GetElement(*values[1].AsObject(), 0)->AsString(), key.AsString());
  EXPECT_EQ(heap.GetElement(*values[2].AsObject(), 0)->AsString(), value.AsString());
}

class SetCombinationTest : public testing::TestWithParam<SetOperation> {};

constexpr std::uint32_t kCombinationKeyCount = 64;
void InsertOverlappingStringKeys(Heap& heap, std::span<Value> values) {
  auto& left = *values.front().AsObject();
  auto& right = *values.subspan(1).front().AsObject();
  auto& key = values.subspan(2).front();
  for (std::uint32_t index = 0; index < kCombinationKeyCount; ++index) {
    key = Value::String(heap.AllocateString(std::to_string(index)));
    ASSERT_TRUE(heap.InsertCollection(left, key));
    key = Value::String(heap.AllocateString(std::to_string(index + (kCombinationKeyCount / 2))));
    ASSERT_TRUE(heap.InsertCollection(right, key));
  }
}

void DropInputSets(std::span<Value> values) {
  for (auto& value : values.first(2)) {
    ASSERT_TRUE(Heap::ClearCollection(*value.AsObject()));
    value = Value::Null();
  }
  values.subspan(2).front() = Value::Null();
}
TEST_P(SetCombinationTest, KeepsReferenceKeysAliveAcrossGrowthAndReturnsIndependentStorage) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* layout =
      isolate.CreateCollectionLayout({.keys = {.element = {.kind = ValueKind::String}}});
  std::array<Value, 4> values;
  RootRange roots(heap, values.data(), values.size());
  values.at(0) = Value::Object(heap.AllocateCollection(*layout));
  values.at(1) = Value::Object(heap.AllocateCollection(*layout));
  InsertOverlappingStringKeys(heap, values);
  const auto operation = GetParam();
  const auto combined =
      heap.CombineSets(*values.at(0).AsObject(), *values.at(1).AsObject(), operation);
  ASSERT_TRUE(combined);
  values.at(3) = Value::Object(*combined);
  const auto length = operation == SetOperation::Union
                          ? kCombinationKeyCount + (kCombinationKeyCount / 2)
                          : kCombinationKeyCount / 2;
  EXPECT_EQ(Heap::CollectionLength(**combined), length);
  DropInputSets(values);
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), length + 1);
  values.at(2) =
      Value::String(heap.AllocateString(operation == SetOperation::Intersection ? "32" : "0"));
  EXPECT_EQ(Heap::HasCollectionKey(**combined, values.at(2)), true);
}
TEST_P(SetCombinationTest, CombinesDirectAndHashedIntegerKeysAcrossIndexTransitions) {
  constexpr std::int64_t kOutOfRangeKey = 4096;
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* layout =
      isolate.CreateCollectionLayout({.keys = {.element = {.kind = ValueKind::Integer}}});
  std::array<Value, 3> values;
  const RootRange roots(heap, values.data(), values.size());
  values[0] = Value::Object(heap.AllocateCollection(*layout));
  values[1] = Value::Object(heap.AllocateCollection(*layout));
  for (const auto key : {0, 1, 2}) {
    ASSERT_TRUE(heap.InsertSetKey(*values[0].AsObject(), static_cast<std::int64_t>(key)));
  }
  for (const auto key : {std::int64_t{1}, kOutOfRangeKey, std::int64_t{-1}}) {
    ASSERT_TRUE(heap.InsertSetKey(*values[1].AsObject(), key));
  }
  for (std::size_t first = 0; first < 2; ++first) {
    const auto result =
        heap.CombineSets(*values[first].AsObject(), *values[1 - first].AsObject(), GetParam());
    ASSERT_TRUE(result);
    values[2] = Value::Object(*result);
    std::vector<std::int64_t> expected;
    if (GetParam() == SetOperation::Union) {
      expected = first == 0 ? std::vector<std::int64_t>{0, 1, 2, kOutOfRangeKey, -1}
                            : std::vector<std::int64_t>{1, kOutOfRangeKey, -1, 0, 2};
    } else if (GetParam() == SetOperation::Intersection) {
      expected = {1};
    } else {
      expected = first == 0 ? std::vector<std::int64_t>{0, 2}
                            : std::vector<std::int64_t>{kOutOfRangeKey, -1};
    }
    EXPECT_EQ(Heap::CollectionLength(**result), expected.size());
    auto iterator = Heap::IterateCollection(**result);
    ASSERT_TRUE(iterator);
    for (const auto key : expected) {
      EXPECT_TRUE(Heap::HasTypedCollectionKey(**result, key));
      const auto entry = iterator->Next();
      ASSERT_TRUE(entry);
      ASSERT_TRUE(entry->has_value());
      EXPECT_EQ(entry->value().key.AsInteger(), key);
    }
    const auto end = iterator->Next();
    ASSERT_TRUE(end);
    EXPECT_FALSE(*end);
  }
}

INSTANTIATE_TEST_SUITE_P(OrderedReferenceKeys,
                         SetCombinationTest,
                         testing::Values(SetOperation::Union,
                                         SetOperation::Intersection,
                                         SetOperation::Difference));

TEST_P(CollectionBarrierTest, ProtectsNewEdgesDuringIncrementalCollection) {
  const auto phase = GetParam();
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout =
      isolate.CreateCollectionLayout({.keys = {.element = {.kind = ValueKind::String}}});
  std::array<Value, 2> values;
  RootRange roots(heap, values.data(), values.size());
  values.at(0) = Value::Object(heap.AllocateCollection(*layout));
  values.at(1) = Value::String(heap.AllocateString("seed"));
  auto& set = *values.at(0).AsObject();
  ASSERT_TRUE(heap.InsertCollection(set, values.at(1)));
  ASSERT_TRUE(Heap::ClearCollection(set));
  values.at(1) = Value::Null();
  const auto candidate = Value::String(heap.AllocateString("survivor"));
  ASSERT_NE(heap.AllocateString("garbage"), nullptr);
  heap.StartCollection();
  heap.Step(1);
  if (phase == GcPhase::Sweep) {
    heap.Step(1);
  }
  ASSERT_EQ(heap.phase(), phase);
  ASSERT_TRUE(heap.InsertCollection(set, candidate));
  heap.FinishCollection();
  EXPECT_TRUE(*Heap::HasCollectionKey(set, candidate));
}

INSTANTIATE_TEST_SUITE_P(MarkingAndSweeping,
                         CollectionBarrierTest,
                         testing::Values(GcPhase::Mark, GcPhase::Sweep));

}  // namespace
}  // namespace vela::runtime
