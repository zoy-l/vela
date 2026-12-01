#include "runtime/reactivity/context.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

#include <gtest/gtest.h>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/value_comparison.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

TEST(ReactiveSourceTest, TypedDependencyRecordsTraceTheirSourceAndReleaseTheWeakIdentity) {
  constexpr std::uint64_t kSeen = 0xfedcba9876543210ULL;
  constexpr std::uint64_t kUpdatedSeen = 0x8000000010000001ULL;
  using reactive_internal::DependencyStorage;
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  heap.Collect();
  const auto baseline = heap.object_count();
  Value retained;
  const RootRange root(heap, &retained, 1);
  {
    const auto owner = Value::Object(heap.AllocateInstance(*layout));
    ASSERT_NE(owner.AsObject(), nullptr);
    const RootRange owner_root(heap, &owner, 1);
    const DeclarationId declaration{.value = 17};
    const auto source = context.ObserveSource(*owner.AsObject(), declaration);
    ASSERT_TRUE(source);
    retained = Value::Object(
        heap.AllocateReactiveDependency(*owner.AsObject(), **source, (*source)->stamp.version,
                                        ReactiveDependencyKind::Signal, kSeen));
    ASSERT_NE(retained.AsObject(), nullptr);
    heap.WriteRootBarrier(std::span(&retained, 1));
    const auto& dependency = reactive_internal::Dependency(*retained.AsObject());
    EXPECT_EQ(dependency.owner, owner.AsObject());
    EXPECT_EQ(&reactive_internal::DependencyStorage::Source(*retained.AsObject()), *source);
    EXPECT_EQ(dependency.active_edge, nullptr);
    auto& record = *retained.AsObject();
    EXPECT_EQ(DependencyStorage::Seen(record), kSeen);
    DependencyStorage::MarkSuccessful(record);
    EXPECT_EQ(DependencyStorage::Kind(record), ReactiveDependencyKind::Signal);
    const auto rejected = context.ObserveSource(record, declaration);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(rejected.error(), ExecutionStatus::TypeError);
    EXPECT_FALSE(context.SourceVersion(record, declaration));
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline + 2);
  EXPECT_EQ(context.source_owner_count(), 1U);
  auto& record = *retained.AsObject();
  EXPECT_EQ(DependencyStorage::Seen(record), kSeen);
  EXPECT_TRUE(DependencyStorage::IsSuccessful(record));
  DependencyStorage::SetSeen(record, kUpdatedSeen);
  EXPECT_EQ(DependencyStorage::Seen(record), kUpdatedSeen);
  EXPECT_EQ(DependencyStorage::Kind(record), ReactiveDependencyKind::Signal);
  EXPECT_TRUE(DependencyStorage::IsSuccessful(record));
  retained = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline);
  EXPECT_EQ(context.source_owner_count(), 0U);
}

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
  const auto first_stamp = (*first_read)->stamp;
  const auto second_read = context.ObserveSource(*owner.AsObject(), second);
  ASSERT_TRUE(second_read);
  const auto second_stamp = (*second_read)->stamp;
  EXPECT_NE(first_stamp.identity, second_stamp.identity);
  const auto observed_allocations = heap.allocation_statistics().count;
  context.SourceChanged(*owner.AsObject(), first);
  const auto current = context.SourceVersion(*owner.AsObject(), first);
  ASSERT_TRUE(current);
  EXPECT_EQ(current->identity, first_stamp.identity);
  EXPECT_EQ(current->version, first_stamp.version + 1);
  EXPECT_EQ(context.SourceVersion(*owner.AsObject(), second), second_stamp);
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
  EXPECT_EQ((*observed)->stamp, *previous);
  EXPECT_FALSE(context.SourceVersion(*owner.AsObject(), {.value = 100}));
  context.SourceChanged(*owner.AsObject(), {.value = 1});
  const auto current = context.SourceVersion(*owner.AsObject(), {.value = 1});
  ASSERT_TRUE(current);
  EXPECT_EQ(current->version, previous->version + 1);
}

TEST(ReactiveSourceTest, DirectoryAllocationFailuresDoNotPublishPartialOwners) {
  constexpr std::size_t kOwners = 64;
  constexpr std::uint64_t kFaultCases = 80;
  std::size_t failures = 0;
  std::size_t successes = 0;
  for (std::uint64_t allowed = 0; allowed < kFaultCases; ++allowed) {
    Isolate isolate;
    auto& heap = isolate.heap();
    auto& context = isolate.reactivity();
    const auto* layout = isolate.CreateClassLayout(0, {});
    std::array<Value, kOwners> owners;
    std::array<ReactiveVersion, kOwners> versions;
    const RootRange root(heap, owners.data(), owners.size());
    for (auto& owner : owners) {
      owner = Value::Object(heap.AllocateInstance(*layout));
      ASSERT_NE(owner.AsObject(), nullptr);
    }
    heap.SetAllocationCountLimit(heap.allocation_statistics().count + allowed);
    std::size_t registered = 0;
    for (const auto& owner : owners) {
      const auto source = context.ObserveSource(*owner.AsObject(), {.value = 1});
      if (!source) {
        EXPECT_EQ(source.error(), ExecutionStatus::OutOfMemory);
        break;
      }
      versions[registered++] = (*source)->stamp;
    }
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    EXPECT_EQ(context.source_owner_count(), registered);
    for (std::size_t index = 0; index < registered; ++index) {
      EXPECT_EQ(context.SourceVersion(*owners[index].AsObject(), {.value = 1}), versions[index]);
    }
    if (registered == owners.size()) {
      ++successes;
    } else {
      ++failures;
      auto& failed = *owners[registered].AsObject();
      EXPECT_FALSE(context.SourceVersion(failed, {.value = 1}));
      ASSERT_TRUE(context.ObserveSource(failed, {.value = 1}));
      EXPECT_EQ(context.source_owner_count(), registered + 1);
    }
  }
  EXPECT_GT(failures, 0U);
  EXPECT_GT(successes, 0U);
}

