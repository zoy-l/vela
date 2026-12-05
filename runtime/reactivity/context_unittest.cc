#include "runtime/reactivity/context.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <vector>

#include <absl/cleanup/cleanup.h>
#include <gtest/gtest.h>

#include "base/declaration.h"
#include "base/execution_status.h"
#include "base/inline_layout.h"
#include "base/reactivity.h"
#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_abi.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_image_test_support.h"
#include "runtime/native/native_instance.h"
#include "runtime/reactivity/dependency_storage.h"
#include "runtime/reactivity/native_computed.h"
#include "runtime/reactivity/native_fields.h"
#include "runtime/reactivity/sources.h"
#include "runtime/reactivity/storage.h"
#include "runtime/strings/string.h"
#include "runtime/value/host_object.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "runtime/value/value_operations.h"

namespace vela::runtime {
namespace {

TEST(ReactiveSourceTest, ComputedMetadataKeepsOnlyManagedEdgesInTheTracingLayout) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto& layout = isolate.reactivity().computation_layout();
  auto references = std::vector(layout.reference_fields().begin(), layout.reference_fields().end());
  auto expected = std::vector(kComputedReferenceFields.begin(), kComputedReferenceFields.end());
  std::ranges::sort(references);
  std::ranges::sort(expected);
  EXPECT_EQ(references, expected);
  const auto retained = Value::Object(heap.AllocateInstance(layout));
  ASSERT_NE(retained.AsObject(), nullptr);
  const RootRange root(heap, &retained, 1);
  auto& cell = *retained.AsObject();
  constexpr std::int64_t kPayload = -7;
  for (std::uint32_t slot = 0; slot < kComputedStorageFieldCount; ++slot) {
    const auto field = static_cast<ComputedStorageField>(slot);
    if (!IsComputedPayloadField(field)) {
      continue;
    }
    ASSERT_TRUE(heap.SetField(cell, slot, Value::Integer(-1)));
    reactive_internal::Store(heap, cell, field, Value::Null());
    EXPECT_EQ(reactive_internal::Read(cell, field).AsInteger(), 0);
    EXPECT_TRUE(Heap::LoadField(cell, slot).IsInteger());
    reactive_internal::Store(heap, cell, field, Value::Integer(kPayload));
    EXPECT_EQ(reactive_internal::Read(cell, field).AsInteger(), kPayload);
  }
  EXPECT_TRUE(reactive_internal::Read(cell, ComputedStorageField::SuccessfulEpoch).IsNull());
  reactive_internal::Store(heap, cell, ComputedStorageField::SuccessfulEpoch, Value::Integer(0));
  EXPECT_TRUE(reactive_internal::Read(cell, ComputedStorageField::SuccessfulEpoch).IsInteger());
  const auto* child_layout = isolate.CreateClassLayout(0, {});
  std::array<HeapObject*, kComputedReferenceFields.size()> children{};
  for (std::size_t index = 0; index < children.size(); ++index) {
    children[index] = heap.AllocateInstance(*child_layout);
    ASSERT_NE(children[index], nullptr);
    reactive_internal::Store(heap, cell,
                             static_cast<ComputedStorageField>(kComputedReferenceFields[index]),
                             Value::Object(children[index]));
  }
  heap.Collect();
  for (std::size_t index = 0; index < children.size(); ++index) {
    const auto value = reactive_internal::Read(
        cell, static_cast<ComputedStorageField>(kComputedReferenceFields[index]));
    EXPECT_EQ(value.AsObject(), children[index]);
    EXPECT_EQ(Heap::ClassOf(*value.AsObject()), child_layout);
  }
}

TEST(ReactiveSourceTest, CompactSubscriberEntriesBoundTraversalAndKeepOrderAcrossRemovalAndOom) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  const auto owner = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(owner.AsObject(), nullptr);
  const RootRange owner_root(heap, &owner, 1);
  const auto source = context.ObserveSource(*owner.AsObject(), {.value = 7});
  ASSERT_TRUE(source);
  const auto computation = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(computation.AsObject(), nullptr);
  const RootRange computation_root(heap, &computation, 1);
  auto& consumer = *computation.AsObject();
  constexpr std::size_t kCount = 1024;
  std::array<ReactiveDependency, kCount> records;
  for (auto& record : records) {
    record.source = *source;
    ASSERT_TRUE(ReactiveSources::Link(heap, consumer, record));
  }
  auto& subscribers = (*source)->subscribers;
  heap.SetAllocationLimit(0);
  for (std::size_t index = 0; index + 1 < records.size(); ++index) {
    ReactiveSources::Unlink(heap, records[index]);
    EXPECT_LE(subscribers.values().size(), 2 * (records.size() - index - 1));
  }
  auto& last = records.back();
  EXPECT_EQ(&ReactiveSources::Consumer(last), &consumer);
  EXPECT_LE(subscribers.values().size(), 2U);
  ReactiveSources::Unlink(heap, last);
  EXPECT_TRUE(subscribers.IsEmpty());
  ASSERT_TRUE(ReactiveSources::Link(heap, consumer, records[2]));
  const auto rejected = ReactiveSources::Link(heap, consumer, records[0]);
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error(), ExecutionStatus::OutOfMemory);
  EXPECT_FALSE(records[0].IsLinked());
  EXPECT_EQ(subscribers.values().front().record, &records[2]);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  ASSERT_TRUE(ReactiveSources::Link(heap, consumer, records[0]));
  ASSERT_TRUE(ReactiveSources::Link(heap, consumer, records[1]));
  heap.SetAllocationLimit(0);
  ReactiveSources::Unlink(heap, records[0]);
  ReactiveSources::Unlink(heap, records[2]);
  EXPECT_EQ(subscribers.values().front().record, &records[1]);
  EXPECT_EQ(records[1].source_slot, 0U);
  ReactiveSources::Unlink(heap, records[1]);
  EXPECT_TRUE(subscribers.values().empty());
}

