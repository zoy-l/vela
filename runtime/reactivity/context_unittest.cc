#include "runtime/reactivity/context.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/reactivity/value_comparison.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

TEST(ReactiveSourceTest, FieldsHaveIndependentVersionsAndUnobservedChangesDoNotAllocate) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  const auto owner = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(owner.AsObject(), nullptr);
  const RootRange roots(heap, &owner, 1);
  const DeclarationId first{.value = 11};
  const DeclarationId second{.value = 3};
  const auto allocations = heap.allocation_statistics().count;
  context.SourceChanged(*owner.AsObject(), first);
  EXPECT_EQ(heap.allocation_statistics().count, allocations);
  EXPECT_EQ(context.source_owner_count(), 0U);
  const auto first_read = context.ObserveSource(*owner.AsObject(), first);
  ASSERT_TRUE(first_read);
  const auto second_read = context.ObserveSource(*owner.AsObject(), second);
  ASSERT_TRUE(second_read);
  EXPECT_NE(first_read->identity, second_read->identity);
  const auto observed_allocations = heap.allocation_statistics().count;
  context.SourceChanged(*owner.AsObject(), first);
  const auto current = context.SourceVersion(*owner.AsObject(), first);
  ASSERT_TRUE(current);
  EXPECT_EQ(current->identity, first_read->identity);
  EXPECT_EQ(current->version, first_read->version + 1);
  EXPECT_EQ(context.SourceVersion(*owner.AsObject(), second), *second_read);
  EXPECT_EQ(heap.allocation_statistics().count, observed_allocations);
  EXPECT_EQ(context.generation(), 2U);
}

TEST(ReactiveSourceTest, AllocationFailurePreservesExistingSourceRecordsAndVersions) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  const auto owner = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(owner.AsObject(), nullptr);
  const RootRange roots(heap, &owner, 1);
  heap.SetAllocationLimit(0);
  EXPECT_EQ(context.ObserveSource(*owner.AsObject(), {.value = 1}).error(),
            ExecutionStatus::OutOfMemory);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  for (std::uint64_t index = 0; index < 4; ++index) {
    ASSERT_TRUE(context.ObserveSource(*owner.AsObject(), {.value = index}));
  }
  const auto previous = context.SourceVersion(*owner.AsObject(), {.value = 1});
  ASSERT_TRUE(previous);
  heap.SetAllocationLimit(0);
  EXPECT_EQ(context.ObserveSource(*owner.AsObject(), {.value = 100}).error(),
            ExecutionStatus::OutOfMemory);
  const auto observed = context.ObserveSource(*owner.AsObject(), {.value = 1});
  ASSERT_TRUE(observed);
  EXPECT_EQ(*observed, *previous);
  EXPECT_FALSE(context.SourceVersion(*owner.AsObject(), {.value = 100}));
  context.SourceChanged(*owner.AsObject(), {.value = 1});
  const auto current = context.SourceVersion(*owner.AsObject(), {.value = 1});
  ASSERT_TRUE(current);
  EXPECT_EQ(current->version, previous->version + 1);
}

TEST(ReactiveSourceTest, WeakOwnersRetireWithGcAndFreshObjectsNeverReuseSourceIdentity) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  std::uint64_t previous = 0;
  constexpr std::size_t kReuseCount = 32;
  for (std::size_t index = 0; index < kReuseCount; ++index) {
    {
      const auto owner = Value::Object(heap.AllocateInstance(*layout));
      ASSERT_NE(owner.AsObject(), nullptr);
      const RootRange roots(heap, &owner, 1);
      const auto source = context.ObserveSource(*owner.AsObject(), {.value = 1});
      ASSERT_TRUE(source);
      EXPECT_GT(source->identity, previous);
      previous = source->identity;
      heap.Collect();
      EXPECT_EQ(context.source_owner_count(), 1U);
    }
    heap.Collect();
    EXPECT_EQ(context.source_owner_count(), 0U);
    EXPECT_EQ(heap.object_count(), 0U);
  }
}