TEST(ReactiveSourceTest, ArrayLengthsAreNotInterpretedAsOwnerHandles) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  const auto value = Value::Object(heap.AllocateArray(*layout, 3));
  ASSERT_NE(value.AsObject(), nullptr);
  const RootRange root(heap, &value, 1);
  auto& array = *value.AsObject();
  EXPECT_EQ(context.ObserveSource(array, {}).error(), ExecutionStatus::TypeError);
  EXPECT_FALSE(context.SourceVersion(array, {}));
  EXPECT_EQ(Heap::ArrayLength(array), 3U);
  heap.Collect();
  EXPECT_EQ(Heap::ArrayLength(array), 3U);
  EXPECT_EQ(context.source_owner_count(), 0U);
}

TEST(ReactiveSourceTest,
     ComputedSourceBorrowSurvivesDirectoryGrowthAndGcWithoutRetainingDeadOwners) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  std::uint64_t identity = 0;
  {
    const auto cell = Value::Object(heap.AllocateInstance(context.computation_layout()));
    ASSERT_NE(cell.AsObject(), nullptr);
    const RootRange root(heap, &cell, 1);
    const auto source = context.ObserveComputationSource(*cell.AsObject());
    ASSERT_TRUE(source);
    auto* record = *source;
    identity = record->stamp.identity;
    constexpr std::size_t kOwnerCount = 128;
    std::array<Value, kOwnerCount> owners;
    const RootRange owners_root(heap, owners.data(), owners.size());
    const auto* layout = isolate.CreateClassLayout(0, {});
    for (std::size_t index = 0; index < owners.size(); ++index) {
      owners[index] = Value::Object(heap.AllocateInstance(*layout));
      ASSERT_NE(owners[index].AsObject(), nullptr);
      heap.WriteRootBarrier(std::span(owners).subspan(index, 1));
      ASSERT_TRUE(context.ObserveSource(*owners[index].AsObject(), {.value = 7}));
      ASSERT_EQ(*context.ObserveComputationSource(*cell.AsObject()), record);
    }
    context.ComputedChanged(*cell.AsObject());
    EXPECT_EQ(record->stamp.version, 1U);
    EXPECT_EQ(context.SourceVersion(*cell.AsObject(), {}), record->stamp);
    // 已进入标记期的对象属于本轮浮动垃圾；先结束旧轮，再验证断开根后的新一轮。
    heap.FinishCollection();
    owners = {};
    heap.Collect();
    EXPECT_EQ(context.source_owner_count(), 1U);
    EXPECT_EQ(*context.ObserveComputationSource(*cell.AsObject()), record);
  }
  heap.Collect();
  EXPECT_EQ(context.source_owner_count(), 0U);
  const auto fresh = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(fresh.AsObject(), nullptr);
  const RootRange root(heap, &fresh, 1);
  const auto source = context.ObserveComputationSource(*fresh.AsObject());
  ASSERT_TRUE(source);
  EXPECT_GT((*source)->stamp.identity, identity);
}

TEST(ReactiveSourceTest, FailedComputedSourcePreparationCanRetryAndCachedReadsDoNotAllocate) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto cell = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(cell.AsObject(), nullptr);
  const RootRange root(heap, &cell, 1);
  heap.SetAllocationLimit(0);
  EXPECT_EQ(context.ObserveComputationSource(*cell.AsObject()).error(),
            ExecutionStatus::OutOfMemory);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  const auto source = context.ObserveComputationSource(*cell.AsObject());
  ASSERT_TRUE(source);
  heap.SetAllocationLimit(0);
  EXPECT_EQ(*context.ObserveComputationSource(*cell.AsObject()), *source);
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
      EXPECT_GT((*source)->stamp.identity, previous);
      previous = (*source)->stamp.identity;
      heap.Collect();
      EXPECT_EQ(context.source_owner_count(), 1U);
    }
    heap.Collect();
    EXPECT_EQ(context.source_owner_count(), 0U);
    EXPECT_EQ(heap.object_count(), 0U);
  }
}