TEST(ReactiveSourceTest, SubscriberGrowthKeepsOnlyRecordsStillLinkedAfterCollection) {
  constexpr std::size_t kRecordCount = 5;
  for (const bool retire_all : {false, true}) {
    Isolate isolate(1);
    auto& heap = isolate.heap();
    auto& context = isolate.reactivity();
    const auto* layout = isolate.CreateClassLayout(0, {});
    const auto owner = Value::Object(heap.AllocateInstance(*layout));
    ASSERT_NE(owner.AsObject(), nullptr);
    const RootRange owner_root(heap, &owner, 1);
    const auto source = context.ObserveSource(*owner.AsObject(), {.value = 7});
    ASSERT_TRUE(source);
    const auto computation = Value::Object(heap.AllocateInstance(context.computation_layout()));
    ASSERT_NE(computation.AsObject(), nullptr);
    const RootRange computation_root(heap, &computation, 1);
    auto& consumer = *computation.AsObject();
    std::array<ReactiveDependency, kRecordCount> records;
    for (auto& record : records) {
      record.source = *source;
    }
    for (std::size_t index = 0; index < 4; ++index) {
      ASSERT_TRUE(ReactiveSources::Link(heap, consumer, records[index]));
    }
    std::array retiring{
        &records[1],
        &records[3],
        records.data(),
        &records[2],
    };
    bool retired = false;
    struct Retirement final {
      Retirement(Heap& owning_heap,
                 std::span<ReactiveDependency* const> retiring_records,
                 bool& retired_flag) noexcept
          : heap(&owning_heap), records(retiring_records), retired(&retired_flag) {}

      Heap* heap;
      std::span<ReactiveDependency* const> records;
      bool* retired;
    } retirement(heap, std::span(retiring).first(retire_all ? retiring.size() : 2), retired);
    const absl::Cleanup collect = [&] { heap.Collect(); };
    ClassLayoutOptions options;
    options.storage = ClassStorage::Host;
    const auto* host_layout = isolate.CreateClassLayout(0, {}, options);
    const auto wrapped = heap.WrapHostObject(*host_layout, sizeof(retirement),
                                             HostObjectStorage(
                                                 &retirement, +[](void* pointer) noexcept {
                                                   auto& value = *static_cast<Retirement*>(pointer);
                                                   for (auto* record : value.records) {
                                                     ReactiveSources::Unlink(*value.heap, *record);
                                                   }
                                                   *value.retired = true;
                                                 }));
    ASSERT_TRUE(wrapped);
    heap.StartCollection();
    ASSERT_TRUE(ReactiveSources::Link(heap, consumer, records[4]));
    ASSERT_TRUE(retired);
    const auto remaining = (*source)->subscribers.values();
    ASSERT_EQ(remaining.size(), retire_all ? 1U : 3U);
    if (!retire_all) {
      EXPECT_EQ(remaining[0].record, records.data());
      EXPECT_EQ(remaining[1].record, &records[2]);
      EXPECT_EQ(records[2].source_slot, 1U);
    }
    EXPECT_EQ(remaining.back().record, &records[4]);
    for (auto& record : records) {
      if (record.IsLinked()) {
        ReactiveSources::Unlink(heap, record);
      }
    }
  }
}

