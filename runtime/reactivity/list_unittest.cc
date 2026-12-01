#include "runtime/reactivity/list.h"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <utility>

#include <gtest/gtest.h>

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/reactivity/context.h"
#include "runtime/reactivity/list_batch.h"
#include "runtime/reactivity/list_borrow.h"
#include "runtime/reactivity/native_list.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr std::int64_t kAppendCount = 5000;
constexpr std::int64_t kUnobservedWrites = 500;

struct ReactiveListTest : public testing::Test {
  Isolate isolate_{1};
  Heap& heap_ = isolate_.heap();
  const ArrayLayout* layout_ =
      isolate_.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  Value list_;
  RootRange roots_{heap_, &list_, 1};

  void SetUp() override {
    const std::array values{Value::Integer(1), Value::Integer(2)};
    const auto created = ReactiveList::Create(isolate_, *layout_, values);
    ASSERT_TRUE(created);
    list_ = Value::Object(*created);
    heap_.WriteRootBarrier(std::span(&list_, 1));
  }

  void ExpectValues(std::initializer_list<std::int64_t> expected) {
    EXPECT_EQ(*ReactiveList::Length(isolate_, *list_.AsObject()), expected.size());
    std::uint32_t index = 0;
    for (const auto value : expected) {
      const auto actual = ReactiveList::Get(isolate_, *list_.AsObject(), index++);
      ASSERT_TRUE(actual);
      EXPECT_EQ(actual->AsInteger(), value);
    }
  }
};

TEST_F(ReactiveListTest, IndependentIdentityRejectsArrayAccessAndKeepsVersionsAtTheProducer) {
  auto& list = *list_.AsObject();
  EXPECT_EQ(Heap::KindOf(list), ObjectKind::ReactiveList);
  EXPECT_EQ(Heap::ArrayLength(list).error(), ArrayAccessError::NotArray);
  EXPECT_EQ(heap_.GetElement(list, 0).error(), ArrayAccessError::NotArray);
  EXPECT_EQ(Heap::TypeOf(list_).array, layout_);
  EXPECT_FALSE(Heap::IsValueOfType(
      list_, {.kind = ValueKind::Object, .object_kind = ObjectKind::Array, .array = layout_}));
  EXPECT_TRUE(Heap::IsValueOfType(
      list_,
      {.kind = ValueKind::Object, .object_kind = ObjectKind::ReactiveList, .array = layout_}));
  EXPECT_EQ(ReactiveList::Set(isolate_, list, 0, Value::Integer(1)).error(),
            ExecutionStatus::ReactiveWriteOutsideUpdate);
  EXPECT_EQ(ReactiveList::Reserve(isolate_, list, 0).error(),
            ExecutionStatus::ReactiveWriteOutsideUpdate);
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Set(isolate_, list, 0, Value::Integer(1)));
    ASSERT_TRUE(ReactiveList::Reserve(isolate_, list, 64));
    EXPECT_EQ(ReactiveList::Version(list), 0U);
    EXPECT_EQ(ReactiveList::Structure(list), 0U);
    ASSERT_TRUE(ReactiveList::Set(isolate_, list, 0, Value::Integer(3)));
    EXPECT_EQ(ReactiveList::Version(list), 1U);
    EXPECT_EQ(ReactiveList::Structure(list), 0U);
    const auto observed = isolate_.reactivity().ObserveSource(list, {});
    ASSERT_TRUE(observed);
    const auto initial = isolate_.reactivity().SourceVersion(list, {});
    ASSERT_TRUE(initial);
    EXPECT_EQ(initial->version, 1U);
    ASSERT_TRUE(ReactiveList::Push(isolate_, list, Value::Integer(4)));
    const auto advanced = isolate_.reactivity().SourceVersion(list, {});
    ASSERT_TRUE(advanced);
    EXPECT_EQ(advanced->version, 2U);
    EXPECT_EQ(ReactiveList::Structure(list), 1U);
  }
  EXPECT_EQ(isolate_.reactivity().generation(), 2U);
  ExpectValues({3, 2, 4});
}

