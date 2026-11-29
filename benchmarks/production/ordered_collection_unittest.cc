#include "benchmarks/production/ordered_collection.h"

#include <cstdint>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "benchmarks/production/allocation.h"
#include "benchmarks/production/async_failures.h"
#include "benchmarks/production/async_runtime.h"
#include "benchmarks/production/contract.h"

namespace vela::benchmarks::production {

TEST(ProductionOrderedCollectionTest, DuplicateUpdateAndReinsertPreserveSpecifiedOrder) {
  AllocationLedger ledger;
  const AllocationScope scope(ledger);
  {
    OrderedCollection<std::int64_t, std::int64_t, true> values;
    EXPECT_EQ(values.Insert(1, 10), Insertion::Inserted);
    EXPECT_EQ(values.Insert(2, 20), Insertion::Inserted);
    EXPECT_EQ(values.Insert(3, 30), Insertion::Inserted);
    EXPECT_EQ(values.Insert(2, 40), Insertion::Updated);
    const auto original = values.Keys();
    EXPECT_EQ(std::vector<std::int64_t>(original.begin(), original.end()),
              (std::vector<std::int64_t>{1, 2, 3}));
    EXPECT_EQ(values.Erase(2), Erasure::Removed);
    EXPECT_EQ(values.Erase(2), Erasure::Missing);
    EXPECT_EQ(values.Insert(2, 50), Insertion::Inserted);
    auto reordered = values.Keys();
    EXPECT_EQ(std::vector<std::int64_t>(reordered.begin(), reordered.end()),
              (std::vector<std::int64_t>{1, 3, 2}));
    constexpr std::int64_t kSnapshotOnlyKey = 99;
    reordered[0] = kSnapshotOnlyKey;
    EXPECT_TRUE(values.Has(1));
    EXPECT_FALSE(values.Has(kSnapshotOnlyKey));
    const auto* value = values.Find(2);
    ASSERT_NE(value, nullptr);
    EXPECT_EQ(*value, 50);
    EXPECT_EQ(original[1], 2);
  }
  EXPECT_TRUE(ledger.IsValid());
  EXPECT_EQ(ledger.statistics().live_bytes, 0);
}

TEST(ProductionOrderedCollectionTest, SetUsesEmptyValueAndReusesDeletedNodes) {
  AllocationLedger ledger;
  const AllocationScope scope(ledger);
  {
    OrderedCollection<std::int64_t, std::monostate, true> values;
    values.Insert(1, {});
    values.Insert(2, {});
    values.Insert(3, {});
    const auto baseline = ledger.statistics().live_bytes;
    constexpr std::int64_t kCycles = 1024;
    for (std::int64_t index = 0; index < kCycles; ++index) {
      EXPECT_EQ(values.Erase(2), Erasure::Removed);
      EXPECT_EQ(values.Insert(2, {}), Insertion::Inserted);
    }
    EXPECT_EQ(values.size(), 3);
    EXPECT_EQ(ledger.statistics().live_bytes, baseline);
    values.Clear();
    EXPECT_EQ(values.size(), 0);
    EXPECT_FALSE(values.Has(1));
  }
  EXPECT_TRUE(ledger.IsValid());
  EXPECT_EQ(ledger.statistics().live_bytes, 0);
}

TEST(ProductionSchedulerTest, FailurePayloadAndCancelledFramesAreReleased) {
  AllocationLedger ledger;
  const AllocationScope scope(ledger);
  {
    Scheduler<true> scheduler;
    const auto failed = FailureFlow(&scheduler, Kind::AsyncFailure);
    scheduler.Drain();
    ASSERT_TRUE(failed.IsDone());
    EXPECT_EQ(failed.value(), kSuccess);
    constexpr std::int64_t kTimers = 100;
    const auto cancelled = CancelTimers(&scheduler, kTimers);
    scheduler.Drain();
    ASSERT_TRUE(cancelled.IsDone());
    EXPECT_EQ(cancelled.value(), kSuccess);
  }
  EXPECT_TRUE(ledger.IsValid());
  EXPECT_EQ(ledger.statistics().live_bytes, 0);
}
}
