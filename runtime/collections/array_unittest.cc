#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>

#include "gtest/gtest.h"

#include "base/builtin.h"
#include "base/execution_status.h"
#include "base/inline_layout.h"
#include "runtime/collections/array_operations.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/element_storage.h"
#include "runtime/heap/field_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/testing/gc_test_support.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

template <std::size_t GcThreshold>
struct IntegerArrayFixture : public testing::Test {
  Isolate isolate{GcThreshold};
  Heap& heap = isolate.heap();
  const ArrayLayout* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
};

using IntegerArrayRangeTest = IntegerArrayFixture<1>;
using MutableIntegerArrayRangeTest = IntegerArrayFixture<kDefaultGcThreshold>;
using ArraySortTest = IntegerArrayFixture<1>;
using ArrayIncludesTest = IntegerArrayFixture<1>;
using MapResultArrayTest = IntegerArrayFixture<1>;

class InlineArrayFillTest : public testing::TestWithParam<GcPhase> {};

TEST_P(InlineArrayFillTest, CopiesReferenceLeavesAndRetainsThemAcrossIncrementalCollection) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const std::array<std::uint32_t, 1> reference_fields{0};
  const auto* item = isolate.CreateClassLayout(
      2, reference_fields,
      {
          .callable = {},
          .interfaces = {},
          .nominal = isolate.CreateNominalType({
              .kind = NominalKind::Struct,
              .interfaces = {},
              .declaration = {},
          }),
          .field_declarations = {},
          .value_slots = {InlineSlotKind::String, InlineSlotKind::Integer},
      });
  const auto* layout = isolate.CreateArrayLayout({
      .element = {.kind = ValueKind::Object, .nominal = &item->nominal_type(), .nullable = true},
      .value_layout = item,
  });
  auto* text = heap.AllocateString("retained");
  const auto source = Value::Object(heap.AllocateInstance(*item));
  ASSERT_TRUE(heap.SetField(*source.AsObject(), 0, Value::String(text)));
  ASSERT_TRUE(heap.SetField(*source.AsObject(), 1, Value::Integer(42)));
  const auto array = Value::Object(heap.AllocateArray(*layout, 4));
  const RootRange roots(heap, &array, 1);
  heap.StartCollection();
  if (GetParam() == GcPhase::Sweep) {
    test::FinishMarking(heap);
  }
  ASSERT_EQ(heap.phase(), GetParam());
  ASSERT_TRUE(heap.FillArray(*array.AsObject(), source, 1, 3));
  const auto bytes = heap.allocated_bytes();
  heap.SetAllocationCountLimit(0);
  const std::array arguments{array, source, Value::Integer(1)};
  const auto included = ExecuteArrayBuiltin(Builtin::ArrayIncludes, arguments, heap);
  ASSERT_TRUE(included);
  EXPECT_TRUE(included->AsBoolean());
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 2U);
  heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  const auto copied = heap.GetElement(*array.AsObject(), 2);
  ASSERT_TRUE(copied);
  EXPECT_EQ(Heap::LoadField(*copied->AsObject(), 0).AsString(), text);
  EXPECT_EQ(Heap::LoadField(*copied->AsObject(), 1).AsInteger(), 42);
  EXPECT_TRUE(heap.GetElement(*array.AsObject(), 0)->IsNull());
  EXPECT_TRUE(heap.GetElement(*array.AsObject(), 3)->IsNull());
}

INSTANTIATE_TEST_SUITE_P(MarkingAndSweeping,
                         InlineArrayFillTest,
                         testing::Values(GcPhase::Mark, GcPhase::Sweep));

TEST(ValueEqualityTest, SameValueZeroKeepsKindsAndChangesOnlyNaNEquality) {
  const auto nan = Value::Double(std::numeric_limits<double>::quiet_NaN());
  const auto zero = Value::Double(0.0);
  const auto negative_zero = Value::Double(-0.0);
  EXPECT_FALSE(IsEqualValue(nan, nan));
  EXPECT_TRUE(IsSameValueZero(nan, nan));
  EXPECT_TRUE(IsEqualValue(zero, negative_zero));
  EXPECT_TRUE(IsSameValueZero(zero, negative_zero));
  EXPECT_FALSE(IsSameValueZero(Value::Integer(0), zero));
  EXPECT_FALSE(IsSameValueZero(Value::Boolean(false), Value::Integer(0)));
  EXPECT_FALSE(IsSameValueZero(Value::Null(), zero));
}

TEST(ValueEqualityTest, StructModesPreserveNanNonreflexivityNominalIdentityAndScalarFields) {
  constexpr std::size_t kOrdinarySlot = 5;
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto create_type = [&] {
    return isolate.CreateClassLayout(
        2, std::array<std::uint32_t, 1>{1},
        {
            .callable = {},
            .interfaces = {},
            .nominal = isolate.CreateNominalType(
                {.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}}),
            .field_declarations = {},
            .value_slots = {InlineSlotKind::Double, InlineSlotKind::String},
        });
  };
  const auto* type = create_type();
  const auto* other_type = create_type();
  const auto* ordinary = isolate.CreateClassLayout(0, {});
  std::array<Value, kOrdinarySlot + 1> values;
  const RootRange roots(heap, values.data(), values.size());
  values[0] = Value::String(heap.AllocateString("same"));
  values[1] = Value::String(heap.AllocateString("same"));
  values[2] = Value::Object(heap.AllocateInstance(*type));
  values[3] = Value::Object(heap.AllocateInstance(*type));
  values[4] = Value::Object(heap.AllocateInstance(*other_type));
  values[kOrdinarySlot] = Value::Object(heap.AllocateInstance(*ordinary));
  const auto nan = Value::Double(std::numeric_limits<double>::quiet_NaN());
  for (std::size_t index = 2; index < kOrdinarySlot; ++index) {
    ASSERT_TRUE(heap.SetField(*values[index].AsObject(), 0, nan));
    ASSERT_TRUE(heap.SetField(*values[index].AsObject(), 1, values[index % 2]));
  }
  EXPECT_TRUE(IsEqualValue(values[0], values[1]));
  EXPECT_TRUE(IsSameValueZero(values[0], values[1]));
  EXPECT_FALSE(IsEqualValue(values[2], values[2]));
  EXPECT_FALSE(IsEqualObject(*values[2].AsObject(), *values[2].AsObject()));
  EXPECT_FALSE(IsEqualValue(values[2], values[3]));
  EXPECT_TRUE(IsSameValueZero(values[2], values[2]));
  EXPECT_TRUE(IsSameValueZero(values[2], values[3]));
  EXPECT_FALSE(IsSameValueZero(values[2], values[4]));
  EXPECT_FALSE(IsSameValueZero(values[2], values[kOrdinarySlot]));
  EXPECT_TRUE(IsEqualValue(values[kOrdinarySlot], values[kOrdinarySlot]));
  ASSERT_TRUE(heap.SetField(*values[2].AsObject(), 0, Value::Double(-0.0)));
  ASSERT_TRUE(heap.SetField(*values[3].AsObject(), 0, Value::Double(0.0)));
  EXPECT_TRUE(IsEqualValue(values[2], values[3]));
  EXPECT_TRUE(IsSameValueZero(values[2], values[3]));
  ASSERT_TRUE(heap.SetField(*values[3].AsObject(), 1, Value::Null()));
  EXPECT_FALSE(IsEqualValue(values[2], values[3]));
  EXPECT_FALSE(IsSameValueZero(values[2], values[3]));
}

