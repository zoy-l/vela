#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <sstream>
#include <string>
#include <string_view>

#include "gtest/gtest.h"

#include "base/builtin.h"
#include "base/execution_status.h"
#include "runtime/heap/array_storage.h"
#include "runtime/heap/heap.h"
#include "runtime/regexp/regexp.h"
#include "runtime/strings/string.h"
#include "runtime/value/object.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

constexpr auto kRepeatedSearches = 100;
constexpr auto kAmbiguousInputLength = 200;

class RegExpTest : public testing::Test {
 protected:
  std::expected<Value, RegExpFailure> Call(Builtin builtin,
                                           std::initializer_list<Value> arguments,
                                           const ArrayLayout* layout = nullptr) {
    return ExecuteRegExpBuiltin(builtin, arguments, heap(), layout);
  }

  void Compile(std::string_view source) {
    roots().at(0) = Value::String(heap().AllocateString(source));
    const auto compiled = Call(Builtin::NewRegExp, {
                                                       roots().at(0),
                                                       Value::Boolean(false),
                                                       Value::Boolean(true),
                                                       Value::Boolean(false),
                                                   });
    ASSERT_TRUE(compiled) << compiled.error().message;
    roots().at(0) = *compiled;
  }

  void Input(std::string_view text) {
    roots().at(1) = Value::String(heap().AllocateString(text));
    ASSERT_NE(roots().at(1).AsString(), nullptr);
  }

  Heap& heap() { return heap_; }
  std::array<Value, 3>& roots() { return roots_; }

 private:
  Heap heap_{1};
  std::array<Value, 3> roots_{};
  RootRange root_{heap_, roots_.data(), roots_.size()};
};

TEST_F(RegExpTest, HasMatchDoesNotAllocateGCObjectsOrAccumulateWorkBuffers) {
  Compile("(?<word>\\w+)");
  Input("😀中文42");
  heap().Collect();
  const auto warmup = Call(Builtin::RegExpHasMatch, {roots().at(0), roots().at(1)});
  ASSERT_TRUE(warmup);
  ASSERT_TRUE(warmup->AsBoolean());
  const auto objects = heap().object_count();
  const auto bytes = heap().allocated_bytes();
  const auto committed = heap().committed_bytes();
  for (int iteration = 0; iteration < kRepeatedSearches; ++iteration) {
    const auto result = Call(Builtin::RegExpHasMatch, {roots().at(0), roots().at(1)});
    ASSERT_TRUE(result) << result.error().message;
    EXPECT_TRUE(result->AsBoolean());
  }
  EXPECT_EQ(heap().object_count(), objects);
  EXPECT_EQ(heap().allocated_bytes(), bytes);
  EXPECT_EQ(heap().committed_bytes(), committed);
}

TEST_F(RegExpTest, MatchAloneKeepsInputPatternAndCapturesAlive) {
  Compile("(?<letter>中)(x)?()");
  Input("😀中");
  const auto matched = Call(Builtin::RegExpFirstMatch, {roots().at(0), roots().at(1)});
  ASSERT_TRUE(matched);
  roots().at(2) = *matched;
  roots().at(0) = Value::Null();
  roots().at(1) = Value::Null();
  heap().Collect();
  const auto text = Call(Builtin::RegExpMatchGroup, {roots().at(2), Value::Integer(1)});
  ASSERT_TRUE(text);
  EXPECT_EQ(text->AsString()->value(), "中");
  EXPECT_TRUE(Call(Builtin::RegExpMatchGroup, {roots().at(2), Value::Integer(2)})->IsNull());
  const auto empty = Call(Builtin::RegExpMatchGroup, {roots().at(2), Value::Integer(3)});
  ASSERT_TRUE(empty);
  EXPECT_EQ(empty->AsString()->value(), "");
  roots().at(2) = Value::Null();
  heap().Collect();
  heap().Collect();
  EXPECT_EQ(heap().allocated_bytes(), 0);
  EXPECT_EQ(heap().object_count(), 0);
}

TEST_F(RegExpTest, ReadingGroupsPreservesTheCaptureIndexRange) {
  const ArrayLayout integers{.element = {.kind = ValueKind::Integer}};
  const ArrayLayout strings{.element = {.kind = ValueKind::String, .nullable = true}};
  Compile("(x)");
  Input("x");
  const auto matched = Call(Builtin::RegExpFirstMatch, {roots()[0], roots()[1]});
  ASSERT_TRUE(matched);
  roots()[2] = *matched;
  auto* indices = heap().AllocateArray(integers, 1);
  ASSERT_NE(indices, nullptr);
  roots()[1] = Value::Object(indices);
  ASSERT_TRUE(heap().SetElement(*indices, 0, Value::Integer(1)));
  const auto groups = Call(Builtin::RegExpMatchGroups, {roots()[2], roots()[1]}, &strings);
  ASSERT_TRUE(groups);
  EXPECT_EQ(heap().GetElement(*groups->AsObject(), 0)->AsString()->value(), "x");
  EXPECT_EQ(internal::ArrayBuffer(*indices).integer_range,
            internal::IntegerArrayRange::Nonnegative31);
}