TEST_F(ReactiveListTest, EmptyOperationsRespectReadonlyAndDoNotPublishChanges) {
  auto& list = *list_.AsObject();
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Clear(isolate_, list));
  }
  const auto generation = isolate_.reactivity().generation();
  EXPECT_EQ(ReactiveList::Clear(isolate_, list).error(),
            ExecutionStatus::ReactiveWriteOutsideUpdate);
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Clear(isolate_, list));
    EXPECT_TRUE(ReactiveList::Pop(isolate_, list)->IsNull());
    EXPECT_TRUE(ReactiveList::Shift(isolate_, list)->IsNull());
    const auto readonly = ReactiveReadScope::Commit(isolate_.reactivity());
    EXPECT_EQ(ReactiveList::Reserve(isolate_, list, 0).error(), ExecutionStatus::ReactiveReadOnly);
    EXPECT_EQ(ReactiveList::Clear(isolate_, list).error(), ExecutionStatus::ReactiveReadOnly);
  }
  EXPECT_EQ(isolate_.reactivity().generation(), generation);
}

TEST_F(ReactiveListTest, CloneAndArraySnapshotsNeverExposeTheMutableBacking) {
  auto& list = *list_.AsObject();
  const auto cloned = ReactiveList::Clone(isolate_, list);
  ASSERT_TRUE(cloned);
  const auto clone = Value::Object(*cloned);
  const RootRange clone_root(heap_, &clone, 1);
  const auto copied = ReactiveList::Slice(isolate_, list, 0, 2);
  ASSERT_TRUE(copied);
  const auto array = Value::Object(*copied);
  const RootRange array_root(heap_, &array, 1);
  ASSERT_TRUE(heap_.SetElement(*array.AsObject(), 0, Value::Integer(7)));
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::ReplaceAll(isolate_, list, *array.AsObject()));
    ASSERT_TRUE(ReactiveList::Set(isolate_, *clone.AsObject(), 0, Value::Integer(9)));
  }
  ASSERT_TRUE(heap_.SetElement(*array.AsObject(), 0, Value::Integer(8)));
  heap_.Collect();
  constexpr std::int64_t kExpectedFirst = 7;
  ExpectValues({kExpectedFirst, 2});
  EXPECT_EQ(ReactiveList::Get(isolate_, *clone.AsObject(), 0)->AsInteger(), 9);
  EXPECT_EQ(heap_.GetElement(*array.AsObject(), 0)->AsInteger(), 8);
}

TEST_F(ReactiveListTest, ConsecutiveFiveThousandAppendsMergeWithoutSealingAllocations) {
  auto subscription = ReactiveListSubscription::Subscribe(isolate_, *list_.AsObject());
  ASSERT_TRUE(subscription);
  const auto initial = subscription->Next();
  ASSERT_TRUE(initial);
  ASSERT_TRUE(*initial);
  ASSERT_TRUE(subscription->Acknowledge((**initial).end_version()));
  const auto allocations = heap_.allocation_statistics().count;
  std::uint64_t before_seal = 0;
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    for (std::int64_t index = 0; index < kAppendCount; ++index) {
      ASSERT_TRUE(ReactiveList::Push(isolate_, *list_.AsObject(), Value::Integer(index)));
    }
    EXPECT_FALSE(*subscription->Next());
    before_seal = heap_.allocation_statistics().count;
    heap_.SetAllocationCountLimit(before_seal);
  }
  EXPECT_EQ(heap_.allocation_statistics().count, before_seal);
  EXPECT_LT(before_seal - allocations, 50U);
  heap_.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  heap_.Collect();
  const auto delivered = subscription->Next();
  ASSERT_TRUE(delivered);
  ASSERT_TRUE(*delivered);
  const auto& batch = **delivered;
  EXPECT_EQ(batch.operation_count(), 1U);
  EXPECT_EQ(batch.start_version(), 0U);
  EXPECT_EQ(batch.end_version(), 5000U);
  const auto operation = batch.Operation(0);
  ASSERT_TRUE(operation);
  EXPECT_EQ(operation->kind(), ReactiveListOperationKind::Splice);
  EXPECT_EQ(operation->index(), 2U);
  EXPECT_EQ(operation->removed(), 0U);
  EXPECT_EQ(operation->length(), 5000U);
  EXPECT_EQ(operation->Get(0)->AsInteger(), 0);
  EXPECT_EQ(operation->Get(4999)->AsInteger(), 4999);
  ASSERT_TRUE(subscription->Acknowledge(batch.end_version()));
  EXPECT_FALSE(*subscription->Next());
}

