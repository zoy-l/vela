#include "runtime/heap/root_buffer.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/strings/string.h"
#include "runtime/testing/gc_test_support.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr std::size_t kTwoChunks = 2048;
constexpr std::size_t kFourChunks = 4096;
constexpr std::size_t kManyRoots = 65536;
constexpr std::size_t kUnscannedSlot = 1500;
constexpr std::size_t kMixedRoots = 8;
constexpr std::size_t kStepBudget = 16;

class RootBufferStrategyTest : public testing::TestWithParam<GcStrategy> {};

TEST_P(RootBufferStrategyTest, BorrowedRootsRemarkNewStringsAndObjectEdges) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven, GetParam());
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  auto* first = heap.AllocateString("initial roots");
  auto* appended = heap.AllocateString("published before remark");
  auto* child = heap.AllocateString("reachable through the new root");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(appended, nullptr);
  ASSERT_NE(child, nullptr);
  auto* parent = heap.AllocateInstance(*layout, std::array{Value::String(child)});
  ASSERT_NE(parent, nullptr);
  std::array values{Value::String(first), Value::String(first), Value::Object(nullptr)};
  const RootRange roots(heap, values.data(), values.size());
  heap.StartCollection(GcCollection::kScheduled);
  values[1] = Value::String(appended);
  values[2] = Value::Object(parent);
  heap.FinishCollection();
  ASSERT_EQ(heap.object_count(), 4U);
  EXPECT_EQ(values[1].AsString()->value(), "published before remark");
  EXPECT_EQ(Heap::LoadField(*parent, 0).AsString(), child);
  values.fill(Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST_P(RootBufferStrategyTest, MixedRootKindsCountSharedStringsOnceAcrossFullAndMinorCollections) {
  const auto strategy = GetParam();
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven, strategy);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  auto* first = heap.AllocateString("shared root");
  auto* child = heap.AllocateString("object edge and direct root");
  ASSERT_NE(first, nullptr);
  ASSERT_NE(child, nullptr);
  auto* node = heap.AllocateInstance(*layout, std::array{Value::String(child)});
  ASSERT_NE(node, nullptr);
  RootBuffer roots(heap, kMixedRoots);
  ASSERT_TRUE(roots.IsAllocated());
  const std::array values{
      Value::String(first), Value::String(first), Value::String(nullptr), Value::Object(nullptr),
      Value::Object(node),  Value::String(child), Value::Integer(42),     Value::Boolean(true),
  };
  for (std::size_t index = 0; index < values.size(); ++index) {
    roots.Set(index, values[index]);
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 3U);
  auto* young = heap.AllocateString("young shared root");
  ASSERT_NE(young, nullptr);
  roots.Set(0, Value::String(young));
  roots.Set(1, Value::String(young));
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  EXPECT_EQ(roots.values()[0].AsString()->value(), "young shared root");
  EXPECT_EQ(Heap::LoadField(*node, 0).AsString(), child);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 3U);
  for (std::size_t index = 0; index < values.size(); ++index) {
    roots.Set(index, Value::Null());
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST_P(RootBufferStrategyTest, FixedLeafInstanceRootsPromoteOnceAndLeaveTheUnscannedSuffix) {
  const auto strategy = GetParam();
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven, strategy);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(0, {});
  auto* first = heap.AllocateInstance(*layout);
  auto* last = heap.AllocateInstance(*layout);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(last, nullptr);
  RootBuffer roots(heap, kTwoChunks);
  ASSERT_TRUE(roots.IsAllocated());
  roots.Set(0, Value::Object(first));
  roots.Set(1, Value::Object(first));
  roots.Set(kTwoChunks - 1, Value::Object(last));
  heap.StartCollection();
  heap.Step(1);
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*first));
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*last));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 2U);
  auto* young = heap.AllocateInstance(*layout);
  ASSERT_NE(young, nullptr);
  roots.Set(0, Value::Object(young));
  roots.Set(1, Value::Object(young));
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  EXPECT_EQ(Heap::ClassOf(*roots.values()[0].AsObject()), layout);
  roots.Set(kTwoChunks - 1, Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
  roots.Set(0, Value::Null());
  roots.Set(1, Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST(RootBufferTest, RootMovementBehindCursorRetainsValue) {
  Heap heap(std::numeric_limits<std::size_t>::max());
  RootBuffer roots(heap, kTwoChunks);
  ASSERT_TRUE(roots.IsAllocated());
  auto* text = heap.AllocateString("moved root");
  ASSERT_NE(text, nullptr);
  roots.Set(kUnscannedSlot, Value::String(text));
  heap.StartCollection();
  ASSERT_EQ(heap.phase(), GcPhase::Roots);
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Roots);
  roots.Set(0, roots.values()[kUnscannedSlot]);
  roots.Set(kUnscannedSlot, Value::Null());
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 1U);
  EXPECT_EQ(roots.values()[0].AsString()->value(), "moved root");
}

