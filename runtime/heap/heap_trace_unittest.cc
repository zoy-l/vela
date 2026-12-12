#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "base/inline_layout.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/root_buffer.h"
#include "runtime/isolate/isolate.h"
#include "runtime/strings/string.h"
#include "runtime/testing/gc_test_support.h"
#include "runtime/testing/heap_memory_test_support.h"
#include "runtime/value/host_object.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"
#include "vela/types.h"

namespace vela::runtime {
namespace {

constexpr std::uint32_t kWideCount = 1024;

class InlineReferenceTraceStrategyTest : public testing::TestWithParam<GcStrategy> {};

const ClassLayout* CreateHostLayout(Isolate& isolate) {
  ClassLayoutOptions options;
  options.storage = ClassStorage::Host;
  return isolate.CreateClassLayout(0, {}, std::move(options));
}

const ClassLayout* CreateReferenceStruct(Isolate& isolate, std::uint32_t count) {
  std::vector<std::uint32_t> references(count);
  std::ranges::iota(references, 0);
  return isolate.CreateClassLayout(
      count, references,
      {
          .callable = {},
          .interfaces = {},
          .nominal = isolate.CreateNominalType(
              {.kind = NominalKind::Struct, .interfaces = {}, .declaration = {}}),
          .field_declarations = {},
          .value_slots = std::vector(count, InlineSlotKind::Reference),
      });
}

void SlowHostDestructor(void* pointer) noexcept {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(200);
  while (std::chrono::steady_clock::now() < deadline) {
  }
  ++**static_cast<std::size_t**>(pointer);
}

TEST(IncrementalTimeBudgetTest, StopsAfterSlowDestructorAndResumesAtTheNextObject) {
  constexpr std::size_t kObjects = 8;
  std::size_t destroyed = 0;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = CreateHostLayout(isolate);
  for (std::size_t index = 0; index < kObjects; ++index) {
    auto construction = heap.PrepareHostConstruction(*layout, sizeof(std::size_t*),
                                                     alignof(std::size_t*), &SlowHostDestructor);
    ASSERT_TRUE(construction);
    std::construct_at(static_cast<std::size_t**>(construction->pointer()), &destroyed);
    ASSERT_TRUE(heap.PublishHostConstruction(std::move(*construction)));
  }
  heap.StartCollection();
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  const auto before = destroyed;
  heap.Step(std::numeric_limits<std::size_t>::max());
  EXPECT_EQ(destroyed - before, 1U);
  EXPECT_TRUE(heap.IsCollecting());
  heap.FinishCollection();
  EXPECT_EQ(destroyed, kObjects);
  EXPECT_EQ(heap.object_count(), 0U);
}

struct PublishingHost final {
  RootBuffer* roots;
  HeapObject* target;
  std::size_t* destroyed;
};

void PublishRootOnHostDestruction(void* pointer) noexcept {
  auto& host = *static_cast<PublishingHost*>(pointer);
  host.roots->Set(0, Value::Object(host.target));
  ++*host.destroyed;
  std::destroy_at(&host);
}

TEST(IncrementalTimeBudgetTest, HostBatchYieldsWhenADestructorPublishesAnUnmarkedGraph) {
  constexpr std::size_t kHosts = 8;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  RootBuffer roots(heap, 1);
  ASSERT_TRUE(roots.IsAllocated());
  const auto* node_layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  auto* child = heap.AllocateString("published by host destructor");
  ASSERT_NE(child, nullptr);
  auto* target = heap.AllocateInstance(*node_layout, std::array{Value::String(child)});
  ASSERT_NE(target, nullptr);
  const auto* host_layout = CreateHostLayout(isolate);
  std::size_t destroyed = 0;
  for (std::size_t index = 0; index < kHosts; ++index) {
    auto construction =
        heap.PrepareHostConstruction(*host_layout, sizeof(PublishingHost), alignof(PublishingHost),
                                     &PublishRootOnHostDestruction);
    ASSERT_TRUE(construction);
    std::construct_at(static_cast<PublishingHost*>(construction->pointer()), &roots, target,
                      &destroyed);
    ASSERT_TRUE(heap.PublishHostConstruction(std::move(*construction)));
  }
  heap.StartCollection();
  test::FinishMarking(heap);
  heap.Step(1);
  EXPECT_EQ(destroyed, 1U);
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  heap.FinishCollection();
  EXPECT_EQ(destroyed, kHosts);
  EXPECT_EQ(heap.object_count(), 2U);
  EXPECT_EQ(roots.values().front().AsObject(), target);
  EXPECT_EQ(Heap::LoadField(*target, 0).AsString(), child);
}

TEST(IncrementalTimeBudgetTest, TrivialSweepBatchYieldsBeforeTheNextOwnedPayload) {
  constexpr std::size_t kStrings = 150;
  std::size_t destroyed = 0;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = CreateHostLayout(isolate);
  auto construction = heap.PrepareHostConstruction(*layout, sizeof(std::size_t*),
                                                   alignof(std::size_t*), &SlowHostDestructor);
  ASSERT_TRUE(construction);
  std::construct_at(static_cast<std::size_t**>(construction->pointer()), &destroyed);
  ASSERT_TRUE(heap.PublishHostConstruction(std::move(*construction)));
  for (std::size_t index = 0; index < kStrings; ++index) {
    ASSERT_NE(heap.AllocateString("temporary pooled string"), nullptr);
  }
  auto* retained = heap.AllocateString("retained pooled neighbor");
  ASSERT_NE(retained, nullptr);
  const auto value = Value::String(retained);
  const RootRange root(heap, &value, 1);
  heap.StartCollection();
  while (heap.object_count() > 2) {
    heap.Step(1);
    EXPECT_EQ(destroyed, 0U);
  }
  heap.Step(1);
  EXPECT_EQ(destroyed, 1U);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 1U);
  EXPECT_EQ(value.AsString(), retained);
  EXPECT_EQ(retained->value(), "retained pooled neighbor");
}

TEST(IncrementalTimeBudgetTest,
     PooledBatchPreservesLiveSlotsAndExternalAllocationsAcrossPageReuse) {
  constexpr std::size_t kCount = 1536;
  constexpr std::size_t kNativeBytes = 96;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  auto* native = static_cast<std::byte*>(heap.AllocateNative(kNativeBytes));
  ASSERT_NE(native, nullptr);
  const auto native_bytes = std::span(native, kNativeBytes);
  native_bytes.front() = test::kFirstSentinelByte;
  native_bytes.back() = test::kLastSentinelByte;
  std::array<Value, kCount / 3> live;
  const RootRange roots(heap, live.data(), live.size());
  for (std::size_t index = 0; index < kCount; ++index) {
    const auto value = Value::String(heap.AllocateString("pooled allocation with live neighbors"));
    ASSERT_NE(value.AsString(), nullptr);
    if (index % 3 == 0) {
      live[index / 3] = value;
    }
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), live.size());
  const auto retained_bytes = heap.allocated_bytes();
  for (std::size_t index = 0; index < kCount; ++index) {
    ASSERT_NE(heap.AllocateString("reusing swept slots leaves rooted objects intact"), nullptr);
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), live.size());
  EXPECT_EQ(heap.allocated_bytes(), retained_bytes);
  EXPECT_EQ(native_bytes.front(), test::kFirstSentinelByte);
  EXPECT_EQ(native_bytes.back(), test::kLastSentinelByte);
  for (const auto value : live) {
    EXPECT_EQ(value.AsString()->value(), "pooled allocation with live neighbors");
  }
  heap.FreeNative(native);
  live.fill(Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

TEST(IncrementalTimeBudgetTest, SweepsInlineArraysTogetherAndReleasesGrownStorageSeparately) {
  constexpr std::size_t kCount = 128;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  auto* grown = heap.AllocateArray(*layout, 1);
  ASSERT_NE(grown, nullptr);
  ASSERT_TRUE(heap.ReserveArray(*grown, kCount));
  const auto grown_bytes = heap.allocated_bytes();
  for (std::size_t index = 0; index < kCount; ++index) {
    ASSERT_NE(heap.AllocateArray(*layout, 2), nullptr);
  }
  heap.StartCollection();
  test::FinishMarking(heap);
  heap.Step(1);
  EXPECT_LT(heap.object_count(), kCount);
  while (heap.object_count() > 1) {
    heap.Step(1);
  }
  EXPECT_EQ(heap.object_count(), 1U);
  EXPECT_EQ(heap.allocated_bytes(), grown_bytes);
  heap.FinishCollection();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

TEST(IncrementalTimeBudgetTest, BatchesLocalCompletersAndViewsButKeepsRootedProducersAlive) {
  constexpr std::size_t kCount = 64;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  auto* retained = heap.AllocateCompleter(nullptr);
  ASSERT_NE(retained, nullptr);
  auto view = Value::Object(heap.AllocateCompleterView(*retained));
  ASSERT_NE(view.AsObject(), nullptr);
  const RootRange root(heap, &view, 1);
  for (std::size_t index = 0; index < kCount; ++index) {
    auto* producer = heap.AllocateCompleter(nullptr);
    ASSERT_NE(producer, nullptr);
    ASSERT_NE(heap.AllocateCompleterView(*producer), nullptr);
  }
  heap.StartCollection();
  test::FinishMarking(heap);
  const auto count = heap.object_count();
  heap.Step(1);
  EXPECT_LT(heap.object_count(), count - 2);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 2U);
  ASSERT_TRUE(Heap::GetCompleter(*retained)->CompleteInteger(42));
  const auto result = Heap::GetFuture(*view.AsObject())->succeeded_value();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->IsInteger());
  EXPECT_EQ(result->AsInteger(), 42);
  view = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

TEST(IncrementalTimeBudgetTest, SweepsLocalIntegerFuturesTogetherAndRetainsSharedCompletion) {
  constexpr std::size_t kCount = 128;
  constexpr std::int64_t kSharedResult = 42;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  auto* object = heap.AllocateIntegerFuture(kSharedResult);
  ASSERT_NE(object, nullptr);
  const auto shared = Heap::GetFuture(*object)->Rooted();
  for (std::size_t index = 0; index < kCount; ++index) {
    ASSERT_NE(heap.AllocateIntegerFuture(static_cast<std::int64_t>(index)), nullptr);
  }
  heap.StartCollection();
  test::FinishMarking(heap);
  const auto count = heap.object_count();
  heap.Step(1);
  EXPECT_LT(heap.object_count(), count - 1);
  EXPECT_GT(heap.object_count(), 1U);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 0U);
  const auto value = shared.succeeded_value();
  ASSERT_TRUE(value);
  EXPECT_EQ(value->AsInteger(), 42);
}