TEST(ReactiveSourceTest, FixedSignalReadsReuseOrderedRecordsWithoutAllocatingOrLosingVersions) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, test::EmptyImage());
  ASSERT_TRUE(instance);
  NativeExecution execution(**instance);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(1, {});
  std::array<Value, 2> retained;
  const RootRange roots(heap, retained.data(), retained.size());
  retained[0] = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(retained[0].AsObject(), nullptr);
  auto& owner = *retained[0].AsObject();
  ASSERT_TRUE(heap.SetField(owner, 0, Value::Integer(42)));
  retained[1] = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(retained[1].AsObject(), nullptr);
  auto& cell = *retained[1].AsObject();
  constexpr DeclarationId kField{.value = 7};
  heap.SetAllocationLimit(0);
  const auto untracked = TryReadFixedSignal(execution, owner, kField, 0);
  ASSERT_TRUE(untracked);
  EXPECT_EQ(untracked->AsInteger(), 42);
  EXPECT_EQ(context.source_owner_count(), 0U);
  {
    const ReactiveComputationScope collecting(context, cell);
    EXPECT_FALSE(TryReadFixedSignal(execution, owner, kField, 0));
    EXPECT_EQ(reactive_internal::DependencyHead(cell), nullptr);
    EXPECT_EQ(context.source_owner_count(), 0U);
    heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
    ASSERT_TRUE(context.ObserveSource(owner, kField));
    heap.SetAllocationLimit(0);
    ASSERT_TRUE(RecordReactiveSignalRead(isolate, owner, kField));
    auto* record = reactive_internal::ReadDependencyCursor(cell).record;
    ASSERT_EQ(record, &reactive_internal::ComputationDependencies(cell).first);
    const auto before = record->version;
    context.SourceChanged(owner, kField);
    heap.SetAllocationLimit(0);
    const auto cached = TryReadFixedSignal(execution, owner, kField, 0);
    ASSERT_TRUE(cached);
    EXPECT_EQ(cached->AsInteger(), 42);
    EXPECT_EQ(record->version, before + 1);
    EXPECT_EQ(reactive_internal::ReadDependencyCursor(cell).record, record);
  }
}

TEST(ReactiveSourceTest, DependencyBlockGrowthKeepsItsFirstSourceAliveAfterFailureAndCollection) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(1, {});
  std::array<Value, 3> retained;
  const RootRange roots(heap, retained.data(), retained.size());
  retained[0] = Value::Object(heap.AllocateInstance(context.computation_layout()));
  retained[1] = Value::Object(heap.AllocateInstance(*layout));
  retained[2] = Value::Object(heap.AllocateInstance(*layout));
  for (const auto value : retained) {
    ASSERT_NE(value.AsObject(), nullptr);
  }
  auto& cell = *retained[0].AsObject();
  auto& first = *retained[1].AsObject();
  auto& second = *retained[2].AsObject();
  ASSERT_TRUE(heap.SetField(first, 0, Value::Integer(20)));
  ASSERT_TRUE(heap.SetField(second, 0, Value::Integer(22)));
  constexpr DeclarationId kField{.value = 7};
  ASSERT_TRUE(context.ObserveSource(second, kField));
  const ReactiveComputationScope collecting(context, cell);
  ASSERT_TRUE(RecordReactiveSignalRead(isolate, first, kField));
  retained[1] = Value::Null();
  heap.Collect();
  EXPECT_EQ(Heap::LoadField(first, 0).AsInteger(), 20);
  heap.SetAllocationLimit(0);
  const auto failed = RecordReactiveSignalRead(isolate, second, kField);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ExecutionStatus::OutOfMemory);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  heap.Collect();
  EXPECT_EQ(Heap::LoadField(first, 0).AsInteger(), 20);
  ASSERT_TRUE(RecordReactiveSignalRead(isolate, second, kField));
  retained[2] = Value::Null();
  heap.Collect();
  EXPECT_EQ(Heap::LoadField(first, 0).AsInteger(), 20);
  EXPECT_EQ(Heap::LoadField(second, 0).AsInteger(), 22);
  ASSERT_TRUE(RecordReactiveSignalRead(isolate, first, kField));
  ASSERT_TRUE(RecordReactiveSignalRead(isolate, second, kField));
  const auto* record = reactive_internal::DependencyHead(cell);
  ASSERT_NE(record, nullptr);
  const auto* next = record->next;
  ASSERT_NE(next, nullptr);
  EXPECT_EQ(next->next, nullptr);
}