TEST(RootBufferTest, WriteInsideScannedEqualPrefixRetainsBothReferences) {
  Heap heap(std::numeric_limits<std::size_t>::max());
  RootBuffer roots(heap, kFourChunks);
  ASSERT_TRUE(roots.IsAllocated());
  auto* repeated = heap.AllocateString("repeated root");
  auto* inserted = heap.AllocateString("inserted root");
  ASSERT_NE(repeated, nullptr);
  ASSERT_NE(inserted, nullptr);
  for (std::size_t index = 0; index < kTwoChunks; ++index) {
    roots.Set(index, Value::String(repeated));
  }

  heap.StartCollection();
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Roots);
  roots.Set(kUnscannedSlot, Value::String(inserted));
  heap.FinishCollection();
  ASSERT_EQ(heap.object_count(), 2U);

  heap.Collect();
  ASSERT_EQ(heap.object_count(), 2U);
  EXPECT_EQ(roots.values().front().AsString()->value(), "repeated root");
  EXPECT_EQ(roots.values()[kUnscannedSlot].AsString()->value(), "inserted root");
}

TEST(RootBufferTest, DestructionRemovesActiveScanAndReclaimsStorage) {
  Heap heap(std::numeric_limits<std::size_t>::max());
  const auto baseline = heap.allocated_bytes();
  {
    RootBuffer roots(heap, kFourChunks);
    ASSERT_TRUE(roots.IsAllocated());
    roots.Set(kFourChunks - 1, Value::String(heap.AllocateString("unscanned")));
    heap.StartCollection();
    heap.Step(1);
  }
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.allocated_bytes(), baseline);
}

TEST(RootBufferTest, WritesDuringSweepRetainTransitiveGraph) {
  Isolate isolate(std::numeric_limits<std::size_t>::max());
  auto& heap = isolate.heap();
  RootBuffer roots(heap, 1);
  ASSERT_TRUE(roots.IsAllocated());
  const auto* layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  const auto text = Value::String(heap.AllocateString("child"));
  const auto owner = Value::Object(heap.AllocateInstance(*layout, std::array{text}));
  const auto sentinel = Value::String(heap.AllocateString("sentinel"));
  const RootRange sentinel_root(heap, &sentinel, 1);
  heap.StartCollection();
  test::FinishMarking(heap);
  roots.Set(0, owner);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 3U);
  const auto field = Heap::GetField(*owner.AsObject(), 0);
  ASSERT_TRUE(field);
  EXPECT_EQ(field->AsString()->value(), "child");
}

TEST(RootBufferTest, AllocationFailurePublishesNoExternalRoot) {
  Isolate isolate;
  auto& heap = isolate.heap();
  heap.SetAllocationCountLimit(0);
  RootBuffer roots(heap, kFourChunks);
  EXPECT_FALSE(roots.IsAllocated());
  EXPECT_TRUE(isolate.ReloadBlockers().empty());
}