TEST_F(RegExpTest, EmptyMatchesAdvanceOneUnicodeScalarAndIncludeTheEndBoundary) {
  Compile("(?=.)|$");
  Input("😀中");
  const ArrayLayout layout{
      .element = {.kind = ValueKind::Object, .object_kind = ObjectKind::RegExpMatch},
  };
  const auto matched =
      Call(Builtin::RegExpAllMatches,
           {roots().at(0), roots().at(1), Value::Integer(0), Value::Integer(0)}, &layout);
  ASSERT_TRUE(matched);
  roots().at(2) = *matched;
  auto& array = *matched->AsObject();
  ASSERT_EQ(Heap::ArrayLength(array), 3U);
  const auto middle = heap().GetElement(array, 1).value();
  EXPECT_EQ(Call(Builtin::RegExpMatchStart, {middle})->AsInteger(), 1);
  const auto end = heap().GetElement(array, 2).value();
  EXPECT_EQ(Call(Builtin::RegExpMatchStart, {end})->AsInteger(), 2);
}

TEST_F(RegExpTest, GrowingMatchArrayKeepsEveryCaptureAliveAcrossCollection) {
  constexpr std::uint32_t kMatches = 130;
  Compile("(中)");
  std::string text;
  for (std::uint32_t index = 0; index < kMatches; ++index) {
    text += "😀中";
  }
  Input(text);
  const ArrayLayout layout{
      .element = {.kind = ValueKind::Object, .object_kind = ObjectKind::RegExpMatch},
  };
  const auto matches =
      Call(Builtin::RegExpAllMatches,
           {roots().at(0), roots().at(1), Value::Integer(0), Value::Integer(0)}, &layout);
  ASSERT_TRUE(matches);
  roots() = {Value::Null(), Value::Null(), *matches};
  heap().Collect();

  auto& array = *matches->AsObject();
  ASSERT_EQ(Heap::ArrayLength(array), kMatches);
  EXPECT_EQ(Heap::ArrayMutation(array), kMatches);
  for (std::uint32_t index = 0; index < kMatches; ++index) {
    const auto match = heap().GetElement(array, index);
    ASSERT_TRUE(match);
    const auto start = Call(Builtin::RegExpMatchStart, {*match});
    ASSERT_TRUE(start);
    EXPECT_EQ(start->AsInteger(), static_cast<std::int64_t>((2 * index) + 1));
    const auto end = Call(Builtin::RegExpMatchEnd, {*match});
    ASSERT_TRUE(end);
    EXPECT_EQ(end->AsInteger(), static_cast<std::int64_t>((2 * index) + 2));
    const auto group = Call(Builtin::RegExpMatchGroup, {*match, Value::Integer(1)});
    ASSERT_TRUE(group);
    EXPECT_EQ(group->AsString()->value(), "中");
  }
  roots().at(2) = Value::Null();
  heap().Collect();
  EXPECT_EQ(heap().object_count(), 0);
}

TEST_F(RegExpTest, CapturesPreserveUnicodeAbsentAndEmptyValuesAcrossCacheReplacementAndCollection) {
  Compile("(?<letter>中)(x)?()(a)(b)");
  constexpr auto kCaptures = std::to_array<std::string_view>({"中", "x", "", "a", "b"});
  for (const std::string_view input : {"😀中xab", "😀中ab"}) {
    Input(input);
    const auto found = Call(Builtin::RegExpFirstMatch, {roots()[0], roots()[1]});
    ASSERT_TRUE(found);
    roots()[2] = *found;
    const auto name = Value::String(heap().AllocateString("letter"));
    const RootRange name_root(heap(), &name, 1);
    const auto named = ReadRegExpNamedGroup(heap(), *found->AsObject(), *name.AsString());
    ASSERT_TRUE(named);
    ASSERT_NE(*named, nullptr);
    EXPECT_EQ((*named)->value(), "中");
    for (const auto index : {1, 5, 1, 3, 2}) {
      heap().Collect();
      const auto group = ReadRegExpGroup(heap(), *found->AsObject(), index);
      ASSERT_TRUE(group);
      if (index == 2 && input == "😀中ab") {
        EXPECT_EQ(*group, nullptr);
      } else {
        ASSERT_NE(*group, nullptr);
        EXPECT_EQ((*group)->value(), kCaptures.at(static_cast<std::size_t>(index - 1)));
      }
    }
    EXPECT_EQ(ReadRegExpGroup(heap(), *found->AsObject(), -1).error(),
              ExecutionStatus::IndexOutOfBounds);
    EXPECT_EQ(ReadRegExpGroup(heap(), *found->AsObject(), 6).error(),
              ExecutionStatus::IndexOutOfBounds);
  }
}