TEST_F(ArrayIncludesTest, RejectsNonArrayReceiversAtTheBuiltinBoundary) {
  const auto* object_layout = isolate.CreateClassLayout(0, {});
  const auto receiver = Value::Object(heap.AllocateInstance(*object_layout));
  ASSERT_NE(receiver.AsObject(), nullptr);
  const RootRange roots(heap, &receiver, 1);
  const std::array arguments{receiver, Value::Integer(42), Value::Integer(0)};
  const auto result = ExecuteArrayBuiltin(Builtin::ArrayIncludes, arguments, heap);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error(), ExecutionStatus::TypeError);
}

TEST_F(ArrayIncludesTest, TaggedDoubleSearchChecksKindsBlocksTailsAndSignedZero) {
  const auto* tagged =
      isolate.CreateArrayLayout({.element = {.category = TypeConstraint::Category::Dynamic}});
  constexpr std::uint32_t kCount = 19;
  constexpr double kNeedle = -42.5;
  const auto receiver = Value::Object(heap.AllocateArray(*tagged, kCount));
  ASSERT_NE(receiver.AsObject(), nullptr);
  const RootRange root(heap, &receiver, 1);
  auto& array = *receiver.AsObject();
  ASSERT_TRUE(
      heap.FillArray(array, Value::Integer(std::bit_cast<std::int64_t>(kNeedle)), 0, kCount));
  const auto expect = [&](double target, std::int64_t start, bool expected) {
    const std::array arguments{receiver, Value::Double(target), Value::Integer(start)};
    const auto result = ExecuteArrayBuiltin(Builtin::ArrayIncludes, arguments, heap);
    ASSERT_TRUE(result);
    EXPECT_EQ(result->AsBoolean(), expected);
  };
  ASSERT_NO_FATAL_FAILURE(expect(kNeedle, 0, false));
  for (const auto position : {0U, 7U, 8U, 16U, kCount - 1}) {
    ASSERT_TRUE(heap.SetElement(array, position, Value::Double(kNeedle)));
    ASSERT_NO_FATAL_FAILURE(expect(kNeedle, 0, true));
    ASSERT_NO_FATAL_FAILURE(expect(kNeedle, position + 1, false));
    ASSERT_TRUE(heap.SetElement(array, position, Value::Null()));
  }
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  ASSERT_TRUE(heap.SetElement(array, kCount - 2, Value::Double(-0.0)));
  ASSERT_TRUE(heap.SetElement(array, kCount - 1, Value::Double(nan)));
  ASSERT_NO_FATAL_FAILURE(expect(0.0, -2, true));
  ASSERT_NO_FATAL_FAILURE(expect(nan, -1, true));
}

TEST_F(ArrayIncludesTest, DoesNotAllocateMutateOrInvalidateIntegerRanges) {
  const auto array = Value::Object(heap.AllocateArray(*layout, 4));
  ASSERT_NE(array.AsObject(), nullptr);
  const RootRange roots(heap, &array, 1);
  auto& object = *array.AsObject();
  ASSERT_TRUE(heap.SetElement(object, 0, Value::Integer(42)));
  const auto mutation = Heap::ArrayMutation(object);
  const auto bytes = heap.allocated_bytes();
  heap.SetAllocationCountLimit(0);
  const std::array arguments{array, Value::Integer(42), Value::Integer(0)};
  const auto result = ExecuteArrayBuiltin(Builtin::ArrayIncludes, arguments, heap);
  ASSERT_TRUE(result);
  EXPECT_TRUE(result->AsBoolean());
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  EXPECT_EQ(Heap::ArrayMutation(object), mutation);
  EXPECT_EQ(internal::ArrayBuffer(object).integer_range,
            internal::IntegerArrayRange::Nonnegative31);
  const std::array invalid{array, Value::Boolean(true), Value::Integer(0)};
  const auto failed = ExecuteArrayBuiltin(Builtin::ArrayIncludes, invalid, heap);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ExecutionStatus::TypeError);
}

TEST_F(MapResultArrayTest, LeavesIntegerStorageUninitializedUntilEachResultIsWritten) {
  constexpr std::array<std::int64_t, 4> kValues{42, -7, 0, 19};
  const auto array = Value::Object(heap.AllocateMapResultArray(*layout, kValues.size()));
  ASSERT_NE(array.AsObject(), nullptr);
  const RootRange root(heap, &array, 1);
  auto& object = *array.AsObject();
  EXPECT_EQ(Heap::ArrayLength(object), kValues.size());
  EXPECT_EQ(internal::ArrayBuffer(object).integer_range, internal::IntegerArrayRange::Unknown);
  for (std::uint32_t index = 0; index < kValues.size(); ++index) {
    ASSERT_TRUE(heap.SetElement(object, index, Value::Integer(kValues[index])));
  }
  for (std::uint32_t index = 0; index < kValues.size(); ++index) {
    const auto value = heap.GetElement(object, index);
    ASSERT_TRUE(value);
    EXPECT_EQ(value->AsInteger(), kValues[index]);
  }
  EXPECT_EQ(internal::ArrayBuffer(object).integer_range, internal::IntegerArrayRange::Unknown);
}

TEST(RecordArrayTest, AppendsWholeRecordsAndPreservesStateWhenGrowthFails) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  constexpr std::uint32_t kFields = 6;
  const auto* record = isolate.CreateClassLayout(kFields, {});
  const auto* layout = isolate.CreateArrayLayout({
      .element = {.kind = ValueKind::Object, .nominal = &record->nominal_type()},
      .record_fields = kFields,
  });
  const Value array_root = Value::Object(heap.AllocateArray(*layout, 0));
  ASSERT_NE(array_root.AsObject(), nullptr);
  const RootRange array_roots(heap, &array_root, 1);
  const Value value_root = Value::Object(heap.AllocateInstance(*record));
  ASSERT_NE(value_root.AsObject(), nullptr);
  const RootRange value_roots(heap, &value_root, 1);
  auto& array = *array_root.AsObject();
  auto& value = *value_root.AsObject();
  for (std::uint32_t field = 0; field < kFields; ++field) {
    ASSERT_TRUE(heap.SetField(value, field, Value::Double(static_cast<double>(field) + 0.5)));
  }
  const auto capacity = *Heap::ArrayCapacity(array);
  for (std::uint32_t index = 0; index < capacity; ++index) {
    ASSERT_EQ(heap.PushRecordArray(array, value), index + 1);
  }
  const auto mutation = Heap::ArrayMutation(array);
  const auto bytes = heap.allocated_bytes();
  heap.ResetAllocationStatistics();
  heap.SetAllocationCountLimit(0);
  const auto failed = heap.PushRecordArray(array, value);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ArrayAccessError::OutOfMemory);
  EXPECT_EQ(Heap::ArrayLength(array), capacity);
  EXPECT_EQ(Heap::ArrayMutation(array), mutation);
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  ASSERT_EQ(heap.PushRecordArray(array, value), capacity + 1);
  heap.Collect();
  const auto storage = internal::ArrayBytes(array, *layout);
  const auto fields = ElementSlots<double>(storage);
  for (std::uint32_t index = 0; index <= capacity; ++index) {
    for (std::uint32_t field = 0; field < kFields; ++field) {
      EXPECT_EQ(fields[(index * kFields) + field], static_cast<double>(field) + 0.5);
    }
  }
  ASSERT_TRUE(heap.ClearArray(array));
  EXPECT_EQ(Heap::ArrayLength(array), 0U);
  EXPECT_FALSE(layout->HasReferences());
  EXPECT_EQ(layout->element_size(), kFields * FieldStorage::kPayloadBytes);
}