TEST(RootBufferTest, RejectsElementCountWhoseByteSizeOverflows) {
  Heap heap(std::numeric_limits<std::size_t>::max());
  const auto count = (std::numeric_limits<std::size_t>::max() / sizeof(Value)) + 1;
  RootBuffer roots(heap, count);
  EXPECT_FALSE(roots.IsAllocated());
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST_P(RootBufferStrategyTest, SingleSlotUsesInlineStorageAndResumesAfterAPartialBufferIsRemoved) {
  const auto strategy = GetParam();
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven, strategy);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(0, {});
  auto* child = heap.AllocateInstance(*layout);
  ASSERT_NE(child, nullptr);
  const auto baseline = heap.allocated_bytes();
  heap.SetAllocationCountLimit(0);
  {
    RootBuffer single(heap, 1);
    ASSERT_TRUE(single.IsAllocated());
    EXPECT_EQ(heap.allocated_bytes(), baseline);
    EXPECT_TRUE(single.values().front().IsNull());
    single.Set(0, Value::Object(child));
    heap.SetAllocationCountLimit(std::numeric_limits<std::uint64_t>::max());
    auto partial = std::make_unique<RootBuffer>(heap, kTwoChunks);
    ASSERT_TRUE(partial->IsAllocated());
    heap.StartCollection();
    heap.Step(1);
    ASSERT_EQ(heap.phase(), GcPhase::Roots);
    EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*child));
    partial.reset();
    heap.Step(1);
    EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*child));
    heap.FinishCollection();
    EXPECT_EQ(single.values().front().AsObject(), child);
    EXPECT_EQ(heap.object_count(), 1U);
    auto* replacement = heap.AllocateInstance(*layout);
    ASSERT_NE(replacement, nullptr);
    single.Set(0, Value::Object(replacement));
    heap.StartCollection(GcCollection::kScheduled);
    heap.FinishCollection();
    EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*replacement));
    EXPECT_EQ(single.values().front().AsObject(), replacement);
  }
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

TEST(RootBufferTest, NewBufferDuringRootScanIsProtectedByWrites) {
  Heap heap(std::numeric_limits<std::size_t>::max());
  RootBuffer pending(heap, kFourChunks);
  heap.StartCollection();
  heap.Step(1);
  RootBuffer added(heap, kTwoChunks);
  ASSERT_TRUE(added.IsAllocated());
  auto* text = heap.AllocateString("added while scanning");
  ASSERT_NE(text, nullptr);
  added.Set(kTwoChunks - 1, Value::String(text));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 1U);
  EXPECT_EQ(added.values().back().AsString()->value(), "added while scanning");
}

TEST(RootBufferTest, WholeCycleCompletionDrainsAllRootSlices) {
  Heap heap(std::numeric_limits<std::size_t>::max());
  RootBuffer roots(heap, kManyRoots);
  ASSERT_TRUE(roots.IsAllocated());
  roots.Set(kManyRoots - 1, Value::String(heap.AllocateString("last slot")));
  heap.Collect();
  EXPECT_FALSE(heap.IsCollecting());
  EXPECT_EQ(heap.object_count(), 1U);
  roots.Set(kManyRoots - 1, Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST(RootBufferTest, AllLiveLeafObjectsSkipPerObjectSweep) {
  Heap heap(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  RootBuffer roots(heap, kFourChunks);
  ASSERT_TRUE(roots.IsAllocated());
  for (std::size_t index = 0; index < kFourChunks; ++index) {
    auto* text = heap.AllocateString("distinct rooted object");
    ASSERT_NE(text, nullptr);
    roots.Set(index, Value::String(text));
  }

  heap.StartCollection();
  while (heap.phase() == GcPhase::Roots) {
    heap.Step(kStepBudget);
  }
  ASSERT_EQ(heap.phase(), GcPhase::Mark);
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Idle);
  EXPECT_EQ(heap.object_count(), kFourChunks);

  roots.Set(kFourChunks - 1, Value::Null());
  heap.StartCollection();
  while (heap.phase() == GcPhase::Roots) {
    heap.Step(kStepBudget);
  }
  heap.Step(1);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  heap.Step(1);
  ASSERT_EQ(heap.object_count(), kFourChunks - 1);
  heap.Step(1);
  EXPECT_EQ(heap.phase(), GcPhase::Idle);
}

TEST(RootBufferTest, LargeCallerBudgetStillLeavesRootsAfterSixteenSlices) {
  constexpr std::size_t kRootSlotsPerSlice = 256;
  constexpr auto kSlicesPerStep = test::kWorkUnitsPerStep;
  constexpr auto kFirstUnscanned = kRootSlotsPerSlice * kSlicesPerStep;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(0, {});
  auto* first = heap.AllocateInstance(*layout);
  auto* last = heap.AllocateInstance(*layout);
  ASSERT_NE(first, nullptr);
  ASSERT_NE(last, nullptr);
  RootBuffer roots(heap, kFirstUnscanned + kRootSlotsPerSlice);
  ASSERT_TRUE(roots.IsAllocated());
  roots.Set(kFirstUnscanned - 1, Value::Object(first));
  roots.Set(kFirstUnscanned, Value::Object(last));
  heap.StartCollection();
  heap.Step(std::numeric_limits<std::size_t>::max());
  EXPECT_EQ(heap.phase(), GcPhase::Roots);
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*first));
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*last));
  roots.Set(0, Value::Object(last));
  roots.Set(kFirstUnscanned, Value::Null());
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 2U);
}

