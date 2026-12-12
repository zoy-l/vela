#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>

#include <gtest/gtest.h>

#include "base/execution_status.h"
#include "runtime/heap/block_page_memory.h"
#include "runtime/heap/heap.h"
#include "runtime/heap/host_memory.h"
#include "runtime/isolate/isolate.h"
#include "runtime/strings/string.h"
#include "runtime/testing/gc_test_support.h"
#include "runtime/testing/heap_memory_test_support.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr auto kFirstByte = std::byte{0x17};

TEST(HeapAllocationTest, LargeBlockRetirementFinishesWithoutMovingLiveStorage) {
  constexpr std::size_t kLargeBytes = 4ULL * 1024 * 1024;
  Heap heap(std::numeric_limits<std::size_t>::max(), GcScheduling::kHostDriven);
  ASSERT_NE(heap.AllocateByteArray(kLargeBytes), nullptr);
  auto* live = heap.AllocateByteArray(kLargeBytes);
  ASSERT_NE(live, nullptr);
  auto bytes = Heap::ByteArrayBytes(*live);
  bytes.front() = test::kFirstSentinelValue;
  bytes.back() = test::kLastSentinelValue;
  const auto rooted = Value::Object(live);
  const RootRange root(heap, &rooted, 1);
  heap.StartCollection();
  heap.Step(1);
  while (heap.object_count() != 1) {
    heap.Step(1);
  }
#ifdef _WIN32
  const auto committed_before_step = heap.committed_bytes();
  heap.Step(std::numeric_limits<std::size_t>::max());
  // 即使请求无限预算，一次调用也只归还一片，保留活块与退休链首页。
  const auto released_bytes = committed_before_step - heap.committed_bytes();
  EXPECT_GT(released_bytes, 0U);
  EXPECT_LE(released_bytes, internal::kHeapLargeBlockReservationBytes);
  EXPECT_TRUE(heap.IsCollecting());
#endif
  heap.FinishCollection();
  EXPECT_EQ(rooted.AsObject(), live);
  EXPECT_EQ(bytes.front(), test::kFirstSentinelValue);
  EXPECT_EQ(bytes.back(), test::kLastSentinelValue);
  EXPECT_GE(heap.committed_bytes(), kLargeBytes);
  EXPECT_LT(heap.committed_bytes(), 2 * kLargeBytes);
}

TEST(HeapAllocationTest, BlockPagesHaveIndependentAlignedWritableStorage) {
  constexpr auto kPageBytes = internal::kHeapBlockPageBytes;
  auto* first = internal::ReserveHeapBlockPage();
  auto* second = internal::ReserveHeapBlockPage();
  ASSERT_NE(first, nullptr);
  ASSERT_NE(second, nullptr);
  ASSERT_EQ(internal::CommitHeapBlockPage(first, kPageBytes), internal::HeapPageCommit::Committed);
  ASSERT_EQ(internal::CommitHeapBlockPage(second, kPageBytes), internal::HeapPageCommit::Committed);
  EXPECT_NE(first, second);
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(first) % kPageBytes, 0U);
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(second) % kPageBytes, 0U);
  const std::span first_bytes(static_cast<std::byte*>(first), kPageBytes);
  const std::span second_bytes(static_cast<std::byte*>(second), kPageBytes);
  constexpr auto kFirstValue = std::byte{0x42};
  constexpr auto kSecondValue = kFirstByte;
  first_bytes.front() = kFirstValue;
  first_bytes.back() = kFirstValue;
  second_bytes.front() = kSecondValue;
  second_bytes.back() = kSecondValue;
  EXPECT_EQ(first_bytes.front(), kFirstValue);
  EXPECT_EQ(first_bytes.back(), kFirstValue);
  internal::ReleaseHeapBlockPage(first);
  EXPECT_EQ(second_bytes.front(), kSecondValue);
  EXPECT_EQ(second_bytes.back(), kSecondValue);
  internal::ReleaseHeapBlockPage(second);
}

