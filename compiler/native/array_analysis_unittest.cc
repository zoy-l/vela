#include "compiler/native/array_analysis.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "base/native_program_mode.h"
#include "base/opcode.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/ir/ir.h"
#include "compiler/test_support/preparation_test_support.h"

namespace vela::compiler::native {
namespace {

TEST(ArrayAnalysisTest, FrameArrayKeepsOnlyPrivateEntryAllocationsWithoutLaterPublication) {
  for (const std::string_view source : {
           R"(export func run(input: int[]): int {
  const values = input.slice(); const alias = values; alias.clear(); return values.capacity;
})",
           R"(export func run(input: string?[]): int {
  const values = input.slice(); values.clear(); return values.length;
})",
           R"(export func run(input: int[]): int {
  const values = input.slice(); values.reverse(); values.shift(); values.pop(); return values.length;
})",
       }) {
    const auto prepared = ir::test::Prepare(source);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto& functions = prepared.program.functions;
    const auto function = std::ranges::find(functions, "run", &ir::Function::name);
    ASSERT_NE(function, functions.end());
    const auto plan = FindFrameLocalStorage(*function, functions);
    ASSERT_TRUE(plan) << source;
    EXPECT_EQ(plan->lifetime, FrameStorageLifetime::LastAllocation);
  }
}

TEST(ArrayAnalysisTest, FrameArrayRetainsPrivateSlicesAcrossMutationsAndAllocations) {
  for (const std::string_view source : {
           R"(export func run(input: int[]): int {
  const values = input.slice(); values[0] = 42; return values[0];
})",
           R"(export func run(input: int[]): int {
  const values = input.slice(); const extra = [42]; return values.length + extra[0];
})",
           R"(export func run(input: int[]): int {
  const values = input.slice(); values.unshift(-1, -2); return values.length;
})",
           R"(export func run(input: int[]): int {
  const values = input.slice(); values.reserve(input.length * 2); return values.capacity;
})",
           R"(export func run(input: int[]): int {
  const values = input.slice(); const removed = values.splice(1, 1, -2, -1); return removed.length;
})",
       }) {
    const auto prepared = ir::test::Prepare(source);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto& functions = prepared.program.functions;
    const auto function = std::ranges::find(functions, "run", &ir::Function::name);
    ASSERT_NE(function, functions.end());
    const auto plan = FindFrameLocalStorage(*function, functions);
    ASSERT_TRUE(plan) << source;
    EXPECT_EQ(plan->lifetime, FrameStorageLifetime::RootedResult);
  }
}

TEST(ArrayAnalysisTest, FrameArrayRejectsEscapesBoxedRemovalAndRepeatedConstruction) {
  for (
      const std::string_view source : {
          R"(export func run(input: int[]): int[] { return input.slice(); })",
          R"(export func run(input: int[]): int[] { const values = input.slice(); return values.reverse(); })",
          R"(struct Pair { x:int; } export func run(input: Pair[]): int {
  const values = input.slice(); const item = values.pop(); return item?.x ?? 0;
})",
          R"(let saved: int[] = []; export func run(input: int[]): int {
  const values = input.slice(); saved = values; return values.length;
})",
          R"(export func run(input: int[]): int {
  if (input.length > 0) { const values = input.slice(); values.clear(); } return 42;
})",
          R"(export func run(input: dynamic[]): int {
  const values = input.slice(); values[0] = values; return values.length;
})",
          R"(export func run(input: int[], choose: bool): int[] {
  let alias = input; const values = input.slice(); if (choose) { alias = values; } return alias;
})",
      }) {
    const auto prepared = ir::test::Prepare(source);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto& functions = prepared.program.functions;
    const auto function = std::ranges::find(functions, "run", &ir::Function::name);
    ASSERT_NE(function, functions.end());
    EXPECT_FALSE(FindFrameLocalStorage(*function, functions).has_value()) << source;
  }
}

template <class Visitor>
std::size_t VisitArrayReads(const ir::Program& program,
                            const ProgramArrayAccessFacts& facts,
                            const Visitor& visitor) {
  std::size_t reads = 0;
  for (std::size_t index = 0; index < program.functions.size(); ++index) {
    const auto& function_facts = facts.generic[index];
    for (const auto& instruction : program.functions[index].instructions) {
      if (instruction.opcode == Opcode::GetIndex) {
        visitor(function_facts, instruction.lhs);
        ++reads;
      }
    }
  }
  return reads;
}

