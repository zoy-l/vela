#include <cmath>
#include <string_view>

#include "base/execution_status.h"
#include "gtest/gtest.h"

#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/isolate/isolate.h"

namespace vela::compiler {
namespace {

TEST(NumericConversionTest, ConvertsExplicitlyWithoutAllocating) {
  constexpr std::string_view source = R"(
func main(): bool {
  const positive: double = 42.9;
  const negative: double = -42.9;
  const minimum: double = -9223372036854775808.0;
  return positive.toInt() == 42 && negative.toInt() == -42 &&
         minimum.toInt().toDouble() == minimum &&
         42.toInt() == 42 && 42.toDouble() == 42.0 &&
         positive.toDouble() == positive && (-0.0).toInt() == 0 &&
         32767.toDouble() == 32767.0 &&
         9007199254740993.toDouble() == 9007199254740992.0 &&
         (-0.75).toInt() == 0 && 0.75.toInt() == 0 &&
         (-5e-324).toInt() == 0 &&
         9223372036854774784.0.toInt() == 9223372036854774784;
}
)";
  runtime::Isolate isolate(1);
  const auto entry = test::CompileCleanSource(source, isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto before = isolate.heap().allocated_bytes();
  const auto result = test::Execute(**entry);
  ASSERT_TRUE(result.Succeeded());
  ASSERT_TRUE(result.value.IsBoolean());
  EXPECT_TRUE(result.value.AsBoolean());
  EXPECT_EQ(isolate.heap().allocated_bytes(), before);
}

TEST(NumericConversionTest, PreservesNegativeZeroWhenConvertingToDouble) {
  runtime::Isolate isolate;
  const auto entry =
      test::CompileCleanSource("func main(): double { return (-0.0).toDouble(); }", isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  ASSERT_TRUE(result.Succeeded());
  ASSERT_TRUE(result.value.IsDouble());
  EXPECT_EQ(result.value.AsDouble(), 0.0);
  EXPECT_TRUE(std::signbit(result.value.AsDouble()));
}

class InvalidNumericConversionTest : public testing::TestWithParam<std::string_view> {};

TEST_P(InvalidNumericConversionTest, RejectsNonFiniteAndOutOfRangeDoubles) {
  runtime::Isolate isolate;
  const auto compiled = test::CompileSource(GetParam(), isolate);
  ASSERT_TRUE(compiled.Succeeded());
  const auto result = test::Execute(*compiled.instance, "main");
  EXPECT_EQ(result.status, ExecutionStatus::InvalidNumericConversion);
}

INSTANTIATE_TEST_SUITE_P(
    Boundaries,
    InvalidNumericConversionTest,
    testing::Values(
        "func main(): int { return 9223372036854775808.0.toInt(); }",
        "func main(): int { return (-9223372036854777856.0).toInt(); }",
        "func main(): int { const x: double = 1e308 * 1e308; return x.toInt(); }",
        "func main(): int { const x: double = -1e308 * 1e308; return x.toInt(); }",
        "func main(): int { const x: double = 1e308 * 1e308; return (x - x).toInt(); }"));

class NumericTypeBoundaryTest : public testing::TestWithParam<std::string_view> {};

TEST_P(NumericTypeBoundaryTest, RejectsImplicitConversionsAndInvalidReceivers) {
  test::ExpectRejectedSource(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    StrictTypes,
    NumericTypeBoundaryTest,
    testing::Values("func main(): double { return 42; }",
                    "func main(): int { return 42.0; }",
                    "func main(): double { return 1 + 2.0; }",
                    "func main(): int { return true.toInt(); }",
                    "func main(): double { return false.toDouble(); }",
                    "func main(): int { const x: double? = null; return x.toInt(); }"));

}  // namespace
}  // namespace vela::compiler