TEST(ReactiveSourceTest, OwnerRehashAndGcPreserveSurvivingFieldVersions) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  constexpr std::size_t kOwnerCount = 64;
  std::array<Value, kOwnerCount> owners;
  std::array<ReactiveVersion, kOwnerCount> versions;
  const RootRange roots(heap, owners.data(), owners.size());
  for (std::size_t index = 0; index < owners.size(); ++index) {
    owners[index] = Value::Object(heap.AllocateInstance(*layout));
    ASSERT_NE(owners[index].AsObject(), nullptr);
    const auto version = context.ObserveSource(*owners[index].AsObject(), {.value = 42});
    ASSERT_TRUE(version);
    versions[index] = *version;
  }
  EXPECT_EQ(context.source_owner_count(), owners.size());
  for (std::size_t index = 0; index < owners.size(); index += 2) {
    owners[index] = Value::Null();
  }
  heap.Collect();
  EXPECT_EQ(context.source_owner_count(), owners.size() / 2);
  for (std::size_t index = 1; index < owners.size(); index += 2) {
    EXPECT_EQ(context.SourceVersion(*owners[index].AsObject(), {.value = 42}), versions[index]);
  }
}

TEST(ReactiveContextTest, UpdatePermissionBelongsToOneIsolateAndBlocksPublication) {
  Isolate first;
  Isolate second;
  auto& context = first.reactivity();
  EXPECT_EQ(context.CheckWrite().error(), ExecutionStatus::ReactiveWriteOutsideUpdate);
  ASSERT_TRUE(context.BeginUpdate());
  EXPECT_TRUE(context.CheckWrite());
  EXPECT_FALSE(first.native_control().CanPublish());
  EXPECT_EQ(second.reactivity().CheckWrite().error(), ExecutionStatus::ReactiveWriteOutsideUpdate);
  ASSERT_TRUE(context.BeginUpdate());
  EXPECT_EQ(context.update_depth(), 2U);
  context.EndUpdate();
  EXPECT_TRUE(context.CheckWrite());
  context.EndUpdate();
  EXPECT_EQ(context.update_depth(), 0U);
  EXPECT_TRUE(first.native_control().CanPublish());
  EXPECT_EQ(context.CheckWrite().error(), ExecutionStatus::ReactiveWriteOutsideUpdate);
}

TEST(ReactiveContextTest, ReadPhasesOverrideOuterUpdatePermissionAndRestoreNestedContexts) {
  Isolate isolate;
  auto& context = isolate.reactivity();
  ASSERT_TRUE(context.BeginUpdate());
  {
    const auto collect = ReactiveReadScope::Collect(context);
    EXPECT_EQ(context.CheckWrite().error(), ExecutionStatus::ReactiveReadOnly);
    EXPECT_EQ(context.BeginUpdate().error(), ExecutionStatus::ReactiveReadOnly);
    EXPECT_EQ(context.update_depth(), 1U);
    {
      const auto commit = ReactiveReadScope::Commit(context);
      EXPECT_EQ(context.CheckWrite().error(), ExecutionStatus::ReactiveReadOnly);
    }
    EXPECT_EQ(context.phase(), ReactivePhase::Collection);
  }
  EXPECT_EQ(context.phase(), ReactivePhase::Execution);
  EXPECT_TRUE(context.CheckWrite());
  context.EndUpdate();
  {
    const auto commit = ReactiveReadScope::Commit(context);
    EXPECT_EQ(context.CheckWrite().error(), ExecutionStatus::ReactiveReadOnly);
    EXPECT_FALSE(isolate.native_control().CanPublish());
  }
  EXPECT_TRUE(isolate.native_control().CanPublish());
}