class SegmentedTraceTest : public testing::TestWithParam<std::uint8_t> {};

class BatchedInstanceTraceTest : public testing::TestWithParam<GcStrategy> {};

TEST_P(BatchedInstanceTraceTest, YieldsBeforeTheWholeChainAndPreservesWritesToScannedNodes) {
  constexpr std::size_t kNodes = 256;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven, GetParam());
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(2, std::array<std::uint32_t, 2>{0, 1});
  const auto* leaf_layout = isolate.CreateClassLayout(0, {});
  auto head = Value::Null();
  const RootRange root(heap, &head, 1);
  HeapObject* tail = nullptr;
  for (std::size_t index = 0; index < kNodes; ++index) {
    const std::array fields{head, Value::Null()};
    auto* node = heap.AllocateInstance(*layout, fields);
    ASSERT_NE(node, nullptr);
    if (tail == nullptr) {
      tail = node;
    }
    head = Value::Object(node);
  }
  auto* orphan = heap.AllocateInstance(*leaf_layout);
  ASSERT_NE(orphan, nullptr);
  const auto* address = head.AsObject();
  heap.StartCollection();
  heap.Step(1);
  EXPECT_TRUE(heap.IsCollecting());
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*tail));
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*orphan));
  ASSERT_TRUE(heap.SetField(*head.AsObject(), 1, Value::Object(orphan)));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), kNodes + 1);
  EXPECT_EQ(head.AsObject(), address);
  EXPECT_EQ(Heap::LoadField(*address, 1).AsObject(), orphan);
  head = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST_P(BatchedInstanceTraceTest, ResumesACycleWithSharedBranchesAcrossSteps) {
  constexpr std::size_t kNodes = 192;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven, GetParam());
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(2, std::array<std::uint32_t, 2>{0, 1});
  std::array<HeapObject*, kNodes> nodes{};
  for (auto& node : nodes) {
    node = heap.AllocateInstance(*layout);
    ASSERT_NE(node, nullptr);
  }
  auto* branch = heap.AllocateInstance(*layout);
  auto* text = heap.AllocateString("shared branch");
  ASSERT_NE(branch, nullptr);
  ASSERT_NE(text, nullptr);
  ASSERT_TRUE(heap.SetField(*branch, 0, Value::String(text)));
  for (std::size_t index = 0; index < nodes.size(); ++index) {
    auto& node = *nodes[index];
    auto* next = nodes[(index + 1) % nodes.size()];
    ASSERT_TRUE(heap.SetField(node, 0, Value::Object(next)));
    ASSERT_TRUE(heap.SetField(node, 1, Value::Object(branch)));
  }
  auto head = Value::Object(nodes.front());
  const RootRange root(heap, &head, 1);
  heap.StartCollection(GcCollection::kScheduled);
  heap.Step(1);
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*nodes.back()));
  heap.FinishCollection();
  ASSERT_EQ(heap.object_count(), kNodes + 2);
  EXPECT_EQ(Heap::LoadField(*nodes.back(), 0).AsObject(), nodes.front());
  EXPECT_EQ(Heap::LoadField(*branch, 0).AsString()->value(), "shared branch");
  head = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