TEST(ReactiveSourceTest, SmallReadSetSurvivesFailedPromotionAndCollection) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  const auto cell = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(cell.AsObject(), nullptr);
  const RootRange cell_root(heap, &cell, 1);
  constexpr std::size_t kSources = 4;
  constexpr DeclarationId kField{.value = 7};
  std::array<Value, kSources> owners;
  const RootRange roots(heap, owners.data(), owners.size());
  for (auto& owner : owners) {
    owner = Value::Object(heap.AllocateInstance(*layout));
    ASSERT_NE(owner.AsObject(), nullptr);
    ASSERT_TRUE(context.ObserveSource(*owner.AsObject(), kField));
  }
  auto& computation = *cell.AsObject();
  const ReactiveComputationScope collecting(context, computation);
  const auto prefix = std::span(owners).first(kSources - 1);
  for (auto& owner : prefix) {
    ASSERT_TRUE(RecordReactiveSignalRead(isolate, *owner.AsObject(), kField));
    owner = Value::Null();
  }
  using reactive_internal::Read;
  EXPECT_TRUE(Read(computation, ComputedStorageField::DependencyIndex).IsNull());
  const auto* head = reactive_internal::DependencyHead(computation);
  // 溢出块还有空位；空 Map 可分配，迁移其首项时失败。
  heap.SetAllocationCountLimit(heap.allocation_statistics().count + 1);
  const auto failed = RecordReactiveSignalRead(isolate, *owners.back().AsObject(), kField);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ExecutionStatus::OutOfMemory);
  heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
  heap.Collect();
  EXPECT_TRUE(Read(computation, ComputedStorageField::DependencyIndex).IsNull());
  EXPECT_EQ(reactive_internal::DependencyHead(computation), head);
  EXPECT_EQ(context.source_owner_count(), kSources);
  ASSERT_TRUE(RecordReactiveSignalRead(isolate, *owners.back().AsObject(), kField));
  const auto* promoted = Read(computation, ComputedStorageField::DependencyIndex).AsObjectOrNull();
  ASSERT_NE(promoted, nullptr);
  EXPECT_EQ(Heap::KindOf(*promoted), ObjectKind::Collection);
  heap.Collect();
  EXPECT_EQ(context.source_owner_count(), kSources);
}

TEST(ReactiveSourceTest, FixedSignalWritesPreservePayloadVersionsAndLogicalFieldOffsets) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, test::EmptyImage());
  ASSERT_TRUE(instance);
  NativeExecution execution(**instance);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  auto* layout = isolate.CreateClassLayout(2, {});
  layout->BindValueFields({{.offset = 1, .declaration = {}}});
  const auto retained = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(retained.AsObject(), nullptr);
  const RootRange root(heap, &retained, 1);
  auto& owner = *retained.AsObject();
  constexpr DeclarationId kField{.value = 7};
  const auto source = context.ObserveSource(owner, kField);
  ASSERT_TRUE(source);
  constexpr std::uint64_t kFirstNaN = 0x7ff8000000000001ULL;
  constexpr std::uint64_t kSecondNaN = 0xfff8000000000042ULL;
  ASSERT_TRUE(heap.SetField(owner, 1, Value::Double(std::bit_cast<double>(kFirstNaN))));
  auto input = EncodeNativeValue(Value::Double(std::bit_cast<double>(kSecondNaN)));
  heap.SetAllocationLimit(0);
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, kField.value, 0, &input),
            ToNativeStatus(ExecutionStatus::ReactiveWriteOutsideUpdate));
  EXPECT_EQ(std::bit_cast<std::uint64_t>(Heap::LoadField(owner, 1).AsDouble()), kFirstNaN);
  const auto update = ReactiveUpdateScope::Enter(context);
  ASSERT_TRUE(update);
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, kField.value, 0, &input),
            ToNativeStatus(ExecutionStatus::Returned));
  EXPECT_EQ(std::bit_cast<std::uint64_t>(Heap::LoadField(owner, 1).AsDouble()), kSecondNaN);
  EXPECT_EQ((*source)->stamp.version, 0U);
  input = EncodeNativeValue(Value::Double(0.0));
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, kField.value, 0, &input),
            ToNativeStatus(ExecutionStatus::Returned));
  input = EncodeNativeValue(Value::Double(-0.0));
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, kField.value, 0, &input),
            ToNativeStatus(ExecutionStatus::Returned));
  EXPECT_EQ((*source)->stamp.version, 2U);
  EXPECT_EQ(std::bit_cast<std::uint64_t>(Heap::LoadField(owner, 1).AsDouble()),
            std::bit_cast<std::uint64_t>(-0.0));
  EXPECT_TRUE(Heap::LoadField(owner, 0).IsNull());
  const auto collection = ReactiveReadScope::Collect(context);
  constexpr double kRejectedValue = 42.0;
  input = EncodeNativeValue(Value::Double(kRejectedValue));
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, kField.value, 0, &input),
            ToNativeStatus(ExecutionStatus::ReactiveReadOnly));
  EXPECT_EQ((*source)->stamp.version, 2U);
}