TEST(ArrayAnalysisTest, CombinesAliasesBranchesAndEveryLoopWrite) {
  const auto prepared = ir::test::Prepare(R"(
export func sum(value: int, choose: bool): int {
  const values = [1, 2];
  const alias = values;
  if (choose) { alias[0] = value & 255; } else { values[0] = value & 15; }
  for (let index = 0; index < 10; index++) { alias[1] = (values[0] + index) & 255; }
  return alias[1];
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  const auto facts = AnalyzeArrayAccess(program, ArrayAnalysisMode::FixedStorage);
  const auto reads = VisitArrayReads(program, facts, [](const auto& result, ir::RegisterId reg) {
    constexpr std::uint64_t kByteMask = 255;
    EXPECT_EQ(result.element_bits.at(reg), kByteMask);
  });
  EXPECT_GT(reads, 0U);
}

TEST(ArrayAnalysisTest, CallsCapturesUnknownAliasesAndUnmaskedWritesRemoveTheBound) {
  for (const std::string_view source : {
           R"(
func alter(values: int[], value: int): void { values[0] = value; }
export func sum(value: int): int {
  const values = [1]; const alias = values;
  alter(alias, value);
  return values[0];
})",
           R"(
export func sum(value: int): int {
  const values = [1];
  const operation = () => { values[0] = value; };
  operation();
  return values[0];
})",
           R"(
class Box { values: int[]; }
func alter(box: Box, value: int): void { box.values[0] = value; }
export func sum(value: int): int {
  const values = [1];
  const box = Box(values: values);
  alter(box, value);
  return values[0];
})",
           R"(
external func input(): int[];
let shared = input();
export func sum(choose: bool): int {
  let values = [1];
  if (choose) { values = shared; }
  return values[0];
})",
           R"(
export func sum(value: int): int {
  const values = [1];
  const alias = values;
  alias[0] = value;
  return values[0];
})",
       }) {
    SCOPED_TRACE(source);
    const auto prepared = ir::test::Prepare(source);
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto& program = prepared.program;
    const auto facts = AnalyzeArrayAccess(program, ArrayAnalysisMode::FixedStorage);
    const auto reads = VisitArrayReads(program, facts, [](const auto& result, ir::RegisterId reg) {
      EXPECT_EQ(result.element_bits.at(reg), std::numeric_limits<std::uint64_t>::max());
    });
    EXPECT_GT(reads, 0U);
  }
}

TEST(ArrayAnalysisTest, CombinesClosedGlobalInitializersRebindingsAndCrossFunctionWrites) {
  auto prepared = ir::test::Prepare(R"(
let shared = [1, 2];
let other = shared;
export func prepare(value: int, choose: bool): void {
  shared.clear();
  shared.reserve(4);
  shared.push(value & 255);
  other[0] = value & 511;
  if (choose) { shared = [1023]; }
}
export func sum(): int {
  const alias = shared;
  return alias[0] + other[0];
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  auto& program = prepared.program;
  for (const auto mode : {NativeProgramMode::Closed, NativeProgramMode::Reloadable}) {
    program.native_mode = mode;
    const auto analysis_mode = mode == NativeProgramMode::Closed ? ArrayAnalysisMode::FixedStorage
                                                                 : ArrayAnalysisMode::Elements;
    const auto facts = AnalyzeArrayAccess(program, analysis_mode);
    const auto expected = mode == NativeProgramMode::Closed
                              ? std::uint64_t{1023}
                              : std::numeric_limits<std::uint64_t>::max();
    const auto reads = VisitArrayReads(program, facts, [&](const auto& result, ir::RegisterId reg) {
      EXPECT_EQ(result.element_bits.at(reg), expected);
    });
    EXPECT_EQ(reads, 2U);
  }
}

TEST(ArrayAnalysisTest, EscapedOrUnknownGlobalAliasesInvalidateEveryReader) {
  for (const std::string_view operation : {
           "export func escape(): int[] { return shared; }",
           "export func alter(value: int): void { shared[0] = value; }",
           "export func replace(values: int[]): void { shared = values; }",
           "external func host(values: int[]): void; export func escape(): void { host(shared); }",
           "export func escape(): dynamic { return shared as dynamic; }",
           "class Box { values: int[]; } export func escape(): Box { return Box(values: shared); }",
           R"(export func capture(value: int): int {
  const f = () => { shared[0] = value; }; f(); return shared[0];
})",
           "export func fill(value: int): void { shared.fill(value); }",
       }) {
    SCOPED_TRACE(operation);
    const auto prepared = ir::test::Prepare(
        "let shared = [1]; let alias = shared; export func sum(): int { return alias[0]; } " +
        std::string(operation));
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto& program = prepared.program;
    const auto facts = AnalyzeArrayAccess(program, ArrayAnalysisMode::FixedStorage);
    const auto reads = VisitArrayReads(program, facts, [](const auto& result, ir::RegisterId reg) {
      EXPECT_EQ(result.element_bits.at(reg), std::numeric_limits<std::uint64_t>::max());
    });
    EXPECT_GT(reads, 0U);
  }
}