INSTANTIATE_TEST_SUITE_P(IncrementalAndGenerational,
                         BatchedInstanceTraceTest,
                         testing::Values(GcStrategy::kIncremental, GcStrategy::kGenerational));

TEST_P(SegmentedTraceTest, DefersUnscannedReferencesAndPreservesWritesBehindCursor) {
  Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  const auto kind = GetParam();
  Value owner;
  const RootRange root(heap, &owner, 1);
  const auto* child_layout = isolate.CreateClassLayout(0, {});
  if (kind == 0) {
    const auto* layout = isolate.CreateCollectionLayout({
        .keys = {.element = {.kind = ValueKind::Integer}},
        .values = ArrayLayout{.element = {.kind = ValueKind::Object, .nullable = true}},
    });
    owner = Value::Object(heap.AllocateCollection(*layout, kWideCount));
  } else if (kind == 1) {
    owner = Value::Object(heap.AllocateValueSlots(kWideCount));
  } else {
    std::vector<std::uint32_t> references(kWideCount);
    std::ranges::iota(references, 0);
    const auto* layout = isolate.CreateClassLayout(kWideCount, references);
    owner = Value::Object(heap.AllocateInstance(*layout));
  }
  ASSERT_NE(owner.AsObject(), nullptr);
  auto& object = *owner.AsObject();
  const auto store = [&](std::uint32_t index, Value value) {
    if (kind == 0) {
      ASSERT_TRUE(heap.InsertCollection(object, Value::Integer(index), value));
    } else if (kind == 1) {
      heap.SetValueSlot(object, index, value);
    } else {
      ASSERT_TRUE(heap.SetField(object, index, value));
    }
  };
  std::vector<HeapObject*> children;
  for (std::uint32_t index = 0; index < kWideCount; ++index) {
    auto* child = heap.AllocateInstance(*child_layout);
    ASSERT_NE(child, nullptr);
    children.push_back(child);
    store(index, Value::Object(child));
  }
  const auto tail = Value::Object(children.back());
  heap.StartCollection();
  heap.Step(1);
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*children.front()));
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*children.back()));

  store(0, tail);
  store(kWideCount - 1, Value::Null());
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), kWideCount + 1U);
  EXPECT_EQ(Heap::ClassOf(*children.back()), child_layout);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), kWideCount);
}