#ifdef _WIN32
TEST(HeapAllocationTest, ReservationCommitsNewPrefixesWithoutChangingPreviousStorage) {
  constexpr auto kReservation = internal::kHeapBlockPageBytes;
  constexpr auto kInitial = internal::kHeapBlockCommitGranularity;
  auto* memory = internal::ReserveHeapBlockPage();
  ASSERT_NE(memory, nullptr);
  ASSERT_EQ(internal::CommitHeapBlockPage(memory, kInitial), internal::HeapPageCommit::Committed);
  const std::span bytes(static_cast<std::byte*>(memory), kReservation);
  constexpr auto kFirst = std::byte{0x42};
  constexpr auto kLast = kFirstByte;
  bytes.front() = kFirst;
  bytes[kInitial - 1U] = kFirst;
  ASSERT_EQ(internal::CommitHeapBlockPage(bytes.subspan(kInitial).data(), kReservation - kInitial),
            internal::HeapPageCommit::Committed);
  bytes.back() = kLast;
  EXPECT_EQ(bytes.front(), kFirst);
  EXPECT_EQ(bytes[kInitial - 1U], kFirst);
  EXPECT_EQ(bytes.back(), kLast);
  internal::ReleaseHeapBlockPage(memory);
}
#endif

TEST(HeapAllocationTest, SparseInstancesCommitOnlyTheStorageNeededByTheirFirstSlots) {
  Isolate isolate;
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(1U, {});
  auto* object = heap.AllocateInstance(*layout);
  ASSERT_NE(object, nullptr);
  EXPECT_EQ(heap.committed_bytes(), internal::kHeapBlockCommitGranularity);
  ASSERT_TRUE(heap.SetField(*object, 0, Value::Integer(42)));
  EXPECT_EQ(Heap::LoadField(*object, 0).AsInteger(), 42);
}