TEST(ReactiveSourceTest, EqualSignalReferencesStillPublishTheReplacementDuringCollection) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, test::EmptyImage());
  ASSERT_TRUE(instance);
  NativeExecution execution(**instance);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  const auto retained = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(retained.AsObject(), nullptr);
  const RootRange root(heap, &retained, 1);
  auto& owner = *retained.AsObject();
  ASSERT_TRUE(heap.SetField(owner, 0, Value::String(heap.AllocateString("equal signal payload"))));
  constexpr DeclarationId kField{.value = 7};
  const auto source = context.ObserveSource(owner, kField);
  ASSERT_TRUE(source);
  auto* replacement = heap.AllocateString("equal signal payload");
  ASSERT_NE(replacement, nullptr);
  const auto input = EncodeNativeValue(Value::String(replacement));
  const auto update = ReactiveUpdateScope::Enter(context);
  ASSERT_TRUE(update);
  heap.StartCollection();
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, kField.value, 0, &input),
            ToNativeStatus(ExecutionStatus::Returned));
  heap.FinishCollection();
  EXPECT_EQ(Heap::LoadField(owner, 0).AsString(), replacement);
  EXPECT_EQ(replacement->value(), "equal signal payload");
  EXPECT_EQ((*source)->stamp.version, 0U);
}

TEST(ReactiveSourceTest, NullableStructSignalWritesKeepTheirSnapshotAndFailureBoundary) {
  Isolate isolate(1);
  const auto instance = NativeInstance::Instantiate(isolate, test::EmptyImage());
  ASSERT_TRUE(instance);
  NativeExecution execution(**instance);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  ClassLayoutOptions options;
  options.nominal =
      isolate.CreateNominalType({.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}});
  options.value_slots = {InlineSlotKind::Integer};
  const auto* nested = isolate.CreateClassLayout(1, {}, options);
  auto* layout = isolate.CreateClassLayout(2, {});
  layout->BindValueFields({{.offset = 0, .layout = nested, .nullable = true, .declaration = {}}});
  const auto retained = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(retained.AsObject(), nullptr);
  const RootRange root(heap, &retained, 1);
  auto& owner = *retained.AsObject();
  ASSERT_TRUE(heap.SetField(owner, 0, Value::Boolean(true)));
  ASSERT_TRUE(heap.SetField(owner, 1, Value::Integer(42)));
  const auto input = EncodeNativeValue(Value::Null());
  const auto update = ReactiveUpdateScope::Enter(context);
  ASSERT_TRUE(update);
  heap.SetAllocationLimit(0);
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, 0, 0, &input),
            ToNativeStatus(ExecutionStatus::OutOfMemory));
  EXPECT_TRUE(Heap::LoadField(owner, 0).AsBoolean());
  EXPECT_EQ(Heap::LoadField(owner, 1).AsInteger(), 42);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  EXPECT_EQ(vela_native_v1_write_signal_field(&execution, &owner, 0, 0, &input),
            ToNativeStatus(ExecutionStatus::Returned));
  EXPECT_FALSE(Heap::LoadField(owner, 0).AsBoolean());
  EXPECT_EQ(Heap::LoadField(owner, 1).AsInteger(), 0);
}