INSTANTIATE_TEST_SUITE_P(MapSlotsAndInstance,
                         SegmentedTraceTest,
                         testing::Values<std::uint8_t>(0, 1, 2));

TEST(SegmentedCollectionTest, CompactionDeletionAndClearResetTheScanCursor) {
  Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateCollectionLayout({
      .keys = {.element = {.kind = ValueKind::Integer}},
      .values = ArrayLayout{.element = {.kind = ValueKind::String}},
  });
  auto owner = Value::Object(heap.AllocateCollection(*layout, kWideCount));
  ASSERT_NE(owner.AsObject(), nullptr);
  const RootRange root(heap, &owner, 1);
  auto& map = *owner.AsObject();
  for (std::uint32_t index = 0; index < kWideCount; ++index) {
    ASSERT_TRUE(heap.InsertCollection(map, Value::Integer(index),
                                      Value::String(heap.AllocateString("before compaction"))));
  }
  heap.StartCollection();
  heap.Step(1);
  for (std::uint32_t index = 0; index < kWideCount / 2; ++index) {
    ASSERT_EQ(Heap::RemoveCollection(map, Value::Integer(index)), Removal::Removed);
  }
  // used 已达容量；本次插入通过 ResizeCollection 压实剩余条目并重写物理索引。
  ASSERT_TRUE(heap.InsertCollection(map, Value::Integer(kWideCount),
                                    Value::String(heap.AllocateString("after compaction"))));
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), (kWideCount / 2U) + 2U);
  const auto found = Heap::FindCollectionValue(map, Value::Integer(kWideCount));
  ASSERT_TRUE(found);
  ASSERT_TRUE(*found);
  EXPECT_EQ((*found)->AsString()->value(), "after compaction");

  heap.StartCollection();
  heap.Step(1);
  ASSERT_TRUE(Heap::ClearCollection(map));
  ASSERT_TRUE(heap.InsertCollection(map, Value::Integer(0),
                                    Value::String(heap.AllocateString("after clear"))));
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 2U);
}

