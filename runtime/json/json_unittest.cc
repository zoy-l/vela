#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

#include "gtest/gtest.h"

#include <yyjson.h>
#include "base/execution_status.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"
#include "runtime/json/json.h"
#include "runtime/json/parsed_json.h"
#include "runtime/strings/string.h"
#include "runtime/testing/gc_test_support.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

TEST(JsonRuntimeTest, PreservesSigned64BitIntegerEndpoints) {
  Isolate isolate(1);
  const auto minimum = ParseJson("-9223372036854775808", isolate);
  ASSERT_TRUE(minimum);
  EXPECT_EQ(minimum->AsInteger(), std::numeric_limits<std::int64_t>::min());
  const auto maximum = ParseJson("9223372036854775807", isolate);
  ASSERT_TRUE(maximum);
  EXPECT_EQ(maximum->AsInteger(), std::numeric_limits<std::int64_t>::max());
}

class JsonDoubleTest : public testing::TestWithParam<std::string_view> {};
TEST_P(JsonDoubleTest, PreservesFiniteDoubleKindAndSign) {
  Isolate isolate(1);
  const auto value = ParseJson(GetParam(), isolate);
  ASSERT_TRUE(value);
  ASSERT_TRUE(value->IsDouble());
  EXPECT_TRUE(std::isfinite(value->AsDouble()));
  EXPECT_EQ(std::signbit(value->AsDouble()), GetParam().starts_with('-'));
}
INSTANTIATE_TEST_SUITE_P(
    Binary64Boundaries,
    JsonDoubleTest,
    testing::Values("1.0", "1e0", "-0.0", "1e-9999", "-1e-9999", "1.7976931348623157e308"));

struct NumberRangeCase final {
  std::string_view source;
  std::size_t offset;
};

class JsonNumberRangeTest : public testing::TestWithParam<NumberRangeCase> {};
TEST_P(JsonNumberRangeTest, RejectsOutOfRangeNumberAtItsOriginalOffset) {
  Isolate isolate;
  const auto& sample = GetParam();
  const auto value = ParseJson(sample.source, isolate);
  ASSERT_FALSE(value);
  EXPECT_EQ(value.error().status, ExecutionStatus::JsonDecodeError);
  EXPECT_EQ(value.error().offset, sample.offset);
}

constexpr std::string_view kNestedInteger = R"({"1\"":null,"items":["12",-9223372036854775809]})";
constexpr std::string_view kNestedDouble =
    R"({"escaped":"\u0031\"2","items":[3,{"😀":4,"overflow":1e9999}]})";
INSTANTIATE_TEST_SUITE_P(
    InvalidNumberRanges,
    JsonNumberRangeTest,
    testing::Values(NumberRangeCase{"9223372036854775808", 0},
                    NumberRangeCase{"18446744073709551616", 0},
                    NumberRangeCase{"-9223372036854775809", 0},
                    NumberRangeCase{"1e9999", 0},
                    NumberRangeCase{kNestedInteger, kNestedInteger.find("-9223")},
                    NumberRangeCase{kNestedDouble, kNestedDouble.find("1e9999")}));

TEST(JsonRuntimeTest, RejectsInvalidSyntaxAndUnicodeWithOriginalOffsets) {
  Isolate isolate;
  for (const auto* const source : {
           "",
           "true false",
           "[1,]",
           "//comment\nnull",
           "[NaN]",
           "Infinity",
           "\xef\xbb\xbf{}",
           R"("\uD800")",
           R"("\uDC00")",
           R"("\q")",
           "\"\xff\"",
           "\"\n\"",
       }) {
    EXPECT_FALSE(ParseJson(source, isolate)) << source;
  }
  const auto eof = ParseJson("[1,", isolate);
  ASSERT_FALSE(eof);
  EXPECT_EQ(eof.error().offset, 3U);
}

TEST(JsonRuntimeTest, OwnsUnicodeAndEmbeddedNullAndRetainsDuplicateOrder) {
  Isolate isolate(1);
  const auto parsed = ParseJson(R"({"\u0061":1,"\u0000":"\ud83d\ude00","a":2})", isolate);
  ASSERT_TRUE(parsed);
  RootRange roots(isolate.heap(), &*parsed, 1);
  isolate.heap().Collect();
  JsonEncoder encoder(isolate, *parsed);
  const auto result = encoder.Advance();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result->IsString());
  EXPECT_EQ(result->AsString()->value(), "{\"a\":2,\"\\u0000\":\"😀\"}");
}