TEST_F(ReactiveListTest, InterleavedEditsRetainHistoricalPayloadsAndIndependentConsumerCursors) {
  auto first = ReactiveListSubscription::Subscribe(isolate_, *list_.AsObject());
  auto second = ReactiveListSubscription::Subscribe(isolate_, *list_.AsObject());
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  ASSERT_TRUE(first->Next());
  ASSERT_TRUE(second->Next());
  ASSERT_TRUE(first->Acknowledge(0));
  ASSERT_TRUE(second->Acknowledge(0));
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Push(isolate_, *list_.AsObject(), Value::Integer(3)));
    ASSERT_TRUE(ReactiveList::Set(isolate_, *list_.AsObject(), 2, Value::Integer(4)));
    ASSERT_TRUE(ReactiveList::Pop(isolate_, *list_.AsObject()));
    ASSERT_TRUE(ReactiveList::Push(isolate_, *list_.AsObject(), Value::Integer(5)));
  }
  const auto delivered = first->Next();
  ASSERT_TRUE(delivered);
  ASSERT_TRUE(*delivered);
  const auto& batch = **delivered;
  EXPECT_EQ(batch.operation_count(), 4U);
  EXPECT_EQ(batch.Operation(0)->Get(0)->AsInteger(), 3);
  EXPECT_EQ(batch.Operation(1)->Get(0)->AsInteger(), 4);
  EXPECT_EQ(batch.Operation(2)->length(), 0U);
  EXPECT_EQ(batch.Operation(3)->Get(0)->AsInteger(), 5);
  EXPECT_EQ(first->Acknowledge(42).error(), ExecutionStatus::ReactiveVersionGap);
  ASSERT_TRUE(first->Acknowledge(4));
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Clear(isolate_, *list_.AsObject()));
  }
  heap_.Collect();
  const auto old = second->Next();
  ASSERT_TRUE(old);
  ASSERT_TRUE(*old);
  EXPECT_EQ((**old).end_version(), 4U);
  EXPECT_EQ((**old).Operation(0)->Get(0)->AsInteger(), 3);
  ASSERT_TRUE(second->Acknowledge(4));
  const auto second_clear = second->Next();
  const auto first_clear = first->Next();
  ASSERT_TRUE(second_clear);
  ASSERT_TRUE(*second_clear);
  ASSERT_TRUE(first_clear);
  ASSERT_TRUE(*first_clear);
  EXPECT_EQ((**second_clear).end_version(), 5U);
  EXPECT_EQ((**first_clear).end_version(), 5U);
  first->Dispose();
  ASSERT_TRUE(second->Acknowledge(5));
}

TEST_F(ReactiveListTest, SnapshotGrowsGeometricallyAndSealsOnlyTheFinalSequence) {
  auto subscription = ReactiveListSubscription::Subscribe(isolate_, *list_.AsObject());
  ASSERT_TRUE(subscription);
  ASSERT_TRUE(subscription->Next());
  ASSERT_TRUE(subscription->Acknowledge(0));
  const auto allocations = heap_.allocation_statistics().count;
  std::uint64_t before_seal = 0;
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Push(isolate_, *list_.AsObject(), Value::Integer(3)));
    ASSERT_TRUE(ReactiveList::Reverse(isolate_, *list_.AsObject()));
    for (std::int64_t index = 0; index < kAppendCount; ++index) {
      ASSERT_TRUE(ReactiveList::Push(isolate_, *list_.AsObject(), Value::Integer(index)));
      if (index % 2 == 0) {
        ASSERT_TRUE(ReactiveList::Pop(isolate_, *list_.AsObject()));
      }
    }
    before_seal = heap_.allocation_statistics().count;
    heap_.SetAllocationCountLimit(before_seal);
    heap_.Collect();
  }
  EXPECT_EQ(heap_.allocation_statistics().count, before_seal);
  EXPECT_LT(before_seal - allocations, 50U);
  heap_.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  heap_.Collect();
  const auto delivered = subscription->Next();
  ASSERT_TRUE(delivered);
  ASSERT_TRUE(*delivered);
  const auto& batch = **delivered;
  EXPECT_EQ(batch.operation_count(), 1U);
  const auto operation = batch.Operation(0);
  ASSERT_TRUE(operation);
  EXPECT_EQ(operation->kind(), ReactiveListOperationKind::ReplaceAll);
  EXPECT_EQ(operation->length(), 2503U);
  EXPECT_EQ(operation->Get(0)->AsInteger(), 3);
  EXPECT_EQ(operation->Get(1)->AsInteger(), 2);
  EXPECT_EQ(operation->Get(2)->AsInteger(), 1);
  EXPECT_EQ(operation->Get(2502)->AsInteger(), 4999);
}

