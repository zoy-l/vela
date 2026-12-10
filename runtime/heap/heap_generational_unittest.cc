#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

#include <gtest/gtest.h>

#include "runtime/async/future.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

TEST(GenerationalHeapTest, MinorPreservesOldEdgesAndFullReclaimsOldGarbage) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
                  GcStrategy::kGenerational);
  auto& heap = isolate.heap();
  const std::array<std::uint32_t, 1> references{0};
  const auto* layout = isolate.CreateClassLayout(1, references);
  auto owner = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(owner.AsObject(), nullptr);
  const auto* address = owner.AsObject();
  const RootRange root(heap, &owner, 1);
  heap.Collect();
  constexpr std::size_t kCycles = 35;
  for (std::size_t cycle = 0; cycle < kCycles; ++cycle) {
    auto* text = heap.AllocateString("young value");
    ASSERT_NE(text, nullptr);
    ASSERT_TRUE(heap.SetField(*owner.AsObject(), 0, Value::String(text)));
    ASSERT_NE(heap.AllocateString("garbage"), nullptr);
    heap.StartCollection(GcCollection::kScheduled);
    heap.FinishCollection();
    const auto loaded = Heap::GetField(*owner.AsObject(), 0);
    ASSERT_TRUE(loaded);
    ASSERT_TRUE(loaded->IsString());
    EXPECT_EQ(loaded->AsString()->value(), "young value");
    EXPECT_EQ(owner.AsObject(), address);
  }
  EXPECT_EQ(heap.minor_collections(), 33U);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 2U);
  owner = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST(GenerationalHeapTest, SharedStringDiscoveredInFieldsIsPromotedBeforeTheNextMinor) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
                  GcStrategy::kGenerational);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(2, std::array<std::uint32_t, 2>{0, 1});
  auto owner = Value::Object(heap.AllocateInstance(*layout));
  ASSERT_NE(owner.AsObject(), nullptr);
  const RootRange root(heap, &owner, 1);
  heap.Collect();
  const auto shared = Value::String(heap.AllocateString("promoted field"));
  ASSERT_NE(shared.AsString(), nullptr);
  ASSERT_TRUE(heap.SetField(*owner.AsObject(), 0, shared));
  ASSERT_TRUE(heap.SetField(*owner.AsObject(), 1, shared));
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  auto young_parent = Value::Object(heap.AllocateInstance(*layout, std::array{shared, shared}));
  ASSERT_NE(young_parent.AsObject(), nullptr);
  const RootRange young_root(heap, &young_parent, 1);
  ASSERT_NE(heap.AllocateString("unreachable"), nullptr);
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  ASSERT_EQ(heap.minor_collections(), 2U);
  EXPECT_EQ(heap.object_count(), 3U);
  EXPECT_EQ(Heap::LoadField(*young_parent.AsObject(), 1).AsString()->value(), "promoted field");
  owner = Value::Null();
  young_parent = Value::Null();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST(GenerationalHeapTest, RememberedArrayAndMapRetainYoungReferences) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
                  GcStrategy::kGenerational);
  auto& heap = isolate.heap();
  const auto* array_layout =
      isolate.CreateArrayLayout({.element = {.kind = ValueKind::String, .nullable = true}});
  const auto* map_layout = isolate.CreateCollectionLayout({
      .keys = {.element = {.kind = ValueKind::Integer}},
      .values = ArrayLayout{.element = {.kind = ValueKind::String}},
  });
  const std::array owners{
      Value::Object(heap.AllocateArray(*array_layout, 8192)),
      Value::Object(heap.AllocateCollection(*map_layout)),
  };
  ASSERT_NE(owners[0].AsObject(), nullptr);
  ASSERT_NE(owners[1].AsObject(), nullptr);
  const RootRange roots(heap, owners.data(), owners.size());
  heap.Collect();
  const auto text = Value::String(heap.AllocateString("retained"));
  ASSERT_NE(text.AsString(), nullptr);
  ASSERT_TRUE(heap.SetElement(*owners[0].AsObject(), 8191, text));
  ASSERT_TRUE(heap.InsertCollection(*owners[1].AsObject(), Value::Integer(42), text));
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 3U);
  const auto loaded = heap.GetElement(*owners[0].AsObject(), 8191);
  ASSERT_TRUE(loaded);
  EXPECT_EQ(loaded->AsString()->value(), "retained");
  EXPECT_EQ(heap.remembered_objects(), 0U);
}