TEST(SegmentedCollectionTest, SweepRootPublicationResumesMarkingBeforeReclaimingChildren) {
  Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  auto* child = heap.AllocateString("sweep child");
  ASSERT_NE(child, nullptr);
  auto* slots = heap.AllocateValueSlots(kWideCount);
  ASSERT_NE(slots, nullptr);
  heap.SetValueSlot(*slots, kWideCount - 1, Value::String(child));
  Value root = Value::String(heap.AllocateString("sweep sentinel"));
  const RootRange roots(heap, &root, 1);
  heap.StartCollection();
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  root = Value::Object(slots);
  heap.WriteRootBarrier(std::span(&root, 1));
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  heap.Step(1);
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  heap.FinishCollection();
  EXPECT_EQ(Heap::ValueSlots(*slots).back().AsString()->value(), "sweep child");
}

TEST(SegmentedArrayTest, LargeInlineWriteBarrierResumesTheOwnerScanIncrementally) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* record = CreateReferenceStruct(isolate, kWideCount);
  const auto* child_layout = isolate.CreateClassLayout(0, {});
  std::vector<Value> fields(kWideCount, Value::Null());
  auto* child = heap.AllocateInstance(*child_layout);
  ASSERT_NE(child, nullptr);
  fields.back() = Value::Object(child);
  const auto source = Value::Object(heap.AllocateInstance(*record, fields));
  ASSERT_NE(source.AsObject(), nullptr);
  const auto* array_layout = isolate.CreateArrayLayout({
      .element = {.kind = ValueKind::Object, .nominal = &record->nominal_type()},
      .value_layout = record,
  });
  Value array = Value::Object(heap.AllocateArray(*array_layout, 1));
  ASSERT_NE(array.AsObject(), nullptr);
  ASSERT_TRUE(heap.SetElement(*array.AsObject(), 0, source));
  const RootRange root(heap, &array, 1);
  heap.StartCollection();
  heap.Step(1);
  ASSERT_TRUE(heap.SetElement(*array.AsObject(), 0, source));
  EXPECT_TRUE(heap.IsCollecting());
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*child));
  constexpr auto kFieldsPerStep = test::kTraceBytesPerWorkUnit / sizeof(Value);
  constexpr auto kTraceSteps = (kWideCount + kFieldsPerStep - 1) / kFieldsPerStep;
  for (std::size_t step = 0; step < kTraceSteps; ++step) {
    heap.Step(1);
  }
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*child));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 2U);
}

TEST(SegmentedArrayTest, StepClampsUnboundedCallerBudgetToThePauseWorkLimit) {
  constexpr std::uint32_t kReferences = 4096;
  constexpr auto kReferencesPerWorkUnit = test::kTraceBytesPerWorkUnit / sizeof(Value);
  constexpr auto kStepReferenceLimit = kReferencesPerWorkUnit * test::kWorkUnitsPerStep;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* record = CreateReferenceStruct(isolate, kReferences);
  const auto* child_layout = isolate.CreateClassLayout(0, {});
  std::vector<Value> fields;
  fields.reserve(kReferences);
  for (std::uint32_t index = 0; index < kReferences; ++index) {
    fields.push_back(Value::Object(heap.AllocateInstance(*child_layout)));
    ASSERT_NE(fields.back().AsObject(), nullptr);
  }
  const auto source = Value::Object(heap.AllocateInstance(*record, fields));
  ASSERT_NE(source.AsObject(), nullptr);
  const auto* array_layout = isolate.CreateArrayLayout({
      .element = {.kind = ValueKind::Object, .nominal = &record->nominal_type()},
      .value_layout = record,
  });
  Value array = Value::Object(heap.AllocateArray(*array_layout, 1));
  ASSERT_NE(array.AsObject(), nullptr);
  ASSERT_TRUE(heap.SetElement(*array.AsObject(), 0, source));
  const RootRange root(heap, &array, 1);

  heap.StartCollection();
  heap.Step(std::numeric_limits<std::size_t>::max());
  // 时间预算可能在第一个工作单元后就耗尽。
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*fields[kReferencesPerWorkUnit - 1].AsObject()));
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*fields[kStepReferenceLimit].AsObject()));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), kReferences + 1U);
}

