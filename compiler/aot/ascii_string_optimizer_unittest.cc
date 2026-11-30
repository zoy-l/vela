#include "compiler/aot/ascii_string_optimizer.h"

#include <algorithm>

#include "gtest/gtest.h"

#include "base/opcode.h"
#include "compiler/aot/native_compiler.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/ir/ir.h"
#include "compiler/test_support/preparation_test_support.h"

namespace vela::compiler::aot {
namespace {

TEST(PrivateAsciiStringTest, StoresFormattedCaseConversionsAndTheirReadsInTheFrame) {
  const auto prepared = ir::test::Prepare(R"(
export func compare(left: int, right: int): int {
  const upper = 'Ab\0${left}'.toUpperCase();
  const lower = upper.toLowerCase();
  const expected = 'ab\0${right}';
  if (lower != expected) { return -1; }
  return lower.byteLength + lower.length;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto artifact = Compile(prepared.program, {.exports = {"compare"}});
  ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
  const auto& compare = artifact->program.functions[artifact->exports.front().function];
  const auto& code = compare.instructions;
  EXPECT_EQ(std::ranges::count(code, Opcode::FormatPrivateAscii, &ir::Instruction::opcode), 2);
  EXPECT_EQ(std::ranges::count(code, Opcode::UpperPrivateAscii, &ir::Instruction::opcode), 1);
  EXPECT_EQ(std::ranges::count(code, Opcode::LowerPrivateAscii, &ir::Instruction::opcode), 1);
  EXPECT_EQ(std::ranges::count(code, Opcode::NotEqualPrivateAscii, &ir::Instruction::opcode), 1);
  EXPECT_EQ(std::ranges::count(code, Opcode::PrivateAsciiLength, &ir::Instruction::opcode), 2);
}

TEST(PrivateAsciiStringTest, KeepsEscapesLoopCarriedValuesAndUnicodeInManagedStorage) {
  auto prepared = ir::test::Prepare(R"(
export func escape(value: int): string {
  return 'x${value}'.toUpperCase();
}
export func loop(values: int[]): int {
  let previous = '';
  for (const value in values) {
    const current = 'x${value}'.toUpperCase();
    if (previous == current) { return current.byteLength; }
    previous = current;
  }
  return 0;
}
export func unicode(value: int): int {
  return 'Straße${value}'.toUpperCase().byteLength;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  StorePrivateAsciiStringsInFrame(prepared.program);
  for (const auto& function : prepared.program.functions) {
    EXPECT_EQ(std::ranges::count(function.instructions, Opcode::FormatPrivateAscii,
                                 &ir::Instruction::opcode),
              0)
        << function.name;
  }
}

}  // namespace
}  // namespace vela::compiler::aot
