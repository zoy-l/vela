"""Linked array copies retain nullable leaves, mutation checks and frame ownership."""

SOURCE = """
struct Item { text: string; value: int; }
let words: string?[] = [];
let numbers: int?[] = [];
let items: Item?[] = [];
let integers: int[] = [];
external func collectResult(): void;
func privateMap(collectAfter: bool): int {
  const result = numbers.map(value => value ?? 0);
  const count = result.length;
  if (collectAfter) { collectResult(); }
  return count == 129 ? 42 : 0;
}
func privateFilter(): int {
  const result = numbers.filter(value => value != null);
  return result.length == 65 ? 42 : 0;
}
func removed(): int {
  const result = numbers.slice(); result.reverse();
  return result.shift() == 42 && result.pop() == 42 && result.length == 127 ? 42 : 0;
}
func clearWords(): int {
  const result = words.slice(); const capacity = result.capacity;
  const alias = result; result.clear(); result.clear();
  return alias.length == 0 && result.capacity == capacity ? 42 : 0;
}
func clearNumbers(): int {
  const result = numbers.slice(); const capacity = result.capacity;
  result.clear(); return result.length == 0 && result.capacity == capacity ? 42 : 0;
}
func clearItems(): int {
  const result = items.slice(); const capacity = result.capacity;
  result.clear(); return result.length == 0 && result.capacity == capacity ? 42 : 0;
}
func invalidate(): int {
  const result = words.slice(); result.map(value => { result.clear(); return value; }); return 0;
}
func spliceCopy(): int {
  const result = words.slice();
  result.unshift('prefix', null);
  const removed = result.splice(2, 1, 'first', 'second');
  if (removed.length != 1 || removed[0] != 'retained') { return 0; }
  return result.length == 132 && result[2] == 'first' && result[3] == 'second' ? 42 : 0;
}
func reserveCopy(): int {
  const result = words.slice(); result.reserve(300);
  return result.capacity >= 300 && result.length == words.length && result[0] == 'retained' ? 42 : 0;
}
func observe(rounds: int): int {
  const result = words.slice(); let count = 0;
  for (let index = 0; index < rounds; index++) { count += result.length; }
  result.clear(); return count >= 0 ? 42 : 0;
}
func reservedCopy(length: int): int {
  const result: int[] = [];
  const size = integers.length;
  result.reserve(size);
  for (let index = 0; index < size; index++) { result.push(integers[index]); }
  if (result.length != length || result[0] != -9223372036854775807 ||
      result[length - 1] != 40) { return 0; }
  result[0] = 0;
  return integers[0] == -9223372036854775807 ? 42 : 0;
}
func sumPrefix(values: int[], count: int, initial: int): int {
  let sum = initial;
  for (let index = 0; index < count; index++) { sum += values[index]; }
  return sum;
}
func checkSum(mode: int): int {
  const values: int[] = [];
  for (let index = 0; index < 2052; index++) { values.push(40); }
  if (mode == 14) { return sumPrefix(values, values.length, 9); }
  if (mode == 15) { return sumPrefix(values, values.length + 1, 9); }
  values[1030] = 9223372036854775807;
  return sumPrefix(values, values.length, 9);
}
func privateBytes(): int {
  const bytes = ByteArray(1025);
  const view = ByteData.view(bytes, offset: 1);
  for (let index = 0; index < 128; index++) { view.setInt64(index * 8, index); }
  return view.getInt64(42 * 8);
}
func escapedView(): ByteData {
  const bytes = ByteArray(1025);
  const view = ByteData.view(bytes, offset: 1);
  view.setInt64(0, 42);
  return view;
}
export func calculate(mode: int): int {
  if (mode == 0) {
    words = []; numbers = []; items = [];
    for (let index = 0; index < 129; index++) {
      words.push(index % 2 == 0 ? 'retained' : null);
      numbers.push(index % 2 == 0 ? 42 : null);
      items.push(index % 2 == 0 ? Item(text: 'retained', value: 42) : null);
    }
    integers = [];
    for (let index = 0; index < 2052; index++) { integers.push(40); }
    integers[0] = -9223372036854775807;
    return 42;
  }
  if (mode == 1) { return clearWords(); }
  if (mode == 2) { return clearNumbers(); }
  if (mode == 3) { return clearItems(); }
  if (mode == 4) { return invalidate(); }
  if (mode == 5) { return observe(100000); }
  if (mode == 7) { return privateMap(false); }
  if (mode == 8) { return privateFilter(); }
  if (mode == 9) { return privateMap(true); }
  if (mode == 10) { return removed(); }
  if (mode == 11) { return spliceCopy(); }
  if (mode == 12) { return reserveCopy(); }
  if (mode == 13) { return reservedCopy(2052); }
  if (mode == 17) { return privateBytes(); }
  if (mode == 18) {
    const view = escapedView();
    collectResult();
    return view.getInt64(0);
  }
  if (mode >= 14) { return checkSum(mode); }
  const item = items[0];
  if (words.length != 129) { return 1; }
  if (words[0] != 'retained') { return 2; }
  if (words[1] != null) { return 3; }
  if (numbers[0] != 42) { return 4; }
  if (numbers[1] != null) { return 5; }
  if (item == null) { return 6; }
  if (item.text != 'retained') { return 7; }
  if (item.value != 42) { return 8; }
  if (items[1] != null) { return 9; }
  return 42;
}
"""