TEST_F(IntegerArrayRangeTest, MutationsAndFailedWritesOnlyWeakenTheRange) {
  Value value = Value::Object(heap.AllocateArray(*layout, 2));
  ASSERT_NE(value.AsObject(), nullptr);
  const RootRange root(heap, &value, 1);
  auto& array = *value.AsObject();
  auto& range = internal::ArrayBuffer(array).integer_range;
  EXPECT_EQ(range, internal::IntegerArrayRange::Nonnegative31);
  ASSERT_TRUE(heap.ReserveArray(array, 128));
  ASSERT_TRUE(heap.SetElement(array, 0, Value::Integer(42)));
  ASSERT_TRUE(heap.PushArray(array, Value::Integer(std::numeric_limits<std::int32_t>::max())));
  ASSERT_TRUE(heap.ReverseArray(array));
  ASSERT_TRUE(heap.PopArray(array));
  ASSERT_TRUE(heap.ShiftArray(array));
  EXPECT_EQ(range, internal::IntegerArrayRange::Nonnegative31);
  EXPECT_FALSE(heap.SetElement(array, 99, Value::Integer(-1)));
  EXPECT_FALSE(heap.SetElement(array, 0, Value::Null()));
  ASSERT_TRUE(heap.FillArray(array, Value::Integer(-1), 0, 0));
  EXPECT_EQ(range, internal::IntegerArrayRange::Nonnegative31);
  ASSERT_TRUE(heap.SetElement(array, 0, Value::Integer(-1)));
  EXPECT_EQ(range, internal::IntegerArrayRange::Signed32);
  ASSERT_TRUE(heap.ClearArray(array));
  ASSERT_TRUE(heap.PushArray(array, Value::Integer(1)));
  EXPECT_EQ(range, internal::IntegerArrayRange::Signed32);
  Value filled = Value::Object(heap.AllocateArray(*layout, 2));
  ASSERT_NE(filled.AsObject(), nullptr);
  const RootRange filled_root(heap, &filled, 1);
  ASSERT_TRUE(heap.FillArray(*filled.AsObject(),
                             Value::Integer(std::numeric_limits<std::int64_t>::max()), 0, 2));
  EXPECT_EQ(internal::ArrayBuffer(*filled.AsObject()).integer_range,
            internal::IntegerArrayRange::Unknown);
  Value appended = Value::Object(heap.AllocateArray(*layout, 0));
  ASSERT_NE(appended.AsObject(), nullptr);
  const RootRange appended_root(heap, &appended, 1);
  ASSERT_TRUE(heap.PushArray(
      *appended.AsObject(),
      Value::Integer(static_cast<std::int64_t>(std::numeric_limits<std::int32_t>::max()) + 1)));
  EXPECT_EQ(internal::ArrayBuffer(*appended.AsObject()).integer_range,
            internal::IntegerArrayRange::Unknown);
}

TEST_F(IntegerArrayRangeTest, SignedEndpointsInvalidateExactlyOutsideTheCertifiedDomain) {
  constexpr auto kMaximum = std::numeric_limits<std::int32_t>::max();
  constexpr auto kMinimum = std::numeric_limits<std::int32_t>::min();
  constexpr std::array<std::int64_t, 8> kValues{
      std::numeric_limits<std::int64_t>::min(),
      static_cast<std::int64_t>(kMinimum) - 1,
      kMinimum,
      -1,
      0,
      kMaximum,
      static_cast<std::int64_t>(kMaximum) + 1,
      std::numeric_limits<std::int64_t>::max(),
  };
  for (const auto integer : kValues) {
    SCOPED_TRACE(integer);
    Value value = Value::Object(heap.AllocateArray(*layout, 1));
    ASSERT_NE(value.AsObject(), nullptr);
    const RootRange root(heap, &value, 1);
    auto& array = *value.AsObject();
    ASSERT_TRUE(heap.SetElement(array, 0, Value::Integer(integer)));
    auto expected = internal::IntegerArrayRange::Unknown;
    if (integer >= kMinimum && integer <= kMaximum) {
      expected = integer < 0 ? internal::IntegerArrayRange::Signed32
                             : internal::IntegerArrayRange::Nonnegative31;
    }
    EXPECT_EQ(internal::ArrayBuffer(array).integer_range, expected);
  }
}

TEST_F(MutableIntegerArrayRangeTest, MutableViewsCannotBeRecertifiedByNarrowWrites) {
  Value value = Value::Object(heap.AllocateArray(*layout, 2));
  ASSERT_NE(value.AsObject(), nullptr);
  const RootRange root(heap, &value, 1);
  auto& array = *value.AsObject();
  const auto elements = Heap::IntegerElements(array);
  ASSERT_TRUE(elements);
  ASSERT_TRUE(heap.FillArray(array, Value::Integer(1), 0, 2));
  ASSERT_TRUE(heap.SetElement(array, 0, Value::Integer(42)));
  EXPECT_EQ(internal::ArrayBuffer(array).integer_range, internal::IntegerArrayRange::Unknown);
  elements->back() = std::numeric_limits<std::int64_t>::max();
  EXPECT_EQ(heap.GetElement(array, 1)->AsInteger(), std::numeric_limits<std::int64_t>::max());
  const auto* nullable =
      isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer, .nullable = true}});
  auto* tagged = heap.AllocateArray(*nullable, 1);
  ASSERT_NE(tagged, nullptr);
  EXPECT_EQ(internal::ArrayBuffer(*tagged).integer_range, internal::IntegerArrayRange::Unknown);
}

