#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "base/execution_status.h"
#include "gtest/gtest.h"

#include "base/builtin.h"
#include "runtime/isolate/isolate.h"
#include "runtime/library/builtins.h"
#include "runtime/value/value.h"

namespace vela::runtime {
namespace {

TEST(NumericConversionTest, PreservesInt64BoundaryAndExplicitRounding) {
  Isolate isolate;
  const auto convert = [&](Builtin builtin, Value value) {
    return ExecuteBuiltin(builtin, std::array{value}, isolate.heap());
  };
  const auto converted = convert(Builtin::NumericToInt, Value::Double(-0x1p63));
  ASSERT_TRUE(converted.has_value());
  EXPECT_EQ(converted->AsInteger(), std::numeric_limits<std::int64_t>::min());
  const auto rounded = convert(Builtin::NumericToDouble, Value::Integer(9007199254740993LL));
  ASSERT_TRUE(rounded.has_value());
  EXPECT_DOUBLE_EQ(rounded->AsDouble(), 9007199254740992.0);
  const auto preserved = convert(Builtin::NumericToDouble, Value::Double(-0.0));
  ASSERT_TRUE(preserved.has_value());
  EXPECT_TRUE(std::signbit(preserved->AsDouble()));
}

TEST(NumericConversionTest, TruncatesFractionsAndRejectsNonFiniteAndAdjacentOutOfRangeInputs) {
  Isolate isolate;
  const std::array inputs{-42.75, -0.75, -0x1p-1074, 0.75, 42.75, 0x1.fffffffffffffp62};
  const std::array<std::int64_t, 6> expected{-42, 0, 0, 0, 42, 9223372036854774784LL};
  for (std::size_t index = 0; index < inputs.size(); ++index) {
    const auto converted = ExecuteBuiltin(Builtin::NumericToInt,
                                          std::array{Value::Double(inputs[index])}, isolate.heap());
    ASSERT_TRUE(converted) << inputs[index];
    EXPECT_EQ(converted->AsInteger(), expected[index]);
  }
  const std::array invalid{
      -0x1.0000000000001p63,
      0x1p63,
      -std::numeric_limits<double>::infinity(),
      std::numeric_limits<double>::infinity(),
      std::numeric_limits<double>::quiet_NaN(),
  };
  for (const auto input : invalid) {
    const auto converted =
        ExecuteBuiltin(Builtin::NumericToInt, std::array{Value::Double(input)}, isolate.heap());
    ASSERT_FALSE(converted) << input;
    EXPECT_EQ(converted.error(), ExecutionStatus::InvalidNumericConversion);
  }
}

}  // namespace
}  // namespace vela::runtime