HOST_TESTS = r'''
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <utility>
#include <gtest/gtest.h>
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/native/native_control.h"
#include "runtime/native/native_context.h"
#include "runtime/native/native_debugger.h"
#include "runtime/native/native_execution.h"
#include "runtime/native/native_image.h"
#include "runtime/native/native_function.h"
#include "runtime/native/native_instance.h"
#include "runtime/value/value.h"

extern "C" const vela::runtime::NativeImage* ARRAY_CLEAR_IMAGE() noexcept;

namespace vela::runtime {
namespace {

class ArrayClearAotTest : public testing::Test {
 protected:
  static void CollectResult(NativeContext& context) noexcept { context.isolate().heap().Collect(); }
  void SetUp() override {
    ASSERT_TRUE(isolate_.RegisterNative(NativeFunction::Bind<CollectResult>("collectResult")));
    auto created = NativeInstance::Instantiate(isolate_, *ARRAY_CLEAR_IMAGE());
    ASSERT_TRUE(created) << created.error().message;
    instance_ = std::move(*created);
    const auto entry = instance_->FindFunction("calculate");
    ASSERT_TRUE(entry);
    entry_ = *entry;
    const auto prepared = Run(0);
    ASSERT_TRUE(prepared.Succeeded()) << prepared.message;
    EXPECT_EQ(prepared.value.AsInteger(), 42);
    auto& heap = isolate_.heap();
    heap.FinishCollection(); heap.Collect();
    EXPECT_EQ(Run(6).value.AsInteger(), 42);
  }
  ExecutionResult Run(std::int64_t mode) {
    const std::array arguments{Value::Integer(mode)};
    return ExecuteNativeFunction(*instance_, entry_, arguments);
  }
  Isolate isolate_;
  std::unique_ptr<NativeInstance> instance_;
  std::uint32_t entry_ = 0;
};

TEST_F(ArrayClearAotTest, ReleasesNullableStorageAtFrameExitAndPreservesSourceLeaves) {
  auto& heap = isolate_.heap();
  const auto baseline = heap.allocated_bytes();
  const auto objects = heap.object_count();
  for (const std::int64_t mode : {1, 2, 3}) {
    heap.ResetAllocationStatistics();
    const auto cleared = Run(mode);
    ASSERT_TRUE(cleared.Succeeded()) << cleared.message;
    EXPECT_EQ(cleared.value.AsInteger(), 42);
    EXPECT_EQ(heap.allocated_bytes(), baseline);
    EXPECT_EQ(heap.object_count(), objects);
    EXPECT_EQ(heap.allocation_statistics().count, 2U);
    EXPECT_GT(heap.allocation_statistics().peak_live_bytes, baseline);
    heap.Collect();
    const auto verified = Run(6);
    ASSERT_TRUE(verified.Succeeded()) << verified.message;
    EXPECT_EQ(verified.value.AsInteger(), 42);
  }
}

TEST_F(ArrayClearAotTest, FailedCopyAndCallbackMutationLeaveTheHeapReusable) {
  auto& heap = isolate_.heap();
  const auto baseline = heap.allocated_bytes();
  heap.SetAllocationLimit(baseline);
  const auto failed = Run(1);
  heap.SetAllocationLimit(std::numeric_limits<std::size_t>::max());
  EXPECT_EQ(failed.status, vela::ExecutionStatus::OutOfMemory);
  EXPECT_EQ(Run(6).value.AsInteger(), 42);
  EXPECT_EQ(Run(4).status, vela::ExecutionStatus::ConcurrentModification);
  heap.FinishCollection(); heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), baseline);
  EXPECT_EQ(Run(1).value.AsInteger(), 42);
}

TEST_F(ArrayClearAotTest, CollectionAtAnObservedSafepointKeepsOrdinaryGcOwnership) {
  class Collector final : public NativeDebugger {
   public:
    explicit Collector(Heap& heap) : heap_(heap) {}
    void AtSafepoint(const NativeDebugContext& context) noexcept override {
      if (context.top_frame().name() == "observe") {
        heap_.Collect(); ++collections;
      }
    }
    std::size_t collections = 0;
   private:
    Heap& heap_;
  } collector(isolate_.heap());
  isolate_.native_control().SetDebugger(&collector);
  const auto observed = Run(5);
  isolate_.native_control().SetDebugger(nullptr);
  ASSERT_TRUE(observed.Succeeded()) << observed.message;
  EXPECT_EQ(observed.value.AsInteger(), 42);
  EXPECT_GT(collector.collections, 0U);
  auto& heap = isolate_.heap();
  heap.FinishCollection(); heap.Collect();
  EXPECT_EQ(Run(6).value.AsInteger(), 42);
  EXPECT_EQ(Run(1).value.AsInteger(), 42);
}

TEST_F(ArrayClearAotTest, PrivateOutputsReleaseBuffersAtSuccessfulExit) {
  auto& heap = isolate_.heap();
  const auto baseline = heap.allocated_bytes();
  const auto objects = heap.object_count();
  // 这里验证返回后的即时回收；map 元素初始化与异常发布由 AOT 语言用例覆盖。
  for (const std::int64_t mode : {7, 8, 9, 10, 12}) {
    SCOPED_TRACE(mode);
    const auto result = Run(mode);
    ASSERT_TRUE(result.Succeeded()) << result.message;
    EXPECT_EQ(result.value.AsInteger(), 42);
    EXPECT_EQ(heap.allocated_bytes(), baseline);
    EXPECT_EQ(heap.object_count(), objects);
  }
}

TEST_F(ArrayClearAotTest, ReservedIntegerCopyKeepsWideValuesAndReleasesIndependentStorage) {
  auto& heap = isolate_.heap();
  const auto baseline = heap.allocated_bytes();
  const auto result = Run(13);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 42);
  EXPECT_EQ(heap.allocated_bytes(), baseline);
}

TEST_F(ArrayClearAotTest, IntegerSumChecksEverySegmentAndPreservesFailures) {
  const auto sum = Run(14);
  ASSERT_TRUE(sum.Succeeded()) << sum.message;
  EXPECT_EQ(sum.value.AsInteger(), 82089);
  EXPECT_EQ(Run(15).status, ExecutionStatus::IndexOutOfBounds);
  EXPECT_EQ(Run(16).status, ExecutionStatus::IntegerOverflow);
}

TEST_F(ArrayClearAotTest, ReleasesPrivateByteViewsAndKeepsEscapedOwnersAlive) {
  auto& heap = isolate_.heap();
  const auto baseline = heap.allocated_bytes();
  const auto objects = heap.object_count();
  const auto result = Run(17);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 42);
  EXPECT_EQ(heap.allocated_bytes(), baseline);
  EXPECT_EQ(heap.object_count(), objects);
  const auto escaped = Run(18);
  ASSERT_TRUE(escaped.Succeeded()) << escaped.message;
  EXPECT_EQ(escaped.value.AsInteger(), 42);
}

TEST_F(ArrayClearAotTest, SplicedSliceReturnsItsExternalBufferBeforeCollection) {
  auto& heap = isolate_.heap();
  const auto before = heap.allocated_bytes();
  const auto result = Run(11);
  ASSERT_TRUE(result.Succeeded()) << result.message;
  EXPECT_EQ(result.value.AsInteger(), 42);
  // 写入后至少含 132 个带标签的值。仍在链中的头部与小参数数组不应持有该缓冲区。
  EXPECT_LT(heap.allocated_bytes(), before + 132U * sizeof(Value));
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), before);
  EXPECT_EQ(Run(6).value.AsInteger(), 42);
}

}  // namespace
}  // namespace vela::runtime
'''