TEST_F(IntegerArrayRangeTest, SlicesAndSplicesPropagateOnlyExistingProofs) {
  constexpr std::size_t kRetainedArrays = 5;
  std::array<Value, kRetainedArrays> values;
  const RootRange roots(heap, values.data(), values.size());
  values[0] = Value::Object(heap.AllocateArray(*layout, 2));
  ASSERT_NE(values[0].AsObject(), nullptr);
  auto& source = *values[0].AsObject();
  ASSERT_TRUE(heap.FillArray(source, Value::Integer(42), 0, 2));
  const auto copied = heap.SliceArray(source, 0, 2);
  ASSERT_TRUE(copied);
  values[1] = Value::Object(*copied);
  values[2] = Value::Object(heap.AllocateArray(*layout, 0));
  ASSERT_NE(values[2].AsObject(), nullptr);
  auto& target = *values[2].AsObject();
  ASSERT_TRUE(heap.ReplaceArrayRange(target, 0, 0, source));
  EXPECT_EQ(internal::ArrayBuffer(target).integer_range,
            internal::IntegerArrayRange::Nonnegative31);
  ASSERT_TRUE(heap.SetElement(source, 0, Value::Integer(-1)));
  ASSERT_TRUE(heap.ReplaceArrayRange(target, 1, 0, source));
  EXPECT_EQ(internal::ArrayBuffer(target).integer_range, internal::IntegerArrayRange::Signed32);
  const auto signed_slice = heap.SliceArray(target, 1, 2);
  ASSERT_TRUE(signed_slice);
  EXPECT_EQ(internal::ArrayBuffer(**signed_slice).integer_range,
            internal::IntegerArrayRange::Signed32);
  EXPECT_EQ(heap.GetElement(**signed_slice, 0)->AsInteger(), -1);
  const auto elements = Heap::IntegerElements(source);
  ASSERT_TRUE(elements);
  elements->front() = std::numeric_limits<std::int64_t>::max();
  ASSERT_TRUE(heap.ReplaceArrayRange(target, 0, 2, source));
  EXPECT_EQ(internal::ArrayBuffer(target).integer_range, internal::IntegerArrayRange::Unknown);
  const auto uncertain = heap.SliceArray(source, 1, 2);
  ASSERT_TRUE(uncertain);
  values[3] = Value::Object(*uncertain);
  EXPECT_EQ(internal::ArrayBuffer(**uncertain).integer_range, internal::IntegerArrayRange::Unknown);
  values[4] = Value::Object(heap.AllocateArray(*layout, 0));
  ASSERT_NE(values[4].AsObject(), nullptr);
  ASSERT_TRUE(Heap::IntegerElements(*values[4].AsObject()));
  auto& independent = *values[1].AsObject();
  ASSERT_TRUE(heap.ReplaceArrayRange(independent, 0, 0, *values[4].AsObject()));
  EXPECT_EQ(internal::ArrayBuffer(independent).integer_range,
            internal::IntegerArrayRange::Nonnegative31);
  EXPECT_EQ(heap.GetElement(independent, 0)->AsInteger(), 42);
}

TEST(ArrayAccessTest, PreservesReceiverIndexAndValueErrorPrecedence) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto* record = isolate.CreateClassLayout(0, {});
  auto* object = heap.AllocateInstance(*record);
  ASSERT_NE(object, nullptr);
  EXPECT_EQ(heap.GetElement(*object, 0).error(), ArrayAccessError::NotArray);
  EXPECT_EQ(heap.SetElement(*object, 0, Value::Null()).error(), ArrayAccessError::NotArray);
  EXPECT_EQ(heap.ShiftArray(*object).error(), ArrayAccessError::NotArray);
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  auto* array = heap.AllocateArray(*layout, 1);
  ASSERT_NE(array, nullptr);
  ASSERT_TRUE(heap.SetElement(*array, 0, Value::Integer(42)));
  EXPECT_EQ(heap.GetElement(*array, 1).error(), ArrayAccessError::OutOfBounds);
  EXPECT_EQ(heap.SetElement(*array, 1, Value::Null()).error(), ArrayAccessError::OutOfBounds);
  EXPECT_EQ(heap.FillArray(*array, Value::Null(), 1, 2).error(),
            ArrayAccessError::ElementTypeMismatch);
  EXPECT_EQ(Heap::ArrayLength(*array), 1U);
  EXPECT_EQ(heap.GetElement(*array, 0)->AsInteger(), 42);
}

TEST_F(ArraySortTest, AllocationFailurePreservesInputAndPermutationCyclesWriteEveryValue) {
  const auto* tagged =
      isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer, .nullable = true}});
  Value value = Value::Object(heap.AllocateArray(*tagged, 3));
  const RootRange root(heap, &value, 1);
  auto& array = *value.AsObject();
  const std::array<std::int64_t, 3> original{3, 1, 2};
  for (std::uint32_t index = 0; index < original.size(); ++index) {
    ASSERT_TRUE(heap.SetElement(array, index, Value::Integer(original[index])));
  }
  const auto bytes = heap.allocated_bytes();
  heap.ResetAllocationStatistics();
  heap.SetAllocationCountLimit(1);
  const auto failed = ExecuteArrayBuiltin(Builtin::ArraySortDefault, std::span(&value, 1), heap);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ExecutionStatus::OutOfMemory);
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  for (std::uint32_t index = 0; index < original.size(); ++index) {
    EXPECT_EQ(heap.GetElement(array, index)->AsInteger(), original[index]);
  }
  heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  ASSERT_TRUE(ExecuteArrayBuiltin(Builtin::ArraySortDefault, std::span(&value, 1), heap));
  for (std::uint32_t index = 0; index < original.size(); ++index) {
    EXPECT_EQ(heap.GetElement(array, index)->AsInteger(), index + 1);
  }
}

TEST_F(ArraySortTest, DefaultIntegerOrderMatchesDecimalTextAcrossPrefixesAndSignedExtremes) {
  constexpr auto kMaximum = std::numeric_limits<std::int64_t>::max();
  constexpr auto kMinimum = std::numeric_limits<std::int64_t>::min();
  constexpr auto kValues = std::to_array<std::int64_t>({
      kMaximum,
      kMinimum,
      -1,
      0,
      11,
      -11,
      1,
      100,
      10,
      -100,
      -10,
      1,
      kMaximum / 10,
      kMaximum - 1,
      kMinimum + 1,
      kMinimum / 10,
      1000000000000000001,
      1000000000000000000,
  });
  std::array<std::string, kValues.size()> expected;
  std::ranges::transform(kValues, expected.begin(),
                         [](auto value) { return std::to_string(value); });
  std::ranges::sort(expected);
  const auto input = Value::Object(heap.AllocateArray(*layout, kValues.size()));
  const RootRange root(heap, &input, 1);
  auto& array = *input.AsObject();
  for (std::uint32_t index = 0; index < kValues.size(); ++index) {
    ASSERT_TRUE(heap.SetElement(array, index, Value::Integer(kValues[index])));
  }
  heap.SetAllocationCountLimit(0);
  const auto failed = ExecuteArrayBuiltin(Builtin::ArraySortDefault, std::span(&input, 1), heap);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ExecutionStatus::OutOfMemory);
  for (std::uint32_t index = 0; index < kValues.size(); ++index) {
    EXPECT_EQ(heap.GetElement(array, index)->AsInteger(), kValues[index]);
  }
  heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  const auto sorted = ExecuteArrayBuiltin(Builtin::ArraySortDefault, std::span(&input, 1), heap);
  ASSERT_TRUE(sorted);
  EXPECT_EQ(sorted->AsObject(), &array);
  for (std::uint32_t index = 0; index < expected.size(); ++index) {
    EXPECT_EQ(std::to_string(heap.GetElement(array, index)->AsInteger()), expected[index]);
  }
}