TEST(HeapAllocationTest, LargeInstancesKeepTheirFieldsAfterNeighborPagesRetire) {
  Isolate isolate(1U, GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  constexpr std::uint32_t kFieldCount = 400;
  const auto* layout = isolate.CreateClassLayout(kFieldCount, {});
  constexpr std::size_t kNeighborInstances = 8;
  std::array<Value, kNeighborInstances> values;
  const RootRange roots(heap, values.data(), values.size());
  for (std::size_t index = 0; index < values.size(); ++index) {
    auto* object = heap.AllocateInstance(*layout);
    ASSERT_NE(object, nullptr);
    values[index] = Value::Object(object);
    const auto payload = Value::Integer(static_cast<std::int64_t>(index));
    ASSERT_TRUE(heap.SetField(*object, 0U, payload));
    ASSERT_TRUE(heap.SetField(*object, kFieldCount - 1U, payload));
  }
  // 相邻的大实例覆盖不同块页；退休其中一半不能破坏保留实例的页头或尾部字段。
  for (std::size_t index = 0; index < values.size(); index += 2U) {
    values[index] = Value::Null();
  }
  heap.Collect();
  for (std::size_t index = 1; index < values.size(); index += 2U) {
    const auto& object = *values[index].AsObject();
    const auto expected = static_cast<std::int64_t>(index);
    EXPECT_EQ(Heap::LoadField(object, 0U).AsInteger(), expected);
    EXPECT_EQ(Heap::LoadField(object, kFieldCount - 1U).AsInteger(), expected);
  }
  values.fill(Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.committed_bytes(), 0U);
}

TEST(HeapAllocationTest, HostDrivenCollectionDoesNotAdvanceDuringAllocation) {
  constexpr std::size_t kDiscardedObjects = 64U;
  Isolate isolate(1U, GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(0U, {});
  for (std::size_t index = 0U; index < kDiscardedObjects; ++index) {
    ASSERT_NE(heap.AllocateInstance(*layout), nullptr);
  }
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  EXPECT_EQ(heap.object_count(), kDiscardedObjects);
  // 本周期发布的新对象在下一周期才成为垃圾；两个周期都由宿主明确推进。
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

constexpr std::size_t kHeadroomMinimum = 1024;
struct HeadroomCase final {
  std::size_t live_bytes;
  std::size_t headroom_bytes;
};

class AllocationHeadroomTest : public testing::TestWithParam<HeadroomCase> {};

TEST_P(AllocationHeadroomTest, CollectionStartsOnlyAfterAvailableHeadroomIsExceeded) {
  const auto [live_bytes, headroom_bytes] = GetParam();
  Heap heap(kHeadroomMinimum, GcScheduling::kHostDriven);
  const HostMemory live(heap, live_bytes);
  ASSERT_TRUE(live.IsReserved());
  heap.FinishCollection();
  const HostMemory burst(heap, headroom_bytes);
  ASSERT_TRUE(burst.IsReserved());
  EXPECT_EQ(heap.phase(), GcPhase::Idle);
  const HostMemory excess(heap, 1U);
  ASSERT_TRUE(excess.IsReserved());
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
}

INSTANTIATE_TEST_SUITE_P(
    WorkingSetSizes,
    AllocationHeadroomTest,
    testing::Values(HeadroomCase{.live_bytes = 2048, .headroom_bytes = kHeadroomMinimum},
                    HeadroomCase{.live_bytes = 65536, .headroom_bytes = 13107}));

TEST(HeapAllocationTest, HostDrivenStepPreservesObjectsPublishedDuringSweep) {
  constexpr std::size_t kRetainedObjects = 64U;
  constexpr std::int64_t kPayload = 42;
  constexpr std::array<std::uint32_t, 1> kReferenceFields{0U};
  Isolate isolate(1U, GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(1U, kReferenceFields);
  std::array<Value, kRetainedObjects> values;
  const RootRange roots(heap, values.data(), values.size());
  for (auto& value : values) {
    auto* object = heap.AllocateInstance(*layout);
    ASSERT_NE(object, nullptr);
    value = Value::Object(object);
  }
  // 分配达到阈值只开始 Mark；只有宿主提供的工作预算才能推进这个周期。
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  EXPECT_EQ(heap.object_count(), kRetainedObjects);
  heap.Step(1U);
  EXPECT_EQ(heap.phase(), GcPhase::Mark);
  heap.FinishCollection();
  EXPECT_EQ(heap.phase(), GcPhase::Idle);
  values.fill(Value::Null());
  heap.StartCollection();
  test::FinishMarking(heap);
  ASSERT_EQ(heap.phase(), GcPhase::Sweep);
  auto* published = heap.AllocateInstance(*layout);
  ASSERT_NE(published, nullptr);
  values.front() = Value::Object(published);
  ASSERT_TRUE(heap.SetField(*published, 0U, Value::Integer(kPayload)));
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 1U);
  const auto field = Heap::GetField(*published, 0U);
  ASSERT_TRUE(field);
  EXPECT_EQ(field->AsInteger(), kPayload);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
  values.fill(Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
}

TEST(HeapAllocationTest, ReclaimsEmptyPagesIncrementallyAfterWorkingSetShrinks) {
  constexpr std::size_t kObjects = 4096U;
  constexpr std::size_t kMinimumCache = 1024U;
  Isolate isolate(kMinimumCache, GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateClassLayout(1U, {});
  constexpr std::uint32_t kLargerFieldCount = 32U;
  const auto* larger = isolate.CreateClassLayout(kLargerFieldCount, {});
  std::array<Value, kObjects> values;
  const RootRange roots(heap, values.data(), values.size());
  values.front() = Value::Object(heap.AllocateInstance(*layout));
  for (std::size_t index = 1U; index < values.size(); ++index) {
    values[index] = Value::Object(heap.AllocateInstance(index % 2U == 0U ? *layout : *larger));
  }
  heap.FinishCollection();
  const auto high_water = heap.committed_bytes();
  const auto first = values.front();
  const auto last = values.back();
  constexpr std::int64_t kFirstPayload = 17;
  constexpr std::int64_t kLastPayload = 29;
  ASSERT_TRUE(heap.SetField(*first.AsObject(), 0U, Value::Integer(kFirstPayload)));
  ASSERT_TRUE(heap.SetField(*last.AsObject(), 0U, Value::Integer(kLastPayload)));
  values.fill(Value::Null());
  values.front() = first;
  values.back() = last;
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 2U);
  EXPECT_LT(heap.committed_bytes(), high_water);
  EXPECT_EQ(Heap::LoadField(*first.AsObject(), 0U).AsInteger(), kFirstPayload);
  EXPECT_EQ(Heap::LoadField(*last.AsObject(), 0U).AsInteger(), kLastPayload);
  values.fill(Value::Null());
  heap.StartCollection();
  while (heap.object_count() != 0U) {
    heap.Step(1U);
  }
  const auto before_release = heap.committed_bytes();
  heap.Step(1U);
  EXPECT_LT(heap.committed_bytes(), before_release);
  EXPECT_TRUE(heap.IsCollecting());
  // 空页释放期间的新对象仍遵循 Sweep 的发布和根屏障契约。
  auto* retained = heap.AllocateInstance(*layout);
  ASSERT_NE(retained, nullptr);
  values.front() = Value::Object(retained);
  heap.FinishCollection();
  EXPECT_LT(heap.committed_bytes(), high_water);
  EXPECT_LE(heap.committed_bytes(), internal::kHeapBlockPageBytes + kMinimumCache);
  EXPECT_EQ(heap.object_count(), 1U);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
}

TEST(HeapAllocationTest, LivePageSlackDoesNotConsumeTheEmptyPageBudget) {
  constexpr auto kPageBytes = internal::kHeapBlockPageBytes;
  constexpr auto kCacheBytes = internal::kHeapBlockCommitGranularity;
  constexpr std::size_t kSlotBytes = 4096;
  constexpr auto kPayloadBytes = kSlotBytes - sizeof(HeapObject);
  constexpr auto kSlotsInPage = (kPageBytes / kSlotBytes) - 1;
  Heap heap(kCacheBytes, GcScheduling::kHostDriven);
  auto* survivor = heap.AllocateByteArray(kPayloadBytes);
  ASSERT_NE(survivor, nullptr);
  const auto live = Value::Object(survivor);
  const RootRange root(heap, &live, 1);
  Heap::ByteArrayBytes(*survivor).front() = test::kFirstSentinelValue;
  for (std::size_t slot = 1; slot < kSlotsInPage; ++slot) {
    ASSERT_NE(heap.AllocateByteArray(kPayloadBytes), nullptr);
  }
  auto* temporary = heap.AllocateByteArray(1);
  ASSERT_NE(temporary, nullptr);
  const auto address = std::bit_cast<std::uintptr_t>(temporary);
  ASSERT_EQ(heap.committed_bytes(), kPageBytes + kCacheBytes);

  heap.Collect();
  EXPECT_EQ(heap.object_count(), 1U);
  EXPECT_EQ(heap.allocated_bytes(), kSlotBytes);
  EXPECT_EQ(heap.committed_bytes(), kPageBytes + kCacheBytes);
  EXPECT_EQ(Heap::ByteArrayBytes(*survivor).front(), test::kFirstSentinelValue);
  auto* reused = heap.AllocateByteArray(1);
  ASSERT_NE(reused, nullptr);
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(reused), address);
  EXPECT_EQ(Heap::ByteArrayBytes(*reused).front(), 0U);
  EXPECT_EQ(heap.committed_bytes(), kPageBytes + kCacheBytes);
}

TEST(HeapAllocationTest, ScheduledCollectionRetainsRecentlyOpenedPageClassesWithinBudget) {
  constexpr auto kBudget = internal::kHeapBlockCommitGranularity;
  constexpr std::size_t kMediumPayload = 128;
  constexpr std::size_t kLargerPayload = 256;
  Heap heap(kBudget, GcScheduling::kHostDriven);

  for (std::size_t cycle = 0; cycle < 2; ++cycle) {
    ASSERT_NE(heap.AllocateByteArray(1), nullptr);
    ASSERT_NE(heap.AllocateByteArray(kMediumPayload), nullptr);
    heap.StartCollection(GcCollection::kScheduled);
    heap.FinishCollection();
    EXPECT_EQ(heap.object_count(), 0U);
    EXPECT_EQ(heap.committed_bytes(), 2U * kBudget);
  }

  ASSERT_NE(heap.AllocateByteArray(1), nullptr);
  ASSERT_NE(heap.AllocateByteArray(kMediumPayload), nullptr);
  ASSERT_NE(heap.AllocateByteArray(kLargerPayload), nullptr);
  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.committed_bytes(), 2U * kBudget);

  heap.StartCollection(GcCollection::kScheduled);
  heap.FinishCollection();
  EXPECT_EQ(heap.committed_bytes(), kBudget);

  ASSERT_NE(heap.AllocateByteArray(1), nullptr);
  ASSERT_NE(heap.AllocateByteArray(kMediumPayload), nullptr);
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.committed_bytes(), kBudget);
}

TEST(HeapAllocationTest, ExternalResourcePressureDoesNotRetainUnusedObjectPages) {
  constexpr std::size_t kMinimumCache = 1024U;
  constexpr std::size_t kExternalBytes = std::size_t{4} * 1024U * 1024U;
  constexpr std::size_t kObjects = 4096U;
  Isolate isolate(kMinimumCache, GcScheduling::kHostDriven);
  auto& heap = isolate.heap();
  const HostMemory external(heap, kExternalBytes);
  ASSERT_TRUE(external.IsReserved());
  const auto* layout = isolate.CreateClassLayout(1U, {});
  std::array<Value, kObjects> values;
  const RootRange roots(heap, values.data(), values.size());
  for (auto& value : values) {
    auto* object = heap.AllocateInstance(*layout);
    ASSERT_NE(object, nullptr);
    value = Value::Object(object);
  }
  heap.FinishCollection();
  EXPECT_GT(heap.committed_bytes(), kExternalBytes);
  values.fill(Value::Null());
  heap.Collect();
  EXPECT_EQ(heap.object_count(), 0U);
  EXPECT_EQ(heap.allocated_bytes(), kExternalBytes);
  EXPECT_EQ(heap.committed_bytes(), kExternalBytes);
}

TEST(HeapAllocationTest, ReusesLargeObjectStorageForAnExternalArray) {
  constexpr std::size_t kBlockBytes = 8192U;
  const ArrayLayout layout{.element = {.kind = ValueKind::Integer}};
  Heap heap;
  const std::string text(kBlockBytes - sizeof(StringObject), 'x');
  const auto* string = heap.AllocateString(text);
  ASSERT_NE(string, nullptr);
  const auto address = std::bit_cast<std::uintptr_t>(string);
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.committed_bytes(), kBlockBytes);

  heap.SetAllocationLimit(kBlockBytes - 1U);
  EXPECT_EQ(heap.AllocateString(text), nullptr);
  EXPECT_EQ(heap.committed_bytes(), kBlockBytes);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  heap.ResetAllocationStatistics();
  auto* array = heap.AllocateArray(layout, kBlockBytes / sizeof(std::int64_t));
  ASSERT_NE(array, nullptr);
  const auto elements = Heap::IntegerElements(*array);
  ASSERT_TRUE(elements);
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(elements->data()), address);
  EXPECT_EQ(elements->front(), 0);
  EXPECT_EQ(elements->back(), 0);
  EXPECT_EQ(heap.allocation_statistics().count, 2U);
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.committed_bytes(), kBlockBytes + internal::kHeapBlockCommitGranularity);
  heap.Collect();
  EXPECT_EQ(heap.committed_bytes(), internal::kHeapBlockCommitGranularity);
}