TEST_F(ReactiveListTest, InitialMountDuringUpdateWaitsForTheFinalSnapshotAndCursor) {
  auto subscription = ReactiveListSubscription::Subscribe(isolate_, *list_.AsObject());
  ASSERT_TRUE(subscription);
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Push(isolate_, *list_.AsObject(), Value::Integer(3)));
    EXPECT_FALSE(*subscription->Next());
    ASSERT_TRUE(ReactiveList::Set(isolate_, *list_.AsObject(), 0, Value::Integer(7)));
  }
  const auto delivered = subscription->Next();
  ASSERT_TRUE(delivered);
  ASSERT_TRUE(*delivered);
  EXPECT_TRUE((**delivered).IsInitial());
  EXPECT_EQ((**delivered).end_version(), 2U);
  EXPECT_EQ((**delivered).end_length(), 3U);
  EXPECT_EQ((**delivered).Operation(0)->Get(0)->AsInteger(), 7);
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Clear(isolate_, *list_.AsObject()));
  }
  ASSERT_TRUE(subscription->Acknowledge(2));
  const auto next = subscription->Next();
  ASSERT_TRUE(next);
  ASSERT_TRUE(*next);
  EXPECT_EQ((**next).start_version(), 2U);
  EXPECT_EQ((**next).end_version(), 3U);
}

TEST_F(ReactiveListTest, NestedReadonlyBorrowsRootTheOwnerAndRejectAllAliasMutations) {
  auto& list = *list_.AsObject();
  {
    auto first = ReactiveListReadBorrow<std::int64_t>::Enter(isolate_, list);
    ASSERT_TRUE(first);
    EXPECT_EQ(first->values().size(), 2U);
    EXPECT_EQ(first->values()[0], 1);
    {
      auto second = ReactiveListReadBorrow<std::int64_t>::Enter(isolate_, list);
      ASSERT_TRUE(second);
      EXPECT_EQ(second->values().data(), first->values().data());
      const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
      ASSERT_TRUE(update);
      EXPECT_EQ(ReactiveList::Set(isolate_, list, 0, Value::Integer(1)).error(),
                ExecutionStatus::ReactiveBorrowConflict);
      EXPECT_EQ(ReactiveList::Reserve(isolate_, list, 200).error(),
                ExecutionStatus::ReactiveBorrowConflict);
      EXPECT_EQ(ReactiveList::Clear(isolate_, list).error(),
                ExecutionStatus::ReactiveBorrowConflict);
      EXPECT_EQ(ReactiveListReadBorrow<double>::Enter(isolate_, list).error(),
                ExecutionStatus::TypeError);
    }
    list_ = Value::Null();
    heap_.Collect();
    EXPECT_EQ(first->values()[1], 2);
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    EXPECT_EQ(ReactiveList::Push(isolate_, list, Value::Integer(3)).error(),
              ExecutionStatus::ReactiveBorrowConflict);
    list_ = Value::Object(&list);
    heap_.WriteRootBarrier(std::span(&list_, 1));
  }
  const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
  ASSERT_TRUE(update);
  ASSERT_TRUE(ReactiveList::Push(isolate_, list, Value::Integer(3)));
  ExpectValues({1, 2, 3});
}