TEST_F(IntegerArrayRangeTest, IntegerFilterPreservesOrderAcrossFullBlocksAndTheTail) {
  constexpr auto kMinimum = std::numeric_limits<std::int64_t>::min();
  constexpr auto kMaximum = std::numeric_limits<std::int64_t>::max();
  constexpr auto kValues = std::to_array<std::int64_t>({
      kMinimum,
      9,
      -7,
      0,
      4,
      5,
      -3,
      6,
      kMaximum,
      7,
      1,
      -8,
  });
  constexpr auto kExpected = std::to_array<std::int64_t>({42, -7, 0, -3, 1, -8});
  auto* input = heap.AllocateArray(*layout, kValues.size());
  ASSERT_NE(input, nullptr);
  std::array roots{Value::Object(input), Value::Null()};
  const RootRange rooted(heap, roots.data(), roots.size());
  auto* result = heap.AllocateReservedArray(*layout, kValues.size());
  ASSERT_NE(result, nullptr);
  roots.back() = Value::Object(result);
  auto& source = *input;
  auto& output = *result;
  for (std::uint32_t index = 0; index < kValues.size(); ++index) {
    ASSERT_TRUE(heap.SetElement(source, index, Value::Integer(kValues[index])));
  }
  ASSERT_TRUE(heap.PushArray(output, Value::Integer(kExpected.front())));
  const auto next = Heap::FilterIntegerRange(source, 1, output, 4);
  ASSERT_TRUE(next);
  EXPECT_EQ(*next, kValues.size());
  ASSERT_EQ(Heap::ArrayLength(output), kExpected.size());
  for (std::uint32_t index = 0; index < kExpected.size(); ++index) {
    EXPECT_EQ(heap.GetElement(output, index)->AsInteger(), kExpected[index]);
  }
  const auto mutation = Heap::ArrayMutation(output);
  ASSERT_TRUE(mutation);
  EXPECT_EQ(*mutation, kExpected.size());
  const auto failed = Heap::FilterIntegerRange(source, 0, output, kMinimum);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ArrayAccessError::OutOfBounds);
  EXPECT_EQ(Heap::ArrayMutation(output), mutation);
}

TEST_F(ArraySortTest, IntegerOrdersPreserveFullDomainDuplicatesAndReceiverIdentity) {
  constexpr std::array<std::int64_t, 8> kValues{
      0,
      std::numeric_limits<std::int64_t>::max(),
      -1,
      42,
      std::numeric_limits<std::int64_t>::min(),
      0,
      -1,
      42,
  };
  constexpr std::array<std::int64_t, 8> kSorted{
      std::numeric_limits<std::int64_t>::min(), -1, -1, 0, 0, 42, 42,
      std::numeric_limits<std::int64_t>::max(),
  };
  Value value = Value::Object(heap.AllocateArray(*layout, kValues.size()));
  ASSERT_FALSE(value.IsNull());
  const RootRange root(heap, &value, 1);
  auto& array = *value.AsObject();
  for (std::uint32_t index = 0; index < kValues.size(); ++index) {
    ASSERT_TRUE(heap.SetElement(array, index, Value::Integer(kValues[index])));
  }
  const auto fits = ExecuteIntegerArrayOrder(Builtin::ArrayIntegerDifferencesFit, array);
  ASSERT_TRUE(fits);
  EXPECT_FALSE(fits->AsBoolean());
  for (const auto builtin : {Builtin::ArraySortIntAscending, Builtin::ArraySortIntDescending}) {
    const auto sorted = ExecuteIntegerArrayOrder(builtin, array);
    ASSERT_TRUE(sorted);
    EXPECT_EQ(sorted->AsObject(), &array);
    for (std::uint32_t index = 0; index < kSorted.size(); ++index) {
      const auto expected = builtin == Builtin::ArraySortIntAscending
                                ? kSorted[index]
                                : kSorted[kSorted.size() - index - 1];
      EXPECT_EQ(heap.GetElement(array, index)->AsInteger(), expected);
    }
  }
}

TEST_F(ArraySortTest, PreservesCertifiedRangesWithoutRecertifyingEscapedViews) {
  Value value = Value::Object(heap.AllocateArray(*layout, 3));
  ASSERT_NE(value.AsObject(), nullptr);
  const RootRange root(heap, &value, 1);
  auto& array = *value.AsObject();
  auto& range = internal::ArrayBuffer(array).integer_range;
  ASSERT_TRUE(heap.SetElement(array, 0, Value::Integer(42)));
  ASSERT_TRUE(heap.SetElement(array, 1, Value::Integer(1)));
  for (const auto builtin : {Builtin::ArraySortIntAscending, Builtin::ArraySortIntDescending}) {
    ASSERT_TRUE(ExecuteIntegerArrayOrder(builtin, array));
    EXPECT_EQ(range, internal::IntegerArrayRange::Nonnegative31);
  }
  const auto exposed = Heap::IntegerElements(array);
  ASSERT_TRUE(exposed);
  ASSERT_TRUE(ExecuteIntegerArrayOrder(Builtin::ArraySortIntAscending, array));
  EXPECT_EQ(range, internal::IntegerArrayRange::Unknown);
  exposed->front() = -1;
  ASSERT_TRUE(ExecuteIntegerArrayOrder(Builtin::ArraySortIntDescending, array));
  EXPECT_EQ(range, internal::IntegerArrayRange::Unknown);
  EXPECT_EQ(heap.GetElement(array, 2)->AsInteger(), -1);
}

TEST_F(ArraySortTest, IntegerOrdersAcceptEmptyArraysAndRejectTaggedStorage) {
  for (const auto nullable : {false, true}) {
    const auto* selected_layout =
        isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer, .nullable = nullable}});
    Value value = Value::Object(heap.AllocateArray(*selected_layout, 0));
    ASSERT_FALSE(value.IsNull());
    const RootRange root(heap, &value, 1);
    auto& array = *value.AsObject();
    for (const auto builtin : {
             Builtin::ArraySortIntAscending,
             Builtin::ArraySortIntDescending,
             Builtin::ArrayIntegerDifferencesFit,
         }) {
      const auto result = ExecuteIntegerArrayOrder(builtin, array);
      if (nullable) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), ExecutionStatus::TypeError);
      } else {
        ASSERT_TRUE(result);
        if (builtin == Builtin::ArrayIntegerDifferencesFit) {
          EXPECT_TRUE(result->AsBoolean());
        } else {
          EXPECT_EQ(result->AsObject(), &array);
        }
      }
    }
  }
}