TEST(HeapAllocationTest, LargeBlockCacheIsBoundedAndRetiresThroughIncrementalSweep) {
  constexpr std::size_t kMinimumThreshold = 10240U;
  constexpr std::size_t kPayloadBytes = 8192U;
  Heap heap(kMinimumThreshold, GcScheduling::kHostDriven);
  std::array<void*, 4> storage{};
  for (auto& block : storage) {
    block = heap.AllocateNative(kPayloadBytes);
    ASSERT_NE(block, nullptr);
  }
  const auto block_bytes = heap.allocated_bytes() / storage.size();
  const auto committed = internal::HeapLargeBlockCommittedBytes(block_bytes);
  heap.FinishCollection();
  for (auto* block : storage) {
    heap.FreeNative(block);
  }
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.committed_bytes(), 2U * committed);

  heap.StartCollection();
  test::FinishMarking(heap);
  heap.Step(1U);
  EXPECT_EQ(heap.committed_bytes(), committed);
  EXPECT_TRUE(heap.IsCollecting());
  heap.FinishCollection();
  EXPECT_EQ(heap.committed_bytes(), 0U);
}

TEST(HeapAllocationTest, ReusesMediumBlocksWithinTheDefaultBudget) {
  constexpr std::size_t kPayloadBytes = std::size_t{160} * 1024U;
  constexpr std::size_t kCachedBlocks = 3;
  Heap heap(kDefaultGcThreshold, GcScheduling::kHostDriven);
  std::array<void*, kCachedBlocks + 1> blocks{};
  for (auto& block : blocks) {
    block = heap.AllocateNative(kPayloadBytes);
    ASSERT_NE(block, nullptr);
  }
  const auto requested = heap.allocated_bytes() / blocks.size();
  const auto committed = internal::HeapLargeBlockCommittedBytes(requested);
  const auto cached_address = std::bit_cast<std::uintptr_t>(blocks[kCachedBlocks - 1]);
  heap.FinishCollection();
  for (auto* block : blocks) {
    heap.FreeNative(block);
  }
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.committed_bytes(), kCachedBlocks * committed);

  heap.SetAllocationLimit(requested - 1U);
  EXPECT_EQ(heap.AllocateNative(kPayloadBytes), nullptr);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.committed_bytes(), kCachedBlocks * committed);

  heap.SetAllocationLimit(requested);
  auto* reused = heap.AllocateNative(kPayloadBytes);
  ASSERT_NE(reused, nullptr);
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(reused), cached_address);
  EXPECT_EQ(heap.allocated_bytes(), requested);
  EXPECT_EQ(heap.committed_bytes(), kCachedBlocks * committed);
  heap.FreeNative(reused);
  heap.Collect();
  EXPECT_EQ(heap.committed_bytes(), kCachedBlocks * committed);

  heap.StartCollection();
  test::FinishMarking(heap);
  heap.Step(1U);
  EXPECT_EQ(heap.committed_bytes(), (kCachedBlocks - 1) * committed);
  EXPECT_TRUE(heap.IsCollecting());
  heap.FinishCollection();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.committed_bytes(), 0U);
}