TEST_F(ReactiveListTest, UnobservedMutationsAdvanceVersionsWithoutAllocatingHistory) {
  auto& list = *list_.AsObject();
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    ASSERT_TRUE(ReactiveList::Reserve(isolate_, list, 1024));
  }
  const auto source = isolate_.reactivity().ObserveSource(list, {});
  ASSERT_TRUE(source);
  const auto before = heap_.allocation_statistics().count;
  heap_.SetAllocationCountLimit(before);
  {
    const auto update = ReactiveUpdateScope::Enter(isolate_.reactivity());
    ASSERT_TRUE(update);
    for (std::int64_t index = 0; index < kUnobservedWrites; ++index) {
      ASSERT_TRUE(ReactiveList::Push(isolate_, list, Value::Integer(index)));
    }
    ASSERT_TRUE(ReactiveList::Reverse(isolate_, list));
    ASSERT_TRUE(ReactiveList::Clear(isolate_, list));
  }
  EXPECT_EQ(heap_.allocation_statistics().count, before);
  EXPECT_EQ(ReactiveList::Version(list), 502U);
  const auto advanced = isolate_.reactivity().SourceVersion(list, {});
  ASSERT_TRUE(advanced);
  EXPECT_EQ(advanced->version, 502U);
  EXPECT_EQ(*ReactiveList::Length(isolate_, list), 0U);
}

TEST(ReactiveListPayloadTest, DeletedInsertedReferencesRemainRootedUntilEveryConsumerAcknowledges) {
  Isolate isolate{1};
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  const auto created = ReactiveList::Create(isolate, *layout, {});
  ASSERT_TRUE(created);
  const auto list = Value::Object(*created);
  const RootRange root(heap, &list, 1);
  auto first = ReactiveListSubscription::Subscribe(isolate, *list.AsObject());
  auto second = ReactiveListSubscription::Subscribe(isolate, *list.AsObject());
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  ASSERT_TRUE(first->Next());
  ASSERT_TRUE(second->Next());
  ASSERT_TRUE(first->Acknowledge(0));
  ASSERT_TRUE(second->Acknowledge(0));
  {
    const auto update = ReactiveUpdateScope::Enter(isolate.reactivity());
    ASSERT_TRUE(update);
    const auto text = Value::String(heap.AllocateString("historical insertion"));
    ASSERT_TRUE(ReactiveList::Push(isolate, *list.AsObject(), text));
    ASSERT_TRUE(ReactiveList::Pop(isolate, *list.AsObject()));
  }
  heap.Collect();
  const auto delivered = first->Next();
  ASSERT_TRUE(delivered);
  ASSERT_TRUE(*delivered);
  const auto inserted = (**delivered).Operation(0)->Get(0);
  ASSERT_TRUE(inserted);
  EXPECT_EQ(inserted->AsString()->value(), "historical insertion");
  ASSERT_TRUE(first->Acknowledge(2));
  heap.Collect();
  const auto old = second->Next();
  ASSERT_TRUE(old);
  ASSERT_TRUE(*old);
  EXPECT_EQ((**old).Operation(0)->Get(0)->AsString()->value(), "historical insertion");
  ASSERT_TRUE(second->Acknowledge(2));
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 2U);
}