TEST(NullableArrayTest, StoresTaggedPrimitiveValuesWithoutConvertingThem) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* integers =
      isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer, .nullable = true}});
  constexpr std::size_t kLength = 1024;
  auto* array = heap.AllocateArray(*integers, kLength);
  ASSERT_NE(array, nullptr);
  const auto header_bytes = heap.allocated_bytes() - (kLength * sizeof(Value));
  EXPECT_GE(header_bytes, sizeof(HeapObject));
  EXPECT_LT(header_bytes, kLength);
  EXPECT_TRUE(heap.GetElement(*array, 0)->IsNull());
  ASSERT_TRUE(heap.SetElement(*array, 0, Value::Integer(42)));
  EXPECT_EQ(heap.GetElement(*array, 0)->AsInteger(), 42);
  EXPECT_EQ(heap.SetElement(*array, 0, Value::Double(42.0)).error(),
            ArrayAccessError::ElementTypeMismatch);
  ASSERT_TRUE(heap.SetElement(*array, 0, Value::Null()));
  EXPECT_TRUE(heap.GetElement(*array, 0)->IsNull());
  EXPECT_EQ(heap.SetElement(*array, kLength, Value::Null()).error(), ArrayAccessError::OutOfBounds);
  const auto* strict = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  auto* strict_array = heap.AllocateArray(*strict, 1);
  ASSERT_NE(strict_array, nullptr);
  EXPECT_EQ(heap.SetElement(*strict_array, 0, Value::Null()).error(),
            ArrayAccessError::ElementTypeMismatch);
}

TEST(NullableArrayTest, KeepsReferenceElementsCompactAndChecksTheirLayouts) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto* record = isolate.CreateClassLayout(0, {});
  auto* other = isolate.CreateClassLayout(0, {});
  const auto* records = isolate.CreateArrayLayout({
      .element =
          {
              .kind = ValueKind::Object,
              .nominal = &record->nominal_type(),
              .nullable = true,
          },
  });
  EXPECT_EQ(records->element_size(), sizeof(HeapObject*));
  Value root = Value::Object(heap.AllocateArray(*records, 1));
  RootRange roots(heap, &root, 1);
  ASSERT_TRUE(heap.SetElement(*root.AsObject(), 0, Value::Null()));
  auto* wrong = heap.AllocateInstance(*other);
  EXPECT_EQ(heap.SetElement(*root.AsObject(), 0, Value::Object(wrong)).error(),
            ArrayAccessError::ElementTypeMismatch);
  auto* child = heap.AllocateInstance(*record);
  heap.StartCollection();
  heap.Step(1);
  ASSERT_TRUE(heap.SetElement(*root.AsObject(), 0, Value::Object(child)));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 2U);
  EXPECT_EQ(heap.GetElement(*root.AsObject(), 0)->AsObject(), child);
  ASSERT_TRUE(heap.SetElement(*root.AsObject(), 0, Value::Null()));
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
}

TEST(DynamicArrayTest, GrowsGeometricallyAndPreservesAliasedIdentity) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  Value root = Value::Object(heap.AllocateArray(*layout, 0));
  RootRange roots(heap, &root, 1);
  auto* array = root.AsObject();
  constexpr std::uint32_t kCount = 4096;
  std::uint32_t growths = 0;
  auto capacity = *Heap::ArrayCapacity(*array);
  for (std::uint32_t index = 0; index < kCount; ++index) {
    ASSERT_EQ(heap.PushArray(*array, Value::Integer(index)), index + 1);
    const auto next_capacity = *Heap::ArrayCapacity(*array);
    if (next_capacity != capacity) {
      ++growths;
      capacity = next_capacity;
    }
  }
  EXPECT_EQ(array, root.AsObject());
  EXPECT_LT(growths, 16U);
  EXPECT_EQ(Heap::ArrayLength(*array), kCount);
  EXPECT_EQ(heap.object_count(), 1U);
}

TEST(DynamicArrayTest, ReserveAccountsStorageAndPreservesContentsAndMutationVersion) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  constexpr std::size_t kCount = 4096;
  Value root = Value::Object(heap.AllocateArray(*layout, kCount - 1));
  RootRange roots(heap, &root, 1);
  auto& array = *root.AsObject();
  ASSERT_EQ(heap.PushArray(array, Value::Integer(42)), kCount);
  const auto capacity = static_cast<std::size_t>(*Heap::ArrayCapacity(array));
  const auto before = heap.allocated_bytes();
  const auto mutation = Heap::ArrayMutation(array);
  ASSERT_TRUE(heap.ReserveArray(array, capacity * 2));
  EXPECT_EQ(Heap::ArrayMutation(array), mutation);
  EXPECT_EQ(heap.allocated_bytes() - before, capacity * sizeof(std::int64_t));
  const auto elements = Heap::IntegerElements(array);
  ASSERT_TRUE(elements);
  ASSERT_EQ(elements->size(), kCount);
  EXPECT_EQ(elements->back(), 42);
  EXPECT_EQ(heap.GetElement(array, 0)->AsInteger(), 0);
  EXPECT_EQ(heap.GetElement(array, kCount).error(), ArrayAccessError::OutOfBounds);
  EXPECT_EQ(heap.ReserveArray(
                    array, static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()) + 1)
                .error(),
            ArrayAccessError::OutOfMemory);
  EXPECT_EQ(Heap::ArrayLength(array), kCount);
}

TEST(DynamicArrayTest, ReservedArraysPublishOnlyInitializedElementsAndRetainReferencesOnGrowth) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  constexpr std::uint32_t kCapacity = 64;
  std::array<Value, 2> roots;
  const RootRange root_range(heap, roots.data(), roots.size());
  roots[0] = Value::Object(heap.AllocateReservedArray(*layout, kCapacity));
  ASSERT_FALSE(roots[0].IsNull());
  auto& array = *roots[0].AsObject();
  EXPECT_EQ(Heap::ArrayLength(array), 0U);
  EXPECT_EQ(Heap::ArrayCapacity(array), kCapacity);
  EXPECT_EQ(Heap::ArrayMutation(array), 0U);
  heap.Collect();
  roots[1] = Value::String(heap.AllocateString("alive"));
  ASSERT_FALSE(roots[1].IsNull());
  for (std::uint32_t index = 0; index <= kCapacity; ++index) {
    ASSERT_TRUE(heap.PushArray(array, roots[1]));
  }
  const auto* saved = roots[1].AsString();
  roots[1] = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.GetElement(array, kCapacity)->AsString(), saved);
  EXPECT_EQ(Heap::ArrayMutation(array), kCapacity + 1);
}