TEST(HeapAllocationTest, KeepsTheMatchingPrivateArrayBufferDuringGrowthCollection) {
  constexpr std::size_t kElements = 16384;
  constexpr auto kBytes = kElements * sizeof(std::int64_t);
  Heap heap;
  const ArrayLayout layout{.element = {.kind = ValueKind::Integer}};
  auto* live = heap.AllocateArray(layout, kElements);
  ASSERT_NE(live, nullptr);
  const auto live_value = Value::Object(live);
  const RootRange live_root(heap, &live_value, 1);
  auto* temporary = heap.AllocateReservedArray(layout, kElements);
  ASSERT_NE(temporary, nullptr);
  {
    const auto value = Value::Object(temporary);
    const RootRange root(heap, &value, 1);
    heap.FinishCollection();
  }
  auto previous = Heap::IntegerElements(*temporary);
  ASSERT_TRUE(previous);
  const auto address = std::bit_cast<std::uintptr_t>(previous->data());
  heap.ReleasePrivateArrayResult(*temporary);
  heap.Collect();

  auto* destination = heap.AllocateArray(layout, 0);
  ASSERT_NE(destination, nullptr);
  const auto destination_value = Value::Object(destination);
  const RootRange destination_root(heap, &destination_value, 1);
  heap.StartCollection();
  test::FinishMarking(heap);
  const auto committed = heap.committed_bytes();
  const auto allocated = heap.allocated_bytes();
  heap.SetAllocationLimit(allocated + kBytes - 1);
  const auto failed = heap.ReserveArray(*destination, kElements);
  ASSERT_FALSE(failed);
  EXPECT_EQ(failed.error(), ArrayAccessError::OutOfMemory);
  EXPECT_EQ(heap.committed_bytes(), committed);

  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  ASSERT_TRUE(heap.ReserveArray(*destination, kElements));
  const auto elements = Heap::IntegerElements(*destination);
  ASSERT_TRUE(elements);
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(elements->data()), address);
  EXPECT_EQ(heap.allocated_bytes(), allocated + kBytes);
}