TEST(GenerationalHeapTest, AllocationPressureStartsFullBeforeTheMinorLimit) {
  constexpr std::size_t kThreshold = 8192;
  constexpr std::size_t kAllocations = 512;
  Heap heap(kThreshold, GcScheduling::kHostDriven, GcStrategy::kGenerational);
  heap.Collect();
  Value value;
  const RootRange root(heap, &value, 1);
  for (std::size_t index = 0; index < kAllocations; ++index) {
    auto* text = heap.AllocateString("pressure from short-lived allocations");
    ASSERT_NE(text, nullptr);
    value = Value::String(text);
  }

  heap.FinishCollection();
  EXPECT_EQ(heap.minor_collections(), 1U);
  EXPECT_EQ(heap.full_collections(), 1U);
  heap.StartCollection(GcCollection::kScheduled);
  EXPECT_EQ(heap.full_collections(), 2U);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 1U);
  EXPECT_EQ(value.AsString()->value(), "pressure from short-lived allocations");
}

TEST(GenerationalHeapTest, AllocationAfterSweepResumesMarkingAndStillPromotesEveryNewObject) {
  constexpr auto kThreshold = std::numeric_limits<std::size_t>::max();
  Isolate isolate(kThreshold, GcScheduling::kHostDriven, GcStrategy::kGenerational);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  auto* pending = heap.AllocateInstance(*layout);
  ASSERT_NE(pending, nullptr);
  Value root;
  const RootRange roots(heap, &root, 1);
  heap.StartCollection();
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);

  const std::array fields{Value::Object(pending)};
  auto* parent = heap.AllocateInstance(*layout, fields);
  ASSERT_NE(parent, nullptr);
  ASSERT_EQ(heap.phase(), GcPhase::Mark);
  auto* child = heap.AllocateInstance(*layout);
  ASSERT_NE(child, nullptr);
  ASSERT_TRUE(heap.SetField(*parent, 0, Value::Object(child)));
  root = Value::Object(parent);
  heap.FinishCollection();

  heap.StartCollection(GcCollection::kScheduled);
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*child));
  heap.FinishCollection();
  const auto field = Heap::GetField(*parent, 0);
  ASSERT_TRUE(field);
  EXPECT_EQ(field->AsObject(), child);
  EXPECT_EQ(heap.object_count(), 2U);
}

TEST(GenerationalHeapTest, MutableFutureStateIsRescannedAfterPromotion) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
                  GcStrategy::kGenerational);
  auto& heap = isolate.heap();
  const auto owner =
      Value::Object(heap.AllocateFuture(Future::PendingInternal(isolate.scheduler())));
  ASSERT_NE(owner.AsObject(), nullptr);
  const RootRange root(heap, &owner, 1);
  heap.Collect();
  auto* future = Heap::GetFuture(*owner.AsObject());
  ASSERT_NE(future, nullptr);
  const auto value = Value::String(heap.AllocateString("future result"));
  ASSERT_TRUE(future->Complete(value));
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  const auto result = future->succeeded_value();
  ASSERT_TRUE(result);
  EXPECT_EQ(result->AsString()->value(), "future result");
  EXPECT_EQ(heap.object_count(), 2U);
}

TEST(GenerationalHeapTest, FullCollectionAfterAnyMinorParityRetracesOldGraph) {
  for (std::size_t minors : {1U, 2U, 3U, 16U}) {
    SCOPED_TRACE(minors);
    Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
                    GcStrategy::kGenerational);
    auto& heap = isolate.heap();
    const auto* layout =
        isolate.CreateArrayLayout({.element = {.kind = ValueKind::String, .nullable = true}});
    auto root = Value::Object(heap.AllocateArray(*layout, 1));
    const RootRange roots(heap, &root, 1);
    ASSERT_TRUE(heap.SetElement(*root.AsObject(), 0, Value::String(heap.AllocateString("old"))));
    heap.Collect();
    for (std::size_t cycle = 0; cycle < minors; ++cycle) {
      heap.StartCollection(GcCollection::kScheduled);
      heap.FinishCollection();
    }
    root = Value::Null();
    heap.Collect();
    EXPECT_EQ(heap.object_count(), 0U);
  }
}

}  // namespace
}  // namespace vela::runtime