TEST(DynamicArrayTest, ShiftsTaggedValuesAndRejectsInvalidMutationsAtomically) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout =
      isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer, .nullable = true}});
  Value root = Value::Object(heap.AllocateArray(*layout, 0));
  RootRange roots(heap, &root, 1);
  auto& array = *root.AsObject();
  ASSERT_TRUE(heap.PushArray(array, Value::Integer(40)));
  ASSERT_TRUE(heap.PushArray(array, Value::Null()));
  Value input = Value::Object(heap.AllocateArray(*layout, 1));
  RootRange input_roots(heap, &input, 1);
  ASSERT_TRUE(heap.SetElement(*input.AsObject(), 0, Value::Integer(42)));
  ASSERT_TRUE(heap.ReplaceArrayRange(array, 1, 0, *input.AsObject()));
  EXPECT_EQ(heap.ShiftArray(array)->AsInteger(), 40);
  EXPECT_EQ(heap.GetElement(array, 0)->AsInteger(), 42);
  EXPECT_TRUE(heap.PopArray(array)->IsNull());
  EXPECT_EQ(heap.PopArray(array)->AsInteger(), 42);
  EXPECT_TRUE(heap.PopArray(array)->IsNull());
  const auto mutation = Heap::ArrayMutation(array);
  EXPECT_EQ(heap.ReplaceArrayRange(array, 1, 0, *input.AsObject()).error(),
            ArrayAccessError::OutOfBounds);
  EXPECT_EQ(heap.PushArray(array, Value::Double(1.0)).error(),
            ArrayAccessError::ElementTypeMismatch);
  EXPECT_TRUE(heap.ShiftArray(array)->IsNull());
  EXPECT_EQ(Heap::ArrayMutation(array), mutation);
  EXPECT_EQ(Heap::ArrayLength(array), 0U);
}

template <std::size_t GcThreshold, std::uint32_t Length>
class StringArrayFixture : public testing::Test {
 protected:
  void SetUp() override {
    const auto* layout = isolate_.CreateArrayLayout({.element = {.kind = ValueKind::String}});
    value_ = Value::Object(heap().AllocateArray(*layout, Length));
    ASSERT_NE(value_.AsObject(), nullptr);
  }
  Heap& heap() { return isolate_.heap(); }
  HeapObject& array() { return *value_.AsObject(); }
  void DropArray() { value_ = Value::Null(); }

 private:
  Isolate isolate_{GcThreshold};
  Value value_;
  RootRange roots_{isolate_.heap(), &value_, 1};
};

using DynamicStringArrayTest = StringArrayFixture<1, 0>;

constexpr std::uint32_t kWideArrayLength = 4096;
using WideStringArray =
    StringArrayFixture<std::numeric_limits<std::size_t>::max(), kWideArrayLength>;

class IncrementalReferenceArrayTest : public WideStringArray {
 protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(WideStringArray::SetUp());
    auto& values = array();
    auto& owner = heap();
    for (std::uint32_t index = 0; index < kWideArrayLength; ++index) {
      auto* string = owner.AllocateString("unscanned child");
      ASSERT_NE(string, nullptr);
      ASSERT_TRUE(owner.SetElement(values, index, Value::String(string)));
    }
    owner.StartCollection();
    owner.Step(1);
    ASSERT_EQ(owner.phase(), GcPhase::Mark);
  }
};

TEST_F(IncrementalReferenceArrayTest, ReverseRestartsTraceWithoutChangingIterationVersion) {
  auto& owner = heap();
  auto& values = array();
  const auto mutation = Heap::ArrayMutation(values);
  ASSERT_TRUE(owner.ReverseArray(values));
  EXPECT_EQ(Heap::ArrayMutation(values), mutation);
  owner.FinishCollection();
  EXPECT_EQ(owner.object_count(), kWideArrayLength + 1);
  owner.Collect();
  EXPECT_EQ(owner.object_count(), kWideArrayLength + 1);
}

TEST_F(IncrementalReferenceArrayTest, RemovalAndGrowthKeepRemainingReferencesAlive) {
  auto& owner = heap();
  auto& values = array();
  ASSERT_TRUE(owner.ShiftArray(values));
  ASSERT_TRUE(owner.ReserveArray(values, static_cast<std::size_t>(kWideArrayLength) * 2));
  owner.FinishCollection();
  EXPECT_EQ(owner.object_count(), kWideArrayLength + 1);
  owner.Collect();
  EXPECT_EQ(owner.object_count(), kWideArrayLength);
  ASSERT_TRUE(owner.GetElement(values, kWideArrayLength - 2));
}

TEST_F(IncrementalReferenceArrayTest, AppendsPreserveMarkProgressAndIterationVersion) {
  auto& owner = heap();
  auto& values = array();
  const auto mutation = Heap::ArrayMutation(values);
  const auto last = owner.GetElement(values, kWideArrayLength - 1);
  ASSERT_TRUE(last);
  constexpr std::uint32_t kAppendCount = 64;
  for (std::uint32_t index = 0; index < kAppendCount; ++index) {
    ASSERT_TRUE(owner.PushArray(values, *last));
    owner.Step(1);
  }
  EXPECT_TRUE(owner.phase() == GcPhase::Sweep || owner.phase() == GcPhase::Idle);
  EXPECT_EQ(Heap::ArrayMutation(values), *mutation + kAppendCount);
  owner.FinishCollection();
  EXPECT_EQ(owner.object_count(), kWideArrayLength + 1);
  const auto appended = owner.GetElement(values, kWideArrayLength + kAppendCount - 1);
  ASSERT_TRUE(appended);
  EXPECT_EQ(appended->AsString(), last->AsString());
}

TEST_F(IncrementalReferenceArrayTest, PrivateBufferReleaseCancelsTheRemainingTrace) {
  auto& owner = heap();
  owner.ReleasePrivateArrayResult(array());
  owner.FinishCollection();
  owner.Collect();
  EXPECT_EQ(owner.object_count(), 1U);
  EXPECT_EQ(Heap::ArrayLength(array()), 0U);
}

TEST_F(DynamicStringArrayTest, RootsPendingReferencesDuringGrowthAndDropsRemovedElements) {
  auto& heap = this->heap();
  auto& array = this->array();
  constexpr std::uint32_t kCount = 512;
  for (std::uint32_t index = 0; index < kCount; ++index) {
    auto* string = heap.AllocateString("pending string");
    ASSERT_TRUE(heap.PushArray(array, Value::String(string)));
  }
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), kCount + 1);
  ASSERT_TRUE(heap.PopArray(array));
  ASSERT_TRUE(heap.ShiftArray(array));
  heap.Collect();
  EXPECT_EQ(heap.object_count(), kCount - 1);
}