TEST(ReactiveContextTest, SchedulerReentryDropsWritePermissionAndCollectionIdentity) {
  Isolate isolate;
  auto& context = isolate.reactivity();
  const auto update = ReactiveUpdateScope::Enter(context);
  ASSERT_TRUE(update);
  isolate.scheduler().PostMicrotask([&] {
    EXPECT_EQ(context.update_depth(), 0U);
    EXPECT_EQ(context.CheckWrite().error(), ExecutionStatus::ReactiveWriteOutsideUpdate);
    const auto nested = ReactiveUpdateScope::Enter(context);
    EXPECT_TRUE(nested);
    EXPECT_EQ(context.update_depth(), 1U);
  });
  EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
  EXPECT_EQ(context.update_depth(), 1U);
  auto& heap = isolate.heap();
  const auto cell = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(cell.AsObject(), nullptr);
  const RootRange root(heap, &cell, 1);
  {
    const ReactiveComputationScope collecting(context, *cell.AsObject());
    isolate.scheduler().PostMicrotask([&] {
      EXPECT_EQ(context.collector(), nullptr);
      EXPECT_EQ(context.update_depth(), 0U);
      EXPECT_EQ(context.CheckWrite().error(), ExecutionStatus::ReactiveReadOnly);
      EXPECT_EQ(ReactiveUpdateScope::Enter(context).error(), ExecutionStatus::ReactiveReadOnly);
    });
    EXPECT_EQ(isolate.scheduler().PumpOne(), FuturePumpStep::Executed);
    EXPECT_EQ(context.collector(), cell.AsObject());
    EXPECT_EQ(context.update_depth(), 1U);
  }
  EXPECT_EQ(context.collector(), nullptr);
}

TEST(ReactiveValueTest, NaNPayloadsMatchWhileSignedZerosAndActualKindsRemainDistinct) {
  constexpr std::uint64_t kFirstNaN = 0x7ff8000000000001ULL;
  constexpr std::uint64_t kSecondNaN = 0xfff8000000000042ULL;
  const auto first = Value::Double(std::bit_cast<double>(kFirstNaN));
  const auto second = Value::Double(std::bit_cast<double>(kSecondNaN));
  EXPECT_TRUE(IsSameReactiveValue(first, second));
  EXPECT_FALSE(IsEqualValue(first, second));
  EXPECT_EQ(std::bit_cast<std::uint64_t>(first.AsDouble()), kFirstNaN);
  EXPECT_EQ(std::bit_cast<std::uint64_t>(second.AsDouble()), kSecondNaN);
  const auto positive = Value::Double(0.0);
  const auto negative = Value::Double(-0.0);
  EXPECT_FALSE(IsSameReactiveValue(positive, negative));
  EXPECT_TRUE(IsEqualValue(positive, negative));
  EXPECT_TRUE(IsSameValueZero(positive, negative));
  EXPECT_FALSE(IsSameReactiveValue(Value::Integer(0), positive));
  EXPECT_FALSE(IsSameReactiveValue(Value::Boolean(false), Value::Integer(0)));
}

TEST(ReactiveValueTest, StructValuesCompareRecursivelyAndClassValuesKeepReferenceIdentity) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto* nominal =
      isolate.CreateNominalType({.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}});
  ClassLayoutOptions options;
  options.nominal = nominal;
  const auto* value_layout = isolate.CreateClassLayout(2, std::array{1U}, options);
  const auto* object_layout = isolate.CreateClassLayout(0, {});
  std::array<Value, 4> values;
  const RootRange roots(heap, values.data(), values.size());
  values[0] = Value::Object(heap.AllocateInstance(*object_layout));
  values[1] = Value::Object(heap.AllocateInstance(*object_layout));
  values[2] = Value::Object(heap.AllocateInstance(*value_layout));
  values[3] = Value::Object(heap.AllocateInstance(*value_layout));
  for (std::size_t index = 2; index < values.size(); ++index) {
    ASSERT_NE(values[index].AsObject(), nullptr);
    ASSERT_TRUE(heap.SetField(*values[index].AsObject(), 0, Value::Double(-0.0)));
    ASSERT_TRUE(heap.SetField(*values[index].AsObject(), 1, values[0]));
  }
  EXPECT_TRUE(IsSameReactiveValue(values[2], values[3]));
  ASSERT_TRUE(heap.SetField(*values[3].AsObject(), 0, Value::Double(0.0)));
  EXPECT_FALSE(IsSameReactiveValue(values[2], values[3]));
  ASSERT_TRUE(heap.SetField(*values[3].AsObject(), 0, Value::Double(-0.0)));
  ASSERT_TRUE(heap.SetField(*values[3].AsObject(), 1, values[1]));
  EXPECT_FALSE(IsSameReactiveValue(values[2], values[3]));
  EXPECT_TRUE(IsSameReactiveValue(values[0], values[0]));
  EXPECT_FALSE(IsSameReactiveValue(values[0], values[1]));
}

}  // namespace
}  // namespace vela::runtime