TEST(JsonRuntimeTest, QuotesAllControlBytesAndUnicodeWithoutLosingContent) {
  Isolate isolate(1);
  std::string source;
  constexpr int kFirstPrintableByte = 32;
  for (int byte = 0; byte < kFirstPrintableByte; ++byte) {
    source += static_cast<char>(byte);
  }
  source += "\"\\中😀";
  auto& heap = isolate.heap();
  JsonEncoder encoder(isolate, Value::String(heap.AllocateString(source)));
  const auto encoded = encoder.Advance();
  ASSERT_TRUE(encoded);
  RootRange roots(heap, &*encoded, 1);
  const auto decoded = ParseJson(encoded->AsString()->value(), isolate);
  ASSERT_TRUE(decoded);
  EXPECT_EQ(decoded->AsString()->value(), source);
}

TEST(JsonRuntimeTest, EncodeErrorEscapesKeysInNestedPaths) {
  Isolate isolate(1);
  const auto parsed = ParseJson(R"({"outer":[{"a\"\\\u0000":0}]})", isolate);
  ASSERT_TRUE(parsed);
  auto& heap = isolate.heap();
  const RootRange root(heap, &*parsed, 1);
  const auto outer = Heap::LoadMapValue(*parsed->AsObject(), heap.AllocateString("outer"));
  const auto inner = heap.GetElement(*outer.AsObject(), 0);
  ASSERT_TRUE(inner);
  const auto entry = Heap::IterateCollection(*inner->AsObject())->Next();
  ASSERT_TRUE(entry);
  ASSERT_TRUE(*entry);
  ASSERT_TRUE(heap.StoreMapValue(*inner->AsObject(), (**entry).key,
                                 Value::Double(std::numeric_limits<double>::infinity())));
  JsonEncoder encoder(isolate, *parsed);
  const auto result = encoder.Advance();
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().status, ExecutionStatus::JsonEncodeError);
  EXPECT_EQ(result.error().message, R"(non-finite JSON number at $.outer[0]["a\"\\\u0000"])");
}

TEST(JsonRuntimeTest, EncodesIntegerRecordsWithExactBytesAndCodePointLength) {
  constexpr auto kValues = std::to_array({
      std::numeric_limits<std::int64_t>::min(),
      std::int64_t{-10},
      std::int64_t{0},
      std::int64_t{9},
      std::int64_t{10},
      std::numeric_limits<std::int64_t>::max(),
  });
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto* layout = isolate.CreateArrayLayout({.element = {.kind = ValueKind::Integer}});
  auto* array = heap.AllocateArray(*layout, 0);
  ASSERT_NE(array, nullptr);
  const auto values = Value::Object(array);
  const RootRange root(heap, &values, 1);
  constexpr std::string_view kPrefix = R"({"中":)";
  const auto empty = EncodeJsonIntegerRecords(heap, *array, kPrefix, "}");
  ASSERT_TRUE(empty);
  EXPECT_EQ(empty->AsString()->value(), "[]");
  std::string expected = "[";
  for (const auto value : kValues) {
    ASSERT_TRUE(heap.PushArray(*array, Value::Integer(value)));
    expected += kPrefix;
    expected += std::to_string(value);
    expected += "},";
  }
  expected.back() = ']';
  const auto encoded = EncodeJsonIntegerRecords(heap, *array, kPrefix, "}");
  ASSERT_TRUE(encoded);
  const auto* text = encoded->AsString();
  EXPECT_EQ(text->value(), expected);
  EXPECT_EQ(text->length(), expected.size() - (2 * kValues.size()));
}

TEST(JsonRuntimeTest, ReusesTraversalFramesAcrossSiblingsWithDifferentContainerKinds) {
  Isolate isolate(1);
  constexpr std::string_view kSource = R"([[1],{"a":[2,3]},[],{"b":{}},[4]])";
  const auto parsed = ParseJson(kSource, isolate);
  ASSERT_TRUE(parsed);
  JsonEncoder encoder(isolate, *parsed);
  const auto encoded = encoder.Advance();
  ASSERT_TRUE(encoded);
  EXPECT_EQ(encoded->AsString()->value(), kSource);
}

TEST(JsonRuntimeTest, TraversesDeepValuesWithoutCppRecursionAndReleasesNativeMemory) {
  Isolate isolate;
  constexpr std::size_t kDepth = 5000;
  const auto source = std::string(kDepth, '[') + "-0.0" + std::string(kDepth, ']');
  const auto baseline = isolate.heap().allocated_bytes();
  {
    const auto value = ParseJson(source, isolate);
    ASSERT_TRUE(value);
    RootRange roots(isolate.heap(), &*value, 1);
    JsonEncoder encoder(isolate, *value);
    const auto result = encoder.Advance();
    ASSERT_TRUE(result);
    EXPECT_EQ(result->AsString()->value(), source);
  }
  isolate.heap().FinishCollection();
  isolate.heap().Collect();
  EXPECT_EQ(isolate.heap().allocated_bytes(), baseline);
}