TEST(ReactiveSourceTest, OwnerSlotsRemainStableAcrossRetirementReuseAndDirectoryGrowth) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  constexpr std::size_t kOwnerCount = 64;
  const DeclarationId declaration{.value = 42};
  std::array<Value, kOwnerCount> owners;
  std::array<ReactiveVersion, kOwnerCount> versions;
  const RootRange roots(heap, owners.data(), owners.size());
  for (std::size_t index = 0; index < owners.size(); ++index) {
    owners[index] = Value::Object(heap.AllocateInstance(*layout));
    ASSERT_NE(owners[index].AsObject(), nullptr);
    const auto version = context.ObserveSource(*owners[index].AsObject(), declaration);
    ASSERT_TRUE(version);
    versions[index] = (*version)->stamp;
  }
  EXPECT_EQ(context.source_owner_count(), owners.size());
  for (std::size_t index = 0; index < owners.size(); index += 2) {
    owners[index] = Value::Null();
  }
  heap.Collect();
  EXPECT_EQ(context.source_owner_count(), owners.size() / 2);
  std::array<Value, kOwnerCount> replacements;
  const RootRange replacement_roots(heap, replacements.data(), replacements.size());
  for (auto& replacement : replacements) {
    replacement = Value::Object(heap.AllocateInstance(*layout));
    ASSERT_NE(replacement.AsObject(), nullptr);
    auto& object = *replacement.AsObject();
    const auto source = context.ObserveSource(object, declaration);
    ASSERT_TRUE(source);
    EXPECT_GT((*source)->stamp.identity, versions.back().identity);
    context.SourceChanged(object, declaration);
    EXPECT_EQ((*source)->stamp.version, 1U);
  }
  EXPECT_EQ(context.source_owner_count(), (owners.size() / 2) + replacements.size());
  for (std::size_t index = 1; index < owners.size(); index += 2) {
    EXPECT_EQ(context.SourceVersion(*owners[index].AsObject(), declaration), versions[index]);
  }
}

TEST(ReactiveSourceTest, FieldRecordsStayStableAcrossSortedInsertionGrowthFailureAndGc) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  const auto owner = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(owner.AsObject(), nullptr);
  const RootRange root(heap, &owner, 1);
  constexpr std::size_t kFields = 64;
  std::array<ReactiveSourceRecord*, kFields> records{};
  for (std::size_t index = 0; index < kFields; ++index) {
    const DeclarationId declaration{.value = kFields - index};
    const auto observed = context.ObserveSource(*owner.AsObject(), declaration);
    ASSERT_TRUE(observed);
    records[index] = *observed;
    heap.Collect();
    for (std::size_t previous = 0; previous <= index; ++previous) {
      auto* retained = records[previous];
      const auto repeated = context.ObserveSource(*owner.AsObject(), retained->declaration);
      ASSERT_TRUE(repeated);
      EXPECT_EQ(*repeated, retained);
      context.SourceChanged(*owner.AsObject(), retained->declaration);
      EXPECT_EQ(retained->stamp.version, index - previous + 1);
    }
  }
  heap.SetAllocationLimit(0);
  EXPECT_EQ(context.ObserveSource(*owner.AsObject(), {.value = kFields + 1}).error(),
            ExecutionStatus::OutOfMemory);
  for (auto* record : records) {
    const auto retained = context.ObserveSource(*owner.AsObject(), record->declaration);
    ASSERT_TRUE(retained);
    EXPECT_EQ(*retained, record);
  }
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  EXPECT_TRUE(context.ObserveSource(*owner.AsObject(), {.value = kFields + 1}));
}

TEST(ReactiveSourceTest, OwnerHandlesSurviveReloadableFieldStorageMigration) {
  constexpr DeclarationId kFirstField{.value = 11};
  constexpr DeclarationId kSecondField{.value = 22};
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  auto* nominal =
      isolate.CreateNominalType({.kind = NominalKind::Class, .interfaces = {}, .declaration = {}});
  ClassLayoutOptions options;
  options.nominal = nominal;
  options.storage = ClassStorage::Reloadable;
  options.field_declarations = {kFirstField, kSecondField};
  const auto* layout = isolate.CreateClassLayout(2, {}, options);
  const auto value = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(value.AsObject(), nullptr);
  const RootRange root(heap, &value, 1);
  auto& owner = *value.AsObject();
  ASSERT_TRUE(heap.SetField(owner, 0, Value::Integer(42)));
  const auto source = context.ObserveSource(owner, kFirstField);
  ASSERT_TRUE(source);
  context.SourceChanged(owner, kFirstField);
  const auto previous = (*source)->stamp;
  options.field_declarations.resize(1);
  const auto* replacement = isolate.CreateClassLayout(1, {}, options);
  const auto migration = heap.PrepareInstanceMigration(owner, *replacement);
  ASSERT_TRUE(migration);
  (*migration)->Commit();
  heap.Collect();
  EXPECT_EQ(Heap::LoadField(owner, 0).AsInteger(), 42);
  EXPECT_EQ(context.SourceVersion(owner, kFirstField), previous);
  context.SourceChanged(owner, kFirstField);
  EXPECT_EQ((*source)->stamp.identity, previous.identity);
  EXPECT_EQ((*source)->stamp.version, previous.version + 1);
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