TEST(ArrayAnalysisTest, PropagatesCopiedElementBitsThroughCyclicArrayDependencies) {
  const auto prepared = ir::test::Prepare(R"(
export func sum(): int {
  const first = [1, 2]; const second = [0, 0]; const third = [0, 0];
  for (let index = 0; index < 2; index++) {
    second[index] = first[index]; third[index] = second[index] & 255;
    first[0] = third[1] | 4;
  }
  return first[0] + second[0] + third[0];
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  const auto facts = AnalyzeArrayAccess(program, ArrayAnalysisMode::FixedStorage);
  const auto reads = VisitArrayReads(program, facts, [](const auto& result, ir::RegisterId reg) {
    EXPECT_EQ(result.element_bits.at(reg), 7U);
  });
  EXPECT_GT(reads, 0U);
}

TEST(ArrayAnalysisTest, UnknownGlobalWritesPropagateThroughArrayCopies) {
  const auto prepared = ir::test::Prepare(R"(
let input = [1]; let copy = [0]; let final = [0];
export func update(value: int): void { input[0] = value; }
export func sum(): int {
  copy[0] = input[0]; final[0] = copy[0]; return final[0];
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  const auto facts = AnalyzeArrayAccess(program, ArrayAnalysisMode::FixedStorage);
  const auto reads = VisitArrayReads(program, facts, [](const auto& result, ir::RegisterId reg) {
    EXPECT_EQ(result.element_bits.at(reg), std::numeric_limits<std::uint64_t>::max());
  });
  EXPECT_GT(reads, 0U);
}

TEST(ArrayStorageAnalysisTest, KeepsFreshSnapshotsAndSwappedScratchBuffersFixedUnderElementWrites) {
  const auto prepared = ir::test::Prepare(R"(
export func sum(choose: bool): int {
  const source = [3, 2, 1];
  let first = source.slice(); let second = [0, 0, 0];
  if (choose) { const old = first; first = second; second = old; }
  for (let index = 0; index < 3; index++) { second[index] = first[index]; }
  return second[0] + source[1];
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto& program = prepared.program;
  const auto facts = AnalyzeArrayAccess(program, ArrayAnalysisMode::FixedStorage);
  const auto reads = VisitArrayReads(program, facts, [](const auto& result, ir::RegisterId reg) {
    EXPECT_EQ(result.fixed_storage[reg], 1);
  });
  EXPECT_EQ(reads, 3U);
}

TEST(ArrayStorageAnalysisTest,
     EscapesIncludingErasedAliasesAndStructuralChangesInvalidateTheGroup) {
  for (const std::string_view operation : {
           "values.push(2);",
           "values.reserve(100);",
           "values.clear();",
           "publish(values);",
           "const erased: dynamic = values; publishDynamic(erased);",
           "const capture = () => values; const alias = capture(); alias.push(2);",
           "shared = values;",
           "holder.values = values;",
           "let alias = values; if (choose) { alias = []; } publish(alias);",
           R"(let alias: int[]? = values; if (choose) { alias = null; }
              if (alias != null) { return alias[0]; })",
       }) {
    SCOPED_TRACE(operation);
    const auto prepared = ir::test::Prepare(
        "external func publish(values: int[]): void; external func publishDynamic(value: dynamic): "
        "void; "
        "class Holder { values: int[]; } let shared: int[] = []; let holder = Holder(values: []); "
        "export func sum(choose: bool): int { const values = [1]; " +
        std::string(operation) + " return values[0]; }");
    ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
    const auto& program = prepared.program;
    const auto facts = AnalyzeArrayAccess(program, ArrayAnalysisMode::FixedStorage);
    const auto reads = VisitArrayReads(program, facts, [](const auto& result, ir::RegisterId reg) {
      EXPECT_EQ(result.fixed_storage[reg], 0);
    });
    EXPECT_GT(reads, 0U);
  }
}

}  // namespace
}  // namespace vela::compiler::native
