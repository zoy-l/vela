#include <array>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

#include "gtest/gtest.h"

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/strings/string.h"
#include "runtime/strings/unicode_operations.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

class UnicodeDestinationTest : public testing::TestWithParam<std::uint32_t> {};

TEST_P(UnicodeDestinationTest, RejectsWrongLengthBeforeChangingAnyElement) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  std::array<Value, 2> arguments;
  RootRange roots(heap, arguments.data(), arguments.size());
  arguments.front() = Value::String(heap.AllocateString("aé"));
  const auto length = GetParam();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  auto* array = heap.AllocateArray(*layout, length);
  ASSERT_NE(array, nullptr);
  arguments.back() = Value::Object(array);
  EXPECT_EQ(ExecuteUnicodeBuiltin(Builtin::StringGraphemes, arguments, heap),
            std::unexpected(ExecutionStatus::TypeError));
  const auto first = heap.GetElement(*array, 0);
  ASSERT_TRUE(first);
  EXPECT_TRUE(first->IsNull());
}

INSTANTIATE_TEST_SUITE_P(ShortAndLong,
                         UnicodeDestinationTest,
                         testing::Values(std::uint32_t{1}, std::uint32_t{3}));

TEST(UnicodeOperationsTest, CodePointSnapshotsPublishIndependentCertifiedArrays) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  std::array<Value, 3> values;
  const RootRange roots(heap, values.data(), values.size());
  constexpr auto kText = std::to_array("a\0中😀!");
  auto* text = heap.AllocateString(std::string_view(kText.data(), kText.size() - 1U));
  ASSERT_NE(text, nullptr);
  values.front() = Value::String(text);
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  auto* first = heap.AllocateCodePoints(*layout, *text);
  ASSERT_NE(first, nullptr);
  values[1] = Value::Object(first);
  auto* second = heap.AllocateCodePoints(*layout, *text);
  ASSERT_NE(second, nullptr);
  values.back() = Value::Object(second);
  heap.Collect();

  constexpr std::array<std::int64_t, 5> kPoints{'a', 0, 0x4E2D, 0x1F600, '!'};
  for (auto* array : {first, second}) {
    EXPECT_EQ(heap.ArrayLength(*array), kPoints.size());
    EXPECT_EQ(internal::ArrayBuffer(*array).integer_range,
              internal::IntegerArrayRange::Nonnegative31);
    for (std::uint32_t index = 0; index < kPoints.size(); ++index) {
      const auto point = heap.GetElement(*array, index);
      ASSERT_TRUE(point);
      EXPECT_EQ(point->AsInteger(), kPoints[index]);
    }
  }
  ASSERT_TRUE(heap.SetElement(*first, 0, Value::Integer(-1)));
  const auto unchanged = heap.GetElement(*second, 0);
  ASSERT_TRUE(unchanged);
  EXPECT_EQ(unchanged->AsInteger(), 'a');
}

TEST(UnicodeOperationsTest, GraphemeSliceUsesClusterBoundariesAndValidatesEnd) {
  Heap heap;
  std::array<Value, 3> arguments = {
      Value::String(heap.AllocateString("á👩‍💻z")),
      Value::Integer(1),
      Value::Integer(2),
  };
  RootRange roots(heap, arguments.data(), arguments.size());
  const auto slice = ExecuteUnicodeBuiltin(Builtin::StringGraphemeSlice, arguments, heap);
  ASSERT_TRUE(slice);
  EXPECT_EQ(slice->AsString()->value(), "👩‍💻");
  arguments.back() = Value::Integer(4);
  EXPECT_EQ(ExecuteUnicodeBuiltin(Builtin::StringGraphemeSlice, arguments, heap).error(),
            ExecutionStatus::IndexOutOfBounds);
  arguments.at(1) = Value::Integer(0);
  arguments.back() = Value::Integer(0);
  const auto empty = ExecuteUnicodeBuiltin(Builtin::StringGraphemeSlice, arguments, heap);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty->AsString()->value().empty());
}

TEST(UnicodeOperationsTest, LongGraphemeFillKeepsEverySegmentAliveAcrossCollections) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const std::string source(80, 'x');
  std::array<Value, 2> arguments;
  RootRange roots(heap, arguments.data(), arguments.size());
  arguments.front() = Value::String(heap.AllocateString(source));
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  auto* array = heap.AllocateArray(*layout, static_cast<std::uint32_t>(source.size()));
  ASSERT_NE(array, nullptr);
  arguments.back() = Value::Object(array);
  ASSERT_TRUE(ExecuteUnicodeBuiltin(Builtin::StringGraphemes, arguments, heap));
  heap.Collect();
  const auto joined = heap.JoinArray(*array, "");
  ASSERT_TRUE(joined);
  EXPECT_EQ((*joined)->value(), source);
}

}  // namespace
}  // namespace vela::runtime
