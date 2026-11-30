#include "compiler/aot/string_append_optimizer.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "base/opcode.h"
#include "compiler/aot/native_compiler.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/ir/ir.h"
#include "compiler/native/compile_options.h"
#include "compiler/native/escape_analysis.h"
#include "compiler/test_support/preparation_test_support.h"

namespace vela::compiler::aot {
namespace {

using ir::test::Prepare;

constexpr std::string_view kPrivateAppend = R"(
export func append(parts: string[]): string {
  let result = '';
  for (const part in parts) { result += part; }
  return result;
}
)";

std::size_t PrivateAppends(const ir::Function& function) {
  return static_cast<std::size_t>(std::ranges::count(
      function.instructions, Opcode::AppendPrivateString, &ir::Instruction::opcode));
}

TEST(StringAppendTest, ReusesAnEmptyPrivatePrefixThroughAMoveChain) {
  auto prepared = Prepare(kPrivateAppend);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& functions = prepared.program.functions;
  const auto append = std::ranges::find(functions, "append", &ir::Function::name);
  ASSERT_NE(append, functions.end());
  auto& code = append->instructions;
  const auto concat = std::ranges::find(code, Opcode::StringConcat, &ir::Instruction::opcode);
  ASSERT_NE(concat, code.end());
  const auto prefix = concat->lhs;
  const auto initial = std::ranges::find_if(code, [&](const auto& instruction) {
    return instruction.opcode == Opcode::Move && instruction.dst == prefix;
  });
  ASSERT_NE(initial, code.end());
  const auto position = static_cast<std::size_t>(initial - code.begin());
  const auto alias = append->register_count++;
  append->value_types.push_back(append->value_types.at(initial->lhs));
  auto copy = *initial;
  copy.dst = alias;
  initial->lhs = alias;
  for (auto& instruction : code) {
    if (IsJumpOpcode(instruction.opcode) && instruction.index >= position) {
      ++instruction.index;
    }
  }
  code.insert(initial, copy);
  ReusePrivateStringStorage(prepared.program);
  EXPECT_EQ(PrivateAppends(*append), 1U);
}

TEST(StringAppendTest, KeepsObservedSharedAndStraightLinePrefixesImmutable) {
  auto prepared = Prepare(R"(
export func shared(parts: string[], initial: string): string {
  let result = initial;
  for (const part in parts) { result += part; }
  return result;
}
export func observed(parts: string[]): string {
  let result = '';
  let previous = '';
  for (const part in parts) { previous = result; result += part; }
  return previous;
}
export func straight(first: string, second: string): string {
  return first + second;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  ReusePrivateStringStorage(prepared.program);
  for (const auto& name : {"shared", "observed", "straight"}) {
    const auto& functions = prepared.program.functions;
    const auto found = std::ranges::find(functions, name, &ir::Function::name);
    ASSERT_NE(found, functions.end());
    EXPECT_EQ(PrivateAppends(*found), 0U) << name;
  }
}

TEST(StringAppendTest, CompilationRequiresReleaseLinkedCodeWithEscapeOptimization) {
  const auto prepared = Prepare(kPrivateAppend);
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const std::array options{
      NativeOptions{.exports = {"append"}},
      NativeOptions{.optimization = NativeOptimization::Baseline, .exports = {"append"}},
      NativeOptions{.exports = {"append"}, .escape = native::EscapeOptimization::Disabled},
      NativeOptions{.exports = {"append"}, .placement = NativeCodePlacement::Dynamic},
  };
  for (std::size_t index = 0; index < options.size(); ++index) {
    const auto artifact = Compile(prepared.program, options[index]);
    ASSERT_TRUE(artifact) << frontend::DiagnosticsText(artifact.error());
    ASSERT_EQ(artifact->exports.size(), 1U);
    const auto& function = artifact->program.functions.at(artifact->exports.front().function);
    EXPECT_EQ(PrivateAppends(function), index == 0 ? 1U : 0U);
  }
}

}  // namespace
}  // namespace vela::compiler::aot