TEST(ReactiveSourceTest, InlineAndBlockedDependencyRecordsTraceTheirSources) {
  constexpr std::uint64_t kSeen = 0xfedcba9876543210ULL;
  constexpr std::uint64_t kUpdatedSeen = 0x8000000010000001ULL;
  Isolate isolate(1);
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto* layout = isolate.CreateClassLayout(0, {});
  heap.Collect();
  const auto baseline = heap.object_count();
  auto retained = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(retained.AsObject(), nullptr);
  const RootRange root(heap, &retained, 1);
  auto& cell = *retained.AsObject();
  constexpr std::array declarations{DeclarationId{.value = 17}, DeclarationId{.value = 18}};
  std::array<ReactiveDependency*, declarations.size()> records{};
  {
    const ReactiveComputationScope collecting(context, cell);
    reactive_internal::Store(heap, cell, ComputedStorageField::Epoch,
                             reactive_internal::EncodeCounter(kSeen));
    for (std::size_t index = 0; index < declarations.size(); ++index) {
      const auto owner = Value::Object(heap.AllocateInstance(*layout));
      ASSERT_NE(owner.AsObject(), nullptr);
      const RootRange owner_root(heap, &owner, 1);
      const auto source = context.ObserveSource(*owner.AsObject(), declarations[index]);
      ASSERT_TRUE(source);
      const auto collected = RecordReactiveRead(isolate, **source, ReactiveDependencyKind::Signal);
      ASSERT_TRUE(collected);
      auto& record = **collected;
      EXPECT_EQ(record.source, *source);
      EXPECT_EQ(record.source->owner, owner.AsObject());
      EXPECT_FALSE(record.IsLinked());
      EXPECT_EQ(record.seen, kSeen);
      record.successful = true;
      records[index] = &record;
    }
  }
  EXPECT_EQ(records[0], &reactive_internal::ComputationDependencies(cell).first);
  ASSERT_NE(records[1]->block, nullptr);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), baseline + 4);
  EXPECT_EQ(context.source_owner_count(), 2U);
  for (auto* record : records) {
    EXPECT_EQ(record->seen, kSeen);
    EXPECT_TRUE(record->successful);
    record->seen = kUpdatedSeen;
    EXPECT_EQ(record->seen, kUpdatedSeen);
    EXPECT_EQ(record->kind, ReactiveDependencyKind::Signal);
    EXPECT_TRUE(record->successful);
  }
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
  EXPECT_EQ(context.validation_epoch(), 2U);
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
  constexpr std::size_t kOwners = 160;
  constexpr std::uint64_t kFaultCases = 12;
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
    context.ComputedChanged(*cell.AsObject(), nullptr);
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

TEST(ReactiveSourceTest, UnobservedComputedChangesOnlyAdvanceCacheValidationEpoch) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto& context = isolate.reactivity();
  const auto cell = Value::Object(heap.AllocateInstance(context.computation_layout()));
  ASSERT_NE(cell.AsObject(), nullptr);
  const RootRange root(heap, &cell, 1);
  const auto epoch = context.validation_epoch();
  heap.SetAllocationLimit(0);
  context.ComputedChanged(*cell.AsObject(), nullptr);
  EXPECT_EQ(context.validation_epoch(), epoch + 1);
  EXPECT_EQ(context.source_owner_count(), 0U);
  EXPECT_FALSE(context.SourceVersion(*cell.AsObject(), {}));
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  const auto source = context.ObserveComputationSource(*cell.AsObject());
  ASSERT_TRUE(source);
  EXPECT_EQ((*source)->stamp.version, 0U);
  context.ComputedChanged(*cell.AsObject(), nullptr);
  EXPECT_EQ((*source)->stamp.version, 1U);
  EXPECT_EQ(context.validation_epoch(), epoch + 2);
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
  constexpr std::size_t kOwnerCount = 160;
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

TEST(ReactiveContextTest, NestedReadonlyScopesKeepPublicationBlockedUntilTheOuterExit) {
  Isolate isolate;
  auto& context = isolate.reactivity();
  auto& control = isolate.native_control();
  bool published = false;
  ASSERT_TRUE(control.ScheduleSafepoint([&] { published = true; }));
  {
    const auto outer = ReactiveReadScope::Collect(context);
    {
      const auto inner = ReactiveReadScope::Commit(context);
      EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
      EXPECT_FALSE(published);
    }
    EXPECT_EQ(context.phase(), ReactivePhase::Collection);
    EXPECT_FALSE(control.CanPublish());
    EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
    EXPECT_FALSE(published);
  }
  EXPECT_TRUE(control.CanPublish());
  EXPECT_EQ(control.ProcessSafepoint(), ExecutionStatus::Returned);
  EXPECT_TRUE(published);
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