TEST(HeapAllocationTest, BudgetRejectsManagedAndExternalAllocationsWithoutChangingAccounting) {
  Isolate isolate;
  auto& heap = isolate.heap();
  auto* type = isolate.CreateClassLayout(1, {});
  const auto* array = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  heap.SetAllocationLimit(0);
  EXPECT_EQ(heap.AllocateInstance(*type), nullptr);
  EXPECT_EQ(heap.AllocateString("value"), nullptr);
  EXPECT_EQ(heap.AllocateNative(1), nullptr);
  EXPECT_EQ(heap.AllocateValueSlots(1), nullptr);
  EXPECT_EQ(heap.AllocateArray(*array, 1), nullptr);
  EXPECT_EQ(heap.AllocateArray(*array, 16), nullptr);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.object_count(), 0U);
  constexpr std::size_t kExternalElements = 16;
  heap.SetAllocationLimit(kExternalElements * array->element_size());
  EXPECT_EQ(heap.AllocateArray(*array, kExternalElements), nullptr);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.object_count(), 0U);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  ASSERT_NE(heap.AllocateInstance(*type), nullptr);
}

TEST(HeapAllocationTest, FailedGrowthPreservesArraySlotsStringAndCollectionState) {
  Isolate isolate;
  auto& heap = isolate.heap();
  std::array<Value, 4> values;
  const RootRange roots(heap, values.data(), values.size());
  const auto* array = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  const auto* map =
      isolate.CreateCollectionLayout({.keys = {.element = {.kind = ValueKind::Integer}}});
  values.at(0) = Value::Object(heap.AllocateArray(*array, 1));
  values.at(1) = Value::Object(heap.AllocateValueSlots(1));
  values.at(2) = Value::Object(heap.AllocateMutableString());
  values.at(3) = Value::Object(heap.AllocateCollection(*map));
  auto& elements = *values.at(0).AsObject();
  auto& slots = *values.at(1).AsObject();
  auto& text = *values.at(2).AsObject();
  auto& entries = *values.at(3).AsObject();
  constexpr std::int64_t kRetainedValue = 42;
  constexpr std::int64_t kInitialEntries = 8;
  for (std::int64_t key = 0; key < kInitialEntries; ++key) {
    ASSERT_TRUE(heap.InsertCollection(entries, Value::Integer(key)));
  }
  ASSERT_TRUE(heap.SetElement(elements, 0, Value::Integer(kRetainedValue)));
  heap.SetValueSlot(slots, 0, Value::Integer(kRetainedValue));
  const auto bytes = heap.allocated_bytes();
  heap.SetAllocationLimit(bytes);
  const auto reserved = heap.ReserveArray(elements, 32);
  ASSERT_FALSE(reserved);
  EXPECT_EQ(reserved.error(), ArrayAccessError::OutOfMemory);
  const auto appended = heap.AppendString(text, "value");
  ASSERT_FALSE(appended);
  EXPECT_EQ(appended.error(), ExecutionStatus::OutOfMemory);
  const auto inserted = heap.InsertCollection(entries, Value::Integer(kInitialEntries));
  ASSERT_FALSE(inserted);
  EXPECT_EQ(inserted.error(), ExecutionStatus::OutOfMemory);
  EXPECT_EQ(heap.allocated_bytes(), bytes);
  EXPECT_EQ(heap.GetElement(elements, 0)->AsInteger(), 42);
  const auto retained_slots = Heap::ValueSlots(slots);
  ASSERT_EQ(retained_slots.size(), 1U);
  EXPECT_EQ(retained_slots.front().AsInteger(), kRetainedValue);
  EXPECT_EQ(Heap::CollectionLength(entries), kInitialEntries);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  ASSERT_TRUE(heap.ReserveArray(elements, 32));
  ASSERT_TRUE(heap.AppendString(text, "value"));
  ASSERT_TRUE(heap.InsertCollection(entries, Value::Integer(kInitialEntries)));
  EXPECT_EQ(heap.GetElement(elements, 0)->AsInteger(), 42);
}

}  // namespace
}  // namespace vela::runtime