class InlineTraceTest : public testing::TestWithParam<std::tuple<std::uint8_t, bool>> {};

TEST(SegmentedArrayTest, RemovalRestartsTheShiftedElementsPartialReferenceScan) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* record = CreateReferenceStruct(isolate, kWideCount);
  const auto* child_layout = isolate.CreateClassLayout(0, {});
  auto* child = heap.AllocateInstance(*child_layout);
  ASSERT_NE(child, nullptr);
  std::vector<Value> fields(kWideCount, Value::Null());
  const auto first = Value::Object(heap.AllocateInstance(*record, fields));
  ASSERT_NE(first.AsObject(), nullptr);
  fields.front() = Value::Object(child);
  const auto second = Value::Object(heap.AllocateInstance(*record, fields));
  ASSERT_NE(second.AsObject(), nullptr);
  const auto* elements = isolate.CreateArrayLayout({
      .element = {.kind = ValueKind::Object, .nominal = &record->nominal_type()},
      .value_layout = record,
  });
  const auto owner = Value::Object(heap.AllocateArray(*elements, 2));
  ASSERT_NE(owner.AsObject(), nullptr);
  ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 0, first));
  ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 1, second));
  const RootRange root(heap, &owner, 1);
  heap.StartCollection();
  heap.Step(1);
  ASSERT_FALSE(heap.IsMarkedForCurrentCollection(*child));
  ASSERT_TRUE(heap.ShiftArray(*owner.AsObject()));
  heap.Step(1);
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*child));
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 2U);
}

TEST_P(InlineReferenceTraceStrategyTest, MixedPhysicalSlotsKeepObjectStringAndDynamicReferences) {
  constexpr std::uint32_t kFields = 5;
  const auto strategy = GetParam();
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven, strategy);
  auto& heap = isolate.heap();
  const auto* child_layout = isolate.CreateClassLayout(0, {});
  const auto* record = isolate.CreateClassLayout(kFields, std::array<std::uint32_t, 4>{1, 2, 3, 4},
                                                 {
                                                     .callable = {},
                                                     .interfaces = {},
                                                     .nominal = isolate.CreateNominalType({
                                                         .kind = NominalKind::Struct,
                                                         .interfaces = {},
                                                         .declaration = {},
                                                     }),
                                                     .field_declarations = {},
                                                     .value_slots =
                                                         {
                                                             InlineSlotKind::Integer,
                                                             InlineSlotKind::Reference,
                                                             InlineSlotKind::String,
                                                             InlineSlotKind::Dynamic,
                                                             InlineSlotKind::Dynamic,
                                                         },
                                                 });
  const std::array fields{
      Value::Integer(42),
      Value::Object(heap.AllocateInstance(*child_layout)),
      Value::String(heap.AllocateString("physical string")),
      Value::Object(heap.AllocateInstance(*child_layout)),
      Value::String(heap.AllocateString("dynamic string")),
  };
  const auto source = Value::Object(heap.AllocateInstance(*record, fields));
  const auto* elements = isolate.CreateArrayLayout({
      .element =
          {
              .kind = ValueKind::Object,
              .nominal = &record->nominal_type(),
              .nullable = true,
          },
      .value_layout = record,
  });
  const auto owner = Value::Object(heap.AllocateArray(*elements, 2));
  ASSERT_NE(owner.AsObject(), nullptr);
  ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 0, source));
  ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 1, Value::Null()));
  const RootRange root(heap, &owner, 1);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 5U);
  EXPECT_EQ(Heap::ClassOf(*fields[1].AsObject()), child_layout);
  EXPECT_EQ(fields[2].AsString()->value(), "physical string");
  EXPECT_EQ(Heap::ClassOf(*fields[3].AsObject()), child_layout);
  EXPECT_EQ(fields[4].AsString()->value(), "dynamic string");
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 5U);
  ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 0, Value::Null()));
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
}