TEST_F(RegExpTest, DebugDescriptionsExposeSourceAndCodePointRange) {
  Compile("(中)");
  Input("😀中");
  std::ostringstream pattern;
  WriteRegExp(pattern, *roots().at(0).AsObject());
  EXPECT_EQ(pattern.str(), "RegExp(pattern=(中))");
  const auto found = Call(Builtin::RegExpFirstMatch, {roots().at(0), roots().at(1)});
  ASSERT_TRUE(found);
  std::ostringstream match;
  WriteRegExp(match, *found->AsObject());
  EXPECT_EQ(match.str(), "RegExpMatch(start=1, end=2, groupCount=1)");
}

struct LimitCase final {
  std::string_view source;
  std::string_view message;
};

class RegExpLimitTest : public RegExpTest, public testing::WithParamInterface<LimitCase> {};

TEST_P(RegExpLimitTest, LimitsAreRecoverableAndReleaseOperationMemory) {
  const auto& sample = GetParam();
  Compile(sample.source);
  Input(std::string(kAmbiguousInputLength, 'a') + '!');
  heap().Collect();
  const auto bytes = heap().allocated_bytes();
  for (int attempt = 0; attempt < 2; ++attempt) {
    const auto result = Call(Builtin::RegExpHasMatch, {roots().at(0), roots().at(1)});
    ASSERT_FALSE(result);
    const auto& error = result.error();
    EXPECT_EQ(error.status, ExecutionStatus::RegExpLimitError);
    EXPECT_NE(error.message.find(sample.message), std::string::npos);
    EXPECT_EQ(heap().allocated_bytes(), bytes);
  }
  Compile("a");
  const auto recovered = Call(Builtin::RegExpHasMatch, {roots().at(0), roots().at(1)});
  ASSERT_TRUE(recovered);
  EXPECT_TRUE(recovered->AsBoolean());
}

INSTANTIATE_TEST_SUITE_P(
    InterpreterBudgets,
    RegExpLimitTest,
    testing::Values(
        LimitCase{.source = "(*NO_START_OPT)(*LIMIT_MATCH=1)(a+)+$", .message = "match limit"},
        LimitCase{.source = "(*NO_START_OPT)(*LIMIT_DEPTH=1)(a+)+$", .message = "depth limit"},
        LimitCase{.source = "(*NO_START_OPT)(*LIMIT_HEAP=0)(a+)+$", .message = "heap limit"}));

TEST_F(RegExpTest, ExecutionErrorPreservesPatternReusabilityAndReleasesBuffers) {
  Compile("(?R)");
  Input("");
  heap().Collect();
  const auto bytes = heap().allocated_bytes();
  const auto result = Call(Builtin::RegExpFirstMatch, {roots().at(0), roots().at(1)});
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().status, ExecutionStatus::RegExpExecutionError);
  EXPECT_EQ(heap().allocated_bytes(), bytes);
  const auto repeated = Call(Builtin::RegExpHasMatch, {roots().at(0), roots().at(1)});
  ASSERT_FALSE(repeated);
  EXPECT_EQ(repeated.error().status, ExecutionStatus::RegExpExecutionError);
}

TEST_F(RegExpTest, AllMatchesFailureDoesNotExposePartialArray) {
  Compile("(*NO_START_OPT)(*LIMIT_MATCH=10)a|(?R)");
  Input("a!");
  const ArrayLayout layout{
      .element = {.kind = ValueKind::Object, .object_kind = ObjectKind::RegExpMatch},
  };
  const auto result =
      Call(Builtin::RegExpAllMatches,
           {roots().at(0), roots().at(1), Value::Integer(0), Value::Integer(0)}, &layout);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.error().status, ExecutionStatus::RegExpExecutionError);
  roots().at(0) = Value::Null();
  roots().at(1) = Value::Null();
  heap().Collect();
  heap().Collect();
  EXPECT_EQ(heap().allocated_bytes(), 0);
}

}  // namespace
}  // namespace vela::runtime
