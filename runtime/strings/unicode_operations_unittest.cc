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

TEST(UnicodeOperationsTest, GraphemeSnapshotsAreIndependentAndRetainCodePointLengths) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  std::array<Value, 3> values;
  RootRange roots(heap, values.data(), values.size());
  auto* source = heap.AllocateString("á👩‍💻");
  ASSERT_NE(source, nullptr);
  values[0] = Value::String(source);
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  auto* first = heap.AllocateGraphemes(*layout, *source);
  ASSERT_NE(first, nullptr);
  values[1] = Value::Object(first);
  auto* second = heap.AllocateGraphemes(*layout, *source);
  ASSERT_NE(second, nullptr);
  values[2] = Value::Object(second);
  ASSERT_TRUE(Heap::ClearArray(*first));
  heap.Collect();
  EXPECT_EQ(heap.ArrayLength(*second), 2U);
  const auto clusters = Heap::StringElements(*second);
  ASSERT_TRUE(clusters);
  EXPECT_EQ((*clusters)[0]->value(), "á");
  EXPECT_EQ((*clusters)[0]->length(), 2U);
  EXPECT_EQ((*clusters)[1]->value(), "👩‍💻");
  EXPECT_EQ((*clusters)[1]->length(), 3U);
}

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
  constexpr int kUniqueAsciiClusters = 96;
  std::string source;
  for (int index = 0; index < kUniqueAsciiClusters; ++index) {
    const auto cluster = static_cast<char>(' ' + index);
    source.append(2, cluster);
  }
  std::array<Value, 2> arguments;
  RootRange roots(heap, arguments.data(), arguments.size());
  auto* text = heap.AllocateString(source);
  ASSERT_NE(text, nullptr);
  arguments.front() = Value::String(text);
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::String}});
  auto* array = heap.AllocateGraphemes(*layout, *text);
  ASSERT_NE(array, nullptr);
  arguments.back() = Value::Object(array);
  heap.Collect();
  const auto joined = heap.JoinArray(*array, "");
  ASSERT_TRUE(joined);
  EXPECT_EQ((*joined)->value(), source);
}

}  // namespace
}  // namespace vela::runtime