TEST(RootBufferTest, UnchangedOldBufferKeepsYoungEdgesDuringMinor) {
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
                  GcStrategy::kGenerational);
  auto& heap = isolate.heap();
  RootBuffer roots(heap, kManyRoots);
  ASSERT_TRUE(roots.IsAllocated());
  const auto* layout = isolate.CreateClassLayout(1, std::array<std::uint32_t, 1>{0});
  auto* owner = heap.AllocateInstance(*layout);
  ASSERT_NE(owner, nullptr);
  roots.Set(kManyRoots - 1, Value::Object(owner));
  heap.Collect();

  auto* child = heap.AllocateString("young edge from unchanged root");
  ASSERT_NE(child, nullptr);
  ASSERT_TRUE(heap.SetField(*owner, 0, Value::String(child)));
  heap.StartCollection(GcCollection::kScheduled);
  EXPECT_EQ(heap.phase(), GcPhase::Roots);
  heap.Step(1);
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  heap.FinishCollection();

  EXPECT_EQ(heap.object_count(), 2U);
  const auto field = Heap::GetField(*owner, 0);
  ASSERT_TRUE(field);
  EXPECT_EQ(field->AsString()->value(), "young edge from unchanged root");
}

TEST(RootBufferTest, ChangedBufferRetainsYoungRootAndFullRescansCleanBuffer) {
  Heap heap(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven,
            GcStrategy::kGenerational);
  RootBuffer roots(heap, kManyRoots);
  ASSERT_TRUE(roots.IsAllocated());
  heap.Collect();

  auto* text = heap.AllocateString("new root after full collection");
  ASSERT_NE(text, nullptr);
  roots.Set(kManyRoots - 1, Value::String(text));
  heap.StartCollection(GcCollection::kScheduled);
  EXPECT_EQ(heap.phase(), GcPhase::Roots);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 1U);

  heap.StartCollection(GcCollection::kScheduled);
  EXPECT_EQ(heap.phase(), GcPhase::Roots);
  heap.Step(1);
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
  EXPECT_EQ(roots.values().back().AsString()->value(), "new root after full collection");

  roots.Set(kManyRoots - 1, Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST(RootBufferTest, ManyBuffersStartWithoutScanningAndSurviveRegistryMutation) {
  constexpr std::size_t kBuffers = 512;
  constexpr std::size_t kScannedBuffers = 16;
  Isolate isolate(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(0, {});
  std::vector<std::unique_ptr<RootBuffer>> buffers;
  std::vector<HeapObject*> children;
  for (std::size_t index = 0; index < kBuffers; ++index) {
    auto* child = heap.AllocateInstance(*layout);
    ASSERT_NE(child, nullptr);
    auto root = std::make_unique<RootBuffer>(heap, 1);
    ASSERT_TRUE(root->IsAllocated());
    root->Set(0, Value::Object(child));
    children.push_back(child);
    buffers.push_back(std::move(root));
  }
  heap.StartCollection();
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*children.back()));
  heap.Step(1);
  EXPECT_TRUE(heap.IsMarkedForCurrentCollection(*children.back()));
  EXPECT_FALSE(heap.IsMarkedForCurrentCollection(*children.front()));

  // 已扫描 16 个根；销毁游标当前借用的下一个根后继续。
  buffers[kBuffers - kScannedBuffers - 1].reset();
  auto added = std::make_unique<RootBuffer>(heap, 1);
  ASSERT_TRUE(added->IsAllocated());
  auto* added_child = heap.AllocateInstance(*layout);
  ASSERT_NE(added_child, nullptr);
  added->Set(0, Value::Object(added_child));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), kBuffers);
  EXPECT_EQ(Heap::ClassOf(*children.front()), layout);
  EXPECT_EQ(Heap::ClassOf(*added_child), layout);
}

INSTANTIATE_TEST_SUITE_P(GcStrategies,
                         RootBufferStrategyTest,
                         testing::Values(GcStrategy::kIncremental, GcStrategy::kGenerational));

}  // namespace
}  // namespace vela::runtime