TEST_F(DynamicStringArrayTest,
       ClearRetainsCapacityWithoutRetainingReferencesAndReleasesOwnedBuffers) {
  auto& heap = this->heap();
  auto& array = this->array();
  ASSERT_TRUE(heap.PushArray(array, Value::String(heap.AllocateString("removed"))));
  constexpr std::size_t kCount = 512;
  ASSERT_TRUE(heap.ReserveArray(array, kCount));
  const auto capacity = Heap::ArrayCapacity(array);
  ASSERT_TRUE(Heap::ClearArray(array));
  EXPECT_EQ(Heap::ArrayCapacity(array), capacity);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
  const auto retained = heap.allocated_bytes();
  EXPECT_GT(retained, kCount * sizeof(StringObject*));
  DropArray();
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST(DynamicArrayTest, ReplacesReferenceRangesDuringSweep) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto* record = isolate.CreateClassLayout(0, {});
  const auto* layout = isolate.CreateArrayLayout(
      {.element = {.kind = ValueKind::Object, .nominal = &record->nominal_type()}});
  auto* child = heap.AllocateInstance(*record);
  Value root = Value::Object(heap.AllocateArray(*layout, 0));
  RootRange roots(heap, &root, 1);
  Value input = Value::Object(heap.AllocateArray(*layout, 1));
  RootRange input_roots(heap, &input, 1);
  ASSERT_TRUE(heap.SetElement(*input.AsObject(), 0, Value::Object(child)));
  heap.StartCollection();
  // 按阶段推进，不依赖一个工作单元可合批多少个对象。
  test::FinishMarking(heap);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  ASSERT_TRUE(heap.ReplaceArrayRange(*root.AsObject(), 0, 0, *input.AsObject()));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 3U);
  EXPECT_EQ(heap.GetElement(*root.AsObject(), 0)->AsObject(), child);
}

class ArraySliceBarrierTest : public testing::TestWithParam<GcPhase> {};

class ArraySliceCopyTest : public testing::TestWithParam<std::uint32_t> {};

class FrameArrayReleaseTest : public testing::TestWithParam<GcPhase> {};

TEST_P(FrameArrayReleaseTest, ReleasesOwnedStorageAndGrayMembershipButKeepsSourceReferences) {
  Heap heap(kDefaultGcThreshold, GcScheduling::kHostDriven);
  const ArrayLayout layout{
      .element = {.kind = ValueKind::String, .nullable = true},
  };
  constexpr std::uint32_t kCount = 129;
  const auto source = Value::Object(heap.AllocateArray(layout, kCount));
  const RootRange roots(heap, &source, 1);
  auto* text = heap.AllocateString("retained");
  ASSERT_TRUE(heap.SetElement(*source.AsObject(), 0, Value::String(text)));
  const auto bytes = heap.allocated_bytes();
  const auto objects = heap.object_count();
  heap.StartCollection();
  if (GetParam() == GcPhase::Sweep) {
    test::FinishMarking(heap);
  }
  ASSERT_EQ(heap.phase(), GetParam());
  heap.ResetAllocationStatistics();
  const auto copy = heap.SliceArray(*source.AsObject(), 0, kCount);
  ASSERT_TRUE(copy);
  EXPECT_EQ(heap.GetElement(**copy, 0)->AsString(), text);
  EXPECT_TRUE(heap.GetElement(**copy, 1)->IsNull());
  ASSERT_TRUE(Heap::ClearArray(**copy));
  heap.ReleaseFrameArray(**copy);
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  EXPECT_EQ(heap.object_count(), objects);
  EXPECT_EQ(heap.allocation_statistics().count, 2U);
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.GetElement(*source.AsObject(), 0)->AsString(), text);
  EXPECT_EQ(heap.object_count(), objects);
}

INSTANTIATE_TEST_SUITE_P(MarkingAndSweeping,
                         FrameArrayReleaseTest,
                         testing::Values(GcPhase::Mark, GcPhase::Sweep));

TEST_P(ArraySliceCopyTest, CopiesEveryByteAndKeepsClearCapacityAndMutationContracts) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Boolean}});
  std::array<Value, 2> values;
  const RootRange roots(heap, values.data(), values.size());
  const auto count = GetParam();
  values.front() = Value::Object(heap.AllocateArray(*layout, count));
  auto& source = *values.front().AsObject();
  for (std::uint32_t index = 0; index < count; ++index) {
    ASSERT_TRUE(heap.SetElement(source, index, Value::Boolean(index % 3 == 0)));
  }
  const auto copied = heap.SliceArray(source, 0, count);
  ASSERT_TRUE(copied);
  values.back() = Value::Object(*copied);
  auto& copy = **copied;
  for (std::uint32_t index = 0; index < count; ++index) {
    EXPECT_EQ(heap.GetElement(copy, index)->AsBoolean(), index % 3 == 0);
  }
  if (count != 0) {
    ASSERT_TRUE(heap.SetElement(source, 0, Value::Boolean(false)));
    EXPECT_TRUE(heap.GetElement(copy, 0)->AsBoolean());
  }
  const auto capacity = Heap::ArrayCapacity(copy);
  const auto mutation = *Heap::ArrayMutation(copy);
  const auto bytes = heap.allocated_bytes();
  ASSERT_TRUE(Heap::ClearArray(copy));
  EXPECT_EQ(Heap::ArrayLength(copy), 0U);
  EXPECT_EQ(Heap::ArrayCapacity(copy), capacity);
  EXPECT_EQ(Heap::ArrayMutation(copy), mutation + static_cast<std::uint64_t>(count != 0));
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  const auto cleared_mutation = Heap::ArrayMutation(copy);
  ASSERT_TRUE(Heap::ClearArray(copy));
  EXPECT_EQ(Heap::ArrayMutation(copy), cleared_mutation);
  ASSERT_TRUE(heap.PushArray(copy, Value::Boolean(true)));
  EXPECT_EQ(Heap::ArrayCapacity(copy), capacity);
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  EXPECT_TRUE(heap.GetElement(copy, 0)->AsBoolean());
}

INSTANTIATE_TEST_SUITE_P(CopyBoundaries,
                         ArraySliceCopyTest,
                         testing::Values(0, 1, 15, 16, 17, 127, 128, 129, 4095, 4096, 4097));

TEST_P(ArraySliceBarrierTest, PublishesInitializedCopyDuringIncrementalCollection) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto* record = isolate.CreateClassLayout(0, {});
  const auto* layout = isolate.CreateArrayLayout(
      {.element = {.kind = ValueKind::Object, .nominal = &record->nominal_type()}});
  constexpr std::size_t kBallast = 64;
  std::array<Value, kBallast> ballast;
  RootRange ballast_roots(heap, ballast.data(), ballast.size());
  for (auto& value : ballast) {
    value = Value::Object(heap.AllocateInstance(*record));
  }
  auto* child = heap.AllocateInstance(*record);
  std::array<Value, 2> values;
  RootRange roots(heap, values.data(), values.size());
  values.front() = Value::Object(heap.AllocateArray(*layout, 1));
  ASSERT_TRUE(heap.SetElement(*values.front().AsObject(), 0, Value::Object(child)));
  heap.StartCollection();
  if (GetParam() == GcPhase::Sweep) {
    test::FinishMarking(heap);
  }
  ASSERT_EQ(heap.phase(), GetParam());
  const auto copy = heap.SliceArray(*values.front().AsObject(), 0, 1);
  ASSERT_TRUE(copy);
  values.back() = Value::Object(*copy);
  values.front() = Value::Null();
  ballast.fill(Value::Null());
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 2U);
  EXPECT_EQ(heap.GetElement(**copy, 0)->AsObject(), child);
}

INSTANTIATE_TEST_SUITE_P(MarkingAndSweeping,
                         ArraySliceBarrierTest,
                         testing::Values(GcPhase::Mark, GcPhase::Sweep));

}  // namespace
}  // namespace vela::runtime