TEST(ReactiveListAllocationTest, SnapshotGrowthFailureRetainsReservedStateAndTheCompletedSequence) {
  constexpr std::uint64_t kFaultCases = 8;
  bool completed = false;
  for (std::uint64_t allowed = 0; allowed < kFaultCases && !completed; ++allowed) {
    SCOPED_TRACE(allowed);
    Isolate isolate{1};
    auto& heap = isolate.heap();
    const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
    const std::array initial{Value::Integer(1), Value::Integer(2)};
    const auto created = ReactiveList::Create(isolate, *layout, initial);
    ASSERT_TRUE(created);
    const auto list = Value::Object(*created);
    const RootRange root(heap, &list, 1);
    auto subscription = ReactiveListSubscription::Subscribe(isolate, *list.AsObject());
    ASSERT_TRUE(subscription);
    ASSERT_TRUE(subscription->Next());
    ASSERT_TRUE(subscription->Acknowledge(0));
    std::uint64_t before_seal = 0;
    {
      const auto update = ReactiveUpdateScope::Enter(isolate.reactivity());
      ASSERT_TRUE(update);
      ASSERT_TRUE(ReactiveList::Reverse(isolate, *list.AsObject()));
      ASSERT_TRUE(ReactiveList::Push(isolate, *list.AsObject(), Value::Integer(3)));
      ASSERT_TRUE(ReactiveList::Push(isolate, *list.AsObject(), Value::Integer(4)));
      heap.SetAllocationCountLimit(heap.allocation_statistics().count + allowed);
      const auto appended = ReactiveList::Push(isolate, *list.AsObject(), Value::Integer(5));
      completed = appended.has_value();
      if (!completed) {
        EXPECT_EQ(appended.error(), ExecutionStatus::OutOfMemory);
        EXPECT_EQ(*ReactiveList::Length(isolate, *list.AsObject()), 4U);
        EXPECT_EQ(ReactiveList::Version(*list.AsObject()), 3U);
      }
      before_seal = heap.allocation_statistics().count;
      heap.SetAllocationCountLimit(before_seal);
    }
    EXPECT_EQ(heap.allocation_statistics().count, before_seal);
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    heap.Collect();
    const auto delivered = subscription->Next();
    ASSERT_TRUE(delivered);
    ASSERT_TRUE(*delivered);
    const auto operation = (**delivered).Operation(0);
    ASSERT_TRUE(operation);
    EXPECT_EQ(operation->kind(), ReactiveListOperationKind::ReplaceAll);
    EXPECT_EQ(operation->length(), completed ? 5U : 4U);
    EXPECT_EQ(operation->Get(0)->AsInteger(), 2);
    EXPECT_EQ(operation->Get(3)->AsInteger(), 4);
    EXPECT_EQ((**delivered).end_version(), completed ? 4U : 3U);
  }
  EXPECT_TRUE(completed);
}

TEST(ReactiveListAllocationTest, EverySnapshotPreparationFailurePreservesThePriorDelta) {
  constexpr std::uint64_t kFaultCases = 12;
  bool completed = false;
  for (std::uint64_t allowed = 0; allowed < kFaultCases && !completed; ++allowed) {
    SCOPED_TRACE(allowed);
    Isolate isolate{1};
    auto& heap = isolate.heap();
    const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
    const std::array initial{Value::Integer(1), Value::Integer(2)};
    const auto created = ReactiveList::Create(isolate, *layout, initial);
    ASSERT_TRUE(created);
    const auto list = Value::Object(*created);
    const RootRange root(heap, &list, 1);
    auto subscription = ReactiveListSubscription::Subscribe(isolate, *created.value());
    ASSERT_TRUE(subscription);
    ASSERT_TRUE(subscription->Next());
    ASSERT_TRUE(subscription->Acknowledge(0));
    std::uint64_t before_seal = 0;
    {
      const auto update = ReactiveUpdateScope::Enter(isolate.reactivity());
      ASSERT_TRUE(update);
      ASSERT_TRUE(ReactiveList::Push(isolate, *list.AsObject(), Value::Integer(3)));
      heap.SetAllocationCountLimit(heap.allocation_statistics().count + allowed);
      const auto reversed = ReactiveList::Reverse(isolate, *list.AsObject());
      completed = reversed.has_value();
      if (!completed) {
        EXPECT_EQ(reversed.error(), ExecutionStatus::OutOfMemory);
        EXPECT_EQ(ReactiveList::Get(isolate, *list.AsObject(), 0)->AsInteger(), 1);
        EXPECT_EQ(ReactiveList::Version(*list.AsObject()), 1U);
      }
      before_seal = heap.allocation_statistics().count;
      heap.SetAllocationCountLimit(before_seal);
    }
    EXPECT_EQ(heap.allocation_statistics().count, before_seal);
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    const auto delivered = subscription->Next();
    ASSERT_TRUE(delivered);
    ASSERT_TRUE(*delivered);
    const auto operation = (**delivered).Operation(0);
    ASSERT_TRUE(operation);
    EXPECT_EQ(operation->kind(), completed ? ReactiveListOperationKind::ReplaceAll
                                           : ReactiveListOperationKind::Splice);
    EXPECT_EQ(operation->Get(0)->AsInteger(), 3);
    EXPECT_EQ(operation->length(), completed ? 3U : 1U);
  }
  EXPECT_TRUE(completed);
}