INSTANTIATE_TEST_SUITE_P(GcStrategies,
                         InlineReferenceTraceStrategyTest,
                         testing::Values(GcStrategy::kIncremental, GcStrategy::kGenerational));

TEST_P(InlineTraceTest, SplitsSingleElementAndPreservesWritesBeforeItsFieldCursor) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto [kind, nullable] = GetParam();
  const auto* record = CreateReferenceStruct(isolate, kWideCount);
  const auto* child_layout = isolate.CreateClassLayout(0, {});
  std::vector<Value> fields;
  fields.reserve(kWideCount);
  for (std::uint32_t index = 0; index < kWideCount; ++index) {
    auto* child = heap.AllocateInstance(*child_layout);
    ASSERT_NE(child, nullptr);
    fields.push_back(Value::Object(child));
  }
  const auto source = Value::Object(heap.AllocateInstance(*record, fields));
  ASSERT_NE(source.AsObject(), nullptr);
  const ArrayLayout elements{
      .element =
          {
              .kind = ValueKind::Object,
              .nominal = &record->nominal_type(),
              .nullable = nullable,
          },
      .value_layout = record,
  };
  Value owner;
  if (kind == 0) {
    owner = Value::Object(heap.AllocateArray(*isolate.CreateArrayLayout(elements), 1));
    ASSERT_NE(owner.AsObject(), nullptr);
    ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 0, source));
  } else if (kind == 1) {
    owner = Value::Object(heap.AllocateCollection(*isolate.CreateCollectionLayout({
        .keys = {.element = {.kind = ValueKind::Integer}},
        .values = elements,
    })));
    ASSERT_NE(owner.AsObject(), nullptr);
    ASSERT_TRUE(heap.InsertCollection(*owner.AsObject(), Value::Integer(0), source));
  } else {
    owner =
        Value::Object(heap.AllocateCollection(*isolate.CreateCollectionLayout({.keys = elements})));
    ASSERT_NE(owner.AsObject(), nullptr);
    ASSERT_TRUE(heap.InsertCollection(*owner.AsObject(), source, Value::Null()));
  }
  const RootRange root(heap, &owner, 1);
  heap.StartCollection();
  heap.Step(1);
  if (kind == 1) {
    // Map 先处理标量键，再从值的第一个引用字段开始。
    heap.Step(1);
  }
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*fields.front().AsObject()));
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*fields.back().AsObject()));
  ASSERT_TRUE(heap.SetField(*source.AsObject(), 0, fields.back()));
  ASSERT_TRUE(heap.SetField(*source.AsObject(), kWideCount - 1, Value::Null()));
  if (kind == 0) {
    ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 0, source));
    if (nullable) {
      ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 0, Value::Null()));
      heap.Step(1);
      ASSERT_TRUE(heap.SetElement(*owner.AsObject(), 0, source));
    }
    ASSERT_TRUE(heap.ReverseArray(*owner.AsObject()));
  } else if (kind == 1) {
    ASSERT_TRUE(heap.InsertCollection(*owner.AsObject(), Value::Integer(0), source));
    ASSERT_TRUE(Heap::ClearCollection(*owner.AsObject()));
    ASSERT_TRUE(heap.InsertCollection(*owner.AsObject(), Value::Integer(1), source));
  } else {
    ASSERT_TRUE(Heap::ClearCollection(*owner.AsObject()));
    ASSERT_TRUE(heap.InsertCollection(*owner.AsObject(), source, Value::Null()));
  }
  heap.FinishCollection();
  // 首字段的旧引用在本轮已扫描，允许保留到下一轮；源装箱不属于根。
  const auto retained_after_collection = kWideCount + (kind == 0 ? 1U : 2U);
  EXPECT_EQ(heap.object_count(), retained_after_collection);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), kWideCount);
  EXPECT_EQ(Heap::ClassOf(*fields.back().AsObject()), child_layout);
}

INSTANTIATE_TEST_SUITE_P(ArrayMapAndSet,
                         InlineTraceTest,
                         testing::Combine(testing::Values<std::uint8_t>(0, 1, 2), testing::Bool()));

}  // namespace
}  // namespace vela::runtime