TEST(JsonRuntimeTest, RootsPendingInputBeforeAdvancingAndReleasesItOnDestruction) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  {
    auto* input = heap.AllocateString("pending 😀");
    ASSERT_NE(input, nullptr);
    JsonEncoder encoder(isolate, Value::String(input));
    heap.Collect();
    const auto result = encoder.Advance();
    ASSERT_TRUE(result);
    ASSERT_TRUE(result->IsString());
    EXPECT_EQ(result->AsString()->value(), "\"pending 😀\"");
  }
  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

TEST(ParsedJSONTest, IndexesEscapedDuplicateKeysAndEveryTokenWithoutManagedValues) {
  Isolate isolate(1);
  auto& heap = isolate.heap();
  const auto baseline = heap.allocated_bytes();
  constexpr std::string_view kSource = R"({"\u0061":1,"display.name":["😀",false],"a":42,"":null})";
  {
    ParsedJSONStorage storage(heap, kSource.size());
    auto parsed = ParsedJSON::Parse(kSource, storage);
    ASSERT_TRUE(parsed) << parsed.error().message;
    EXPECT_EQ(heap.object_count(), 0U);
    auto& document = *parsed;
    ASSERT_TRUE(document.IndexFields());
    const auto* number = document.Field(document.root(), "a");
    ASSERT_NE(number, nullptr);
    EXPECT_EQ(document.Number(number).AsInteger(), 42);
    EXPECT_EQ(document.Offset(number), kSource.find("42"));
    auto* values = document.Field(document.root(), "display.name");
    ASSERT_NE(values, nullptr);
    const auto* flag = yyjson_arr_get(values, 1);
    EXPECT_EQ(document.Offset(flag), kSource.find("false"));
    EXPECT_NE(document.Field(document.root(), ""), nullptr);
  }
  EXPECT_EQ(heap.allocated_bytes(), baseline);
}

TEST(ParsedJSONTest, InlineArenaAvoidsHeapAllocationAndExternalArenaRespectsTheBudget) {
  Isolate isolate;
  auto& heap = isolate.heap();
  heap.SetAllocationLimit(heap.allocated_bytes());
  constexpr std::string_view kSmall = "[42]";
  ParsedJSONStorage inline_storage(heap, kSmall.size());
  const auto parsed = ParsedJSON::Parse(kSmall, inline_storage);
  ASSERT_TRUE(parsed) << parsed.error().message;
  EXPECT_EQ(parsed->Number(yyjson_arr_get(parsed->root(), 0)).AsInteger(), 42);
  EXPECT_EQ(heap.allocation_statistics().count, 0U);

  const auto large = '[' + std::string(4096, ' ') + "42]";
  ParsedJSONStorage external_storage(heap, large.size());
  const auto rejected = ParsedJSON::Parse(large, external_storage);
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error().status, ExecutionStatus::OutOfMemory);
  EXPECT_EQ(heap.allocated_bytes(), 0U);
}

TEST(ParsedJSONTest, ChecksOverwrittenNumericTokensBeforeDiscardingDuplicateValues) {
  Isolate isolate;
  constexpr std::string_view kSource = R"({"a":1e9999,"a":42})";
  ParsedJSONStorage storage(isolate.heap(), kSource.size());
  const auto parsed = ParsedJSON::Parse(kSource, storage);
  ASSERT_FALSE(parsed);
  EXPECT_EQ(parsed.error().kind, JsonRuntimeError::Kind::NumberOutOfRange);
  EXPECT_EQ(parsed.error().offset, kSource.find("1e9999"));
  EXPECT_EQ(parsed.error().message, "JSON number exceeds finite double range");
  EXPECT_EQ(parsed.error().path, "$.a");
  EXPECT_EQ(isolate.heap().allocated_bytes(), 0U);
}