TEST(ReactiveListAllocationTest, DefaultSortFailuresKeepPriorDeltaAndNeverAllocateWhileSealing) {
  constexpr std::uint64_t kFaultCases = 16;
  bool completed = false;
  for (std::uint64_t allowed = 0; allowed < kFaultCases && !completed; ++allowed) {
    SCOPED_TRACE(allowed);
    Isolate isolate{1};
    auto& heap = isolate.heap();
    const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
    const std::array initial{Value::Integer(3), Value::Integer(1)};
    const auto created = ReactiveList::Create(isolate, *layout, initial);
    ASSERT_TRUE(created);
    const auto list = Value::Object(*created);
    const RootRange root(heap, &list, 1);
    auto subscription = ReactiveListSubscription::Subscribe(isolate, *created.value());
    ASSERT_TRUE(subscription);
    ASSERT_TRUE(subscription->Next());
    ASSERT_TRUE(subscription->Acknowledge(0));
    std::uint64_t before_seal = 0;
    {
      const auto update = ReactiveUpdateScope::Enter(isolate.reactivity());
      ASSERT_TRUE(update);
      ASSERT_TRUE(ReactiveList::Push(isolate, *list.AsObject(), Value::Integer(2)));
      heap.SetAllocationCountLimit(heap.allocation_statistics().count + allowed);
      const auto sorted = ExecuteReactiveListBuiltin(isolate, Builtin::ReactiveListSortDefault,
                                                     std::span(&list, 1));
      completed = sorted.has_value();
      if (!completed) {
        EXPECT_EQ(sorted.error(), ExecutionStatus::OutOfMemory);
        EXPECT_EQ(ReactiveList::Get(isolate, *list.AsObject(), 0)->AsInteger(), 3);
        EXPECT_EQ(ReactiveList::Version(*list.AsObject()), 1U);
      }
      before_seal = heap.allocation_statistics().count;
      heap.SetAllocationCountLimit(before_seal);
    }
    EXPECT_EQ(heap.allocation_statistics().count, before_seal);
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    heap.Collect();
    const auto delivered = subscription->Next();
    ASSERT_TRUE(delivered);
    ASSERT_TRUE(*delivered);
    const auto operation = (**delivered).Operation(0);
    ASSERT_TRUE(operation);
    EXPECT_EQ(operation->kind(), completed ? ReactiveListOperationKind::ReplaceAll
                                           : ReactiveListOperationKind::Splice);
    EXPECT_EQ(operation->Get(0)->AsInteger(), completed ? 1 : 2);
    EXPECT_EQ(operation->length(), completed ? 3U : 1U);
    EXPECT_EQ((**delivered).end_version(), completed ? 2U : 1U);
  }
  EXPECT_TRUE(completed);
}

TEST(ReactiveListLifetimeTest, ReadBorrowBlocksDestructiveReloadUntilReleased) {
  Isolate isolate;
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  const std::array input{Value::Integer(42)};
  const auto created = ReactiveList::Create(isolate, *layout, input);
  ASSERT_TRUE(created);
  const auto owner = Value::Object(*created);
  const RootRange root(isolate.heap(), &owner, 1, std::nullopt);
  {
    auto borrow = ReactiveListReadBorrow<std::int64_t>::Enter(isolate, **created);
    ASSERT_TRUE(borrow);
    EXPECT_FALSE(isolate.TryStop());
    auto moved = std::move(*borrow);
    EXPECT_EQ(moved.values()[0], 42);
    EXPECT_FALSE(isolate.TryStop());
  }
  EXPECT_TRUE(isolate.TryStop());
}

}  // namespace
}  // namespace vela::runtime