TEST(ParsedJSONTest, ExternalWorkspacesReuseStorageAndChargeEachBorrow) {
  constexpr std::size_t kBytes = std::size_t{1536} * 1024U;
  constexpr auto kSentinel = std::byte{42};
  constexpr auto kNestedSentinel = std::byte{17};
  Heap heap(kDefaultGcThreshold, GcScheduling::kHostDriven);
  std::byte* returned = nullptr;
  {
    JSONWorkspace first(heap, kBytes);
    ASSERT_TRUE(first.IsAllocated());
    const auto bytes = first.values();
    ASSERT_EQ(bytes.size(), kBytes);
    bytes.back() = kSentinel;
    returned = bytes.data();
    {
      JSONWorkspace nested(heap, kBytes);
      ASSERT_TRUE(nested.IsAllocated());
      const auto nested_bytes = nested.values();
      ASSERT_EQ(nested_bytes.size(), kBytes);
      EXPECT_NE(nested_bytes.data(), returned);
      nested_bytes.back() = kNestedSentinel;
      EXPECT_EQ(heap.allocated_bytes(), 2 * kBytes);
    }
    EXPECT_EQ(bytes.back(), kSentinel);
    EXPECT_EQ(heap.allocated_bytes(), kBytes);
  }
  heap.FinishCollection();
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  EXPECT_EQ(heap.committed_bytes(), kBytes);

  heap.SetAllocationLimit(kBytes - 1U);
  JSONWorkspace rejected(heap, kBytes);
  EXPECT_FALSE(rejected.IsAllocated());
  EXPECT_EQ(heap.allocated_bytes(), 0U);
  heap.SetAllocationLimit(kBytes);
  {
    JSONWorkspace reused(heap, kBytes);
    ASSERT_TRUE(reused.IsAllocated());
    const auto bytes = reused.values();
    ASSERT_EQ(bytes.size(), kBytes);
    EXPECT_EQ(bytes.data(), returned);
    EXPECT_EQ(heap.allocated_bytes(), kBytes);
    heap.SetAllocationCountLimit(heap.allocation_statistics().count);
    heap.SetAllocationLimit(2 * kBytes);
  }
  JSONWorkspace count_rejected(heap, kBytes);
  EXPECT_FALSE(count_rejected.IsAllocated());
  EXPECT_EQ(heap.allocated_bytes(), 0U);

  heap.FinishCollection();
  heap.Collect();
  EXPECT_EQ(heap.committed_bytes(), 0U);
}

TEST(ParsedJSONTest, ReusesMatchingWorkspaceWhenAllocationAdvancesSweep) {
  constexpr std::size_t kBytes = std::size_t{1536} * 1024U;
  Heap heap;
  std::uintptr_t address = 0;
  {
    JSONWorkspace first(heap, kBytes);
    ASSERT_TRUE(first.IsAllocated());
    const auto bytes = first.values();
    ASSERT_EQ(bytes.size(), kBytes);
    address = std::bit_cast<std::uintptr_t>(bytes.data());
    heap.FinishCollection();
  }
  heap.Collect();
  ASSERT_EQ(heap.committed_bytes(), kBytes);
  heap.StartCollection();
  test::FinishMarking(heap);
  JSONWorkspace reused(heap, kBytes);
  ASSERT_TRUE(reused.IsAllocated());
  EXPECT_EQ(std::bit_cast<std::uintptr_t>(reused.values().data()), address);
  EXPECT_EQ(heap.allocated_bytes(), kBytes);
  EXPECT_EQ(heap.committed_bytes(), kBytes);
}

TEST(ParsedJSONTest, KeepsTheRootSyntaxMessageAfterReleasingParseStorage) {
  Isolate isolate;
  JsonRuntimeError error;
  {
    constexpr std::string_view kSource = "?";
    ParsedJSONStorage storage(isolate.heap(), kSource.size());
    auto parsed = ParsedJSON::Parse(kSource, storage);
    ASSERT_FALSE(parsed);
    error = std::move(parsed.error());
  }
  EXPECT_EQ(error.kind, JsonRuntimeError::Kind::Syntax);
  EXPECT_EQ(error.offset, 0U);
  EXPECT_EQ(error.path, "$");
  EXPECT_FALSE(error.message.empty());
}

TEST(ParsedJSONTest, LocatesSyntaxErrorsInTheKnownStructuralPrefix) {
  Isolate isolate(1);
  constexpr std::string_view kSource = R"({"display\u002ename":[0,{"value":truX}]})";
  ParsedJSONStorage storage(isolate.heap(), kSource.size());
  const auto parsed = ParsedJSON::Parse(kSource, storage);
  ASSERT_FALSE(parsed);
  EXPECT_EQ(parsed.error().kind, JsonRuntimeError::Kind::Syntax);
  EXPECT_EQ(parsed.error().path, "$[\"display.name\"][1].value");
  EXPECT_EQ(isolate.heap().allocated_bytes(), 0U);
}

TEST(ParsedJSONTest, IndexesDeepInputWithoutCppRecursionAndReleasesAllNativeStorage) {
  Isolate isolate;
  constexpr std::size_t kDepth = 5000;
  const auto source = std::string(kDepth, '[') + "42" + std::string(kDepth, ']');
  {
    ParsedJSONStorage storage(isolate.heap(), source.size());
    const auto parsed = ParsedJSON::Parse(source, storage);
    ASSERT_TRUE(parsed);
    EXPECT_EQ(parsed->size(), kDepth + 1);
  }
  EXPECT_EQ(isolate.heap().allocated_bytes(), 0U);
}

}  // namespace
}  // namespace vela::runtime
