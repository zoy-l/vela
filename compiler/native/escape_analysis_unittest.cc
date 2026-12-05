#include "compiler/native/escape_analysis.h"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "base/opcode.h"
#include "compiler/aot/native_compiler.h"
#include "compiler/frontend/diagnostic.h"
#include "compiler/ir/ir.h"
#include "compiler/native/borrow_analysis.h"
#include "compiler/native/field_access.h"
#include "compiler/native/native_roots.h"
#include "compiler/test_support/preparation_test_support.h"

namespace vela::compiler::native {
namespace {

using ir::test::Prepare;

std::size_t FunctionIndex(const ir::Program& program, std::string_view name) {
  const auto found = std::ranges::find(program.functions, name, &ir::Function::name);
  return static_cast<std::size_t>(found - program.functions.begin());
}

std::expected<EscapePlan, std::string> Analyze(std::string_view source) {
  const auto program = Prepare(source);
  if (!program.Succeeded()) {
    return std::unexpected(frontend::DiagnosticsText(program.diagnostics));
  }
  auto plan = PlanEscapes(program.program, FunctionIndex(program.program, "sum"),
                          FindFieldTargets(program.program));
  // 测试辅助结果离开局部 Program，显式转移为拥有函数的计划。
  static_cast<void>(plan.function.Rewrite());
  return plan;
}

TEST(EscapeAnalysisTest, EliminatesLocalAliasesAndMergedFieldStates) {
  const auto program = Prepare(R"(
class Point { x: int; y: int; }
export func sum(x: int, choose: bool): int {
  const point = Point(x: x, y: 2);
  const alias = point;
  if (choose) { alias.x = 40; } else { point.x = 10; }
  for (let index = 0; index < 3; index++) { point.y += index; }
  return alias.x + point.y;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto plan = PlanEscapes(program.program, FunctionIndex(program.program, "sum"),
                                FindFieldTargets(program.program));
  ASSERT_EQ(plan.allocations.size(), 1U);
  EXPECT_TRUE(plan.allocations.front().can_scalar_replace);
  for (const auto& instruction : plan.function.get().instructions) {
    EXPECT_NE(instruction.opcode, Opcode::NewInstance);
    EXPECT_NE(instruction.opcode, Opcode::GetField);
    EXPECT_NE(instruction.opcode, Opcode::SetField);
  }
  const auto compiled = aot::Compile(program.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_object"), std::string_view::npos);
  EXPECT_EQ(compiled->function_metrics.front().eliminated_allocations, 1U);
}

TEST(EscapeAnalysisTest, ScalarTextLengthsThroughEliminatedFieldsDoNotAllocateStrings) {
  const auto program = Prepare(R"(
class Box { text: string; }
export func sum(value: int): int {
  const box = Box(text: value.toString());
  return box.text.length;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto compiled = aot::Compile(program.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_scalar_to_string"), std::string_view::npos);
  EXPECT_NE(compiled->llvm_ir.find("@vela_native_v1_integer_text_length"), std::string_view::npos);
  EXPECT_EQ(compiled->function_metrics.front().shadow_slots, 0U);
}

TEST(EscapeAnalysisTest, RepeatedAllocationDoesNotConflateLiveIterationInstances) {
  const auto plan = Analyze(R"(
class Point { x: int; }
export func sum(count: int): int {
  let previous = Point(x: 1);
  let result = 0;
  for (let index = 0; index < count; index++) {
    const current = Point(x: index);
    result += previous.x;
    previous = current;
  }
  return result + previous.x;
}
)");
  ASSERT_TRUE(plan) << plan.error();
  ASSERT_EQ(plan->allocations.size(), 2U);
  EXPECT_FALSE(plan->allocations.back().can_scalar_replace);
}

TEST(EscapeAnalysisTest, NonOverlappingLoopInstancesCanUseTheSameFieldSlots) {
  const auto plan = Analyze(R"(
class Point { x: int; }
export func sum(count: int): int {
  let result = 0;
  for (let index = 0; index < count; index++) {
    const point = Point(x: index);
    result += point.x;
  }
  return result;
}
)");
  ASSERT_TRUE(plan) << plan.error();
  ASSERT_EQ(plan->allocations.size(), 1U);
  EXPECT_TRUE(plan->allocations.front().can_scalar_replace);
}

TEST(EscapeAnalysisTest, SeparatelyDefinedRegisterValuesDoNotKeepAnOldAlias) {
  const auto plan = Analyze(R"(
class Point { x: int; }
export func sum(): int {
  let point = Point(x: 20);
  const first = point.x;
  point = Point(x: 22);
  return first + point.x;
}
)");
  ASSERT_TRUE(plan) << plan.error();
  ASSERT_EQ(plan->allocations.size(), 2U);
  for (const auto& allocation : plan->allocations) {
    EXPECT_TRUE(allocation.can_scalar_replace);
  }
}

TEST(EscapeAnalysisTest, ReferenceFieldsBecomePreciseRootsAcrossUnrelatedCalls) {
  const auto program = Prepare(R"(
external func collect(): void;
class Box { text: string; }
export func size(text: string): int {
  const box = Box(text: text + 'suffix');
  collect();
  return box.text.length;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto plan = PlanEscapes(program.program, FunctionIndex(program.program, "size"),
                                FindFieldTargets(program.program));
  ASSERT_EQ(plan.allocations.size(), 1U);
  const auto& allocation = plan.allocations.front();
  ASSERT_TRUE(allocation.can_scalar_replace);
  const auto roots = PlanNativeRoots(plan.function.get(), program.program.functions,
                                     program.program.native_mode, NativeDebugging::Safepoints);
  ASSERT_EQ(allocation.fields.size(), 1U);
  const auto& instructions = plan.function.get().instructions;
  const auto text = std::ranges::find(instructions, Opcode::StringConcat, &ir::Instruction::opcode);
  ASSERT_NE(text, instructions.end());
  const auto field = text->dst;
  EXPECT_TRUE(roots.slots.contains(field));
  bool rooted = false;
  for (std::size_t index = 0; index < instructions.size(); ++index) {
    if (instructions.at(index).opcode == Opcode::Call) {
      rooted = std::ranges::find(roots.stores.at(index), field) != roots.stores.at(index).end();
    }
  }
  EXPECT_TRUE(rooted);
}

TEST(EscapeAnalysisTest, KeepsHeapObjectsAtUnprovenConstructionAndPublicationBoundaries) {
  const auto program = Prepare(R"(
class Point { x: int; }
class Custom { x: int; constructor(value: int) { this.x = value; } }
export func create(): Point { return Point(x: 42); }
export func read(): int { return Custom(value: 42).x; }
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto fields = FindFieldTargets(program.program);
  const auto published =
      PlanEscapes(program.program, FunctionIndex(program.program, "create"), fields);
  const auto constructed =
      PlanEscapes(program.program, FunctionIndex(program.program, "read"), fields);
  ASSERT_EQ(published.allocations.size(), 1U);
  ASSERT_EQ(constructed.allocations.size(), 1U);
  EXPECT_TRUE(published.allocations.front().can_scalar_replace);
  EXPECT_TRUE(published.allocations.front().materialized);
  EXPECT_FALSE(constructed.allocations.front().can_scalar_replace);
}

TEST(EscapeAnalysisTest, PreservesIdentityWithoutAllocatingEqualFieldValues) {
  const auto program = Prepare(R"(
class Point { x: int; }
export func same(): bool {
  const first = Point(x: 42);
  const second = Point(x: 42);
  const alias = first;
  return first == alias && first != second;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto compiled = aot::Compile(program.program, {.exports = {"same"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  EXPECT_EQ(compiled->function_metrics.front().eliminated_allocations, 2U);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_object"), std::string_view::npos);
}

TEST(EscapeAnalysisTest, SinksPublicationAndReconcilesHeapAndVirtualBranches) {
  const auto program = Prepare(R"(
class Point { x: int; }
external func publish(point: Point): void;
export func read(publishNow: bool): int {
  const point = Point(x: 42);
  const alias = point;
  if (publishNow) { publish(alias); }
  return point.x;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto plan = PlanEscapes(program.program, FunctionIndex(program.program, "read"),
                                FindFieldTargets(program.program));
  ASSERT_EQ(plan.allocations.size(), 1U);
  EXPECT_TRUE(plan.allocations.front().materialized);
  const auto compiled = aot::Compile(program.program, {.exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  for (const auto& metrics : compiled->function_metrics) {
    EXPECT_EQ(metrics.retained_allocations, 0U);
  }
}

TEST(EscapeAnalysisTest, PlansOneObjectPerNodeForSharedCyclicGraphs) {
  const auto program = Prepare(R"(
export class Link { value: int; next: Link?; other: Link?; }
export func create(): Link {
  const first = Link(value: 20, next: null, other: null);
  const second = Link(value: 22, next: first, other: first);
  first.next = second;
  first.other = second;
  return first;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto plan = PlanEscapes(program.program, FunctionIndex(program.program, "create"),
                                FindFieldTargets(program.program));
  ASSERT_EQ(plan.allocations.size(), 2U);
  for (const auto& allocation : plan.allocations) {
    EXPECT_TRUE(allocation.can_scalar_replace);
    EXPECT_TRUE(allocation.materialized);
  }
  const auto compiled = aot::Compile(program.program, {.exports = {"create"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
}

TEST(EscapeAnalysisTest, FoldsNominalTestsAndProvenCastsWithoutLosingAliases) {
  const auto program = Prepare(R"(
interface Sized { size(): int; }
class Box implements Sized { value: int; size(): int { return this.value; } }
class Other { value: int; }
export func read(): int {
  const box = Box(value: 42);
  const erased: dynamic = box;
  const alias = erased as Box;
  return erased is Box && erased is Sized && !(erased is Other) ? alias.value : 0;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto compiled = aot::Compile(program.program, {.exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_object"), std::string_view::npos);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v1_type_test"), std::string_view::npos);
}

TEST(EscapeAnalysisTest, ValidationConfigurationCompilesTheSameSourceWithHeapStorage) {
  const auto program = Prepare(R"(
class Point { x: int; }
export func read(): int { return Point(x: 42).x; }
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto compiled = aot::Compile(
      program.program,
      {.exports = {"read"}, .preserve_ir = true, .escape = EscapeOptimization::Disabled});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  EXPECT_NE(compiled->llvm_ir.find("@vela_native_v10_new_object"), std::string_view::npos);
  EXPECT_EQ(compiled->function_metrics.front().eliminated_allocations, 0U);
  EXPECT_EQ(compiled->function_metrics.front().retained_allocations, 1U);
}

TEST(EscapeAnalysisTest, PrivateBorrowEntriesPreserveWritesWithoutHeapAllocation) {
  const auto program = Prepare(R"(
class Box { value: int; text: string; }
func update(box: Box, value: int): int {
  const alias = box;
  alias.value += value;
  return box.value;
}
export func read(): int {
  const box = Box(value: 20, text: 'root');
  update(box, 22);
  return box.value;
}
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto borrows = PlanBorrows(program.program);
  ASSERT_TRUE(borrows.at(FunctionIndex(program.program, "update")));
  const auto compiled = aot::Compile(program.program, {.exports = {"read"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  const auto& metrics = compiled->function_metrics.at(FunctionIndex(compiled->program, "read"));
  EXPECT_EQ(metrics.stack_records, 1U);
  EXPECT_EQ(metrics.eliminated_allocations, 1U);
  const auto& borrowed = compiled->function_metrics.at(FunctionIndex(compiled->program, "update"));
  EXPECT_GT(borrowed.borrowed_frame_bytes, 0U);
  EXPECT_EQ(borrowed.borrowed_shadow_slots, 1U);
  const auto scalar = aot::Compile(
      program.program, {.exports = {"read"}, .escape = EscapeOptimization::ScalarReplacement});
  ASSERT_TRUE(scalar) << scalar.error().front().message;
  const auto& scalar_metrics = scalar->function_metrics.at(FunctionIndex(scalar->program, "read"));
  EXPECT_EQ(scalar_metrics.stack_records, 0U);
  EXPECT_EQ(scalar_metrics.sunk_allocations, 1U);
}

TEST(EscapeAnalysisTest, BorrowProofRejectsIdentityPublicationCaptureAndAsync) {
  const auto program = Prepare(R"(
class Box { value: int; next: Box?; static saved: Box? = null; }
external func host(box: Box): void;
func save(box: Box): void { Box.saved = box; }
func self(box: Box): void { box.next = box; }
func forward(box: Box): void { host(box); }
func capture(box: Box): () => int { return (): int => box.value; }
async func suspend(box: Box): Future<int> { await sleep(1); return box.value; }
)");
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto borrows = PlanBorrows(program.program);
  for (const auto* const name : {"save", "self", "forward", "capture", "suspend"}) {
    EXPECT_FALSE(borrows.at(FunctionIndex(program.program, name))) << name;
  }
}

TEST(EscapeAnalysisTest, PrivateClosureEnvironmentsUseTheirCapturedFieldLocations) {
  const auto prepared = Prepare(R"(
export func sum(values: int[], target: int): int {
  const total = values.reduce((current, value) => current + value, 0);
  return total + (values.some(value => value == target) ? 1 : 0);
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto compiled = aot::Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
  const auto& program = compiled->program;
  const auto& metrics = compiled->function_metrics[FunctionIndex(program, "sum")];
  EXPECT_EQ(metrics.eliminated_allocations, 3U);
  EXPECT_EQ(metrics.stack_records, 2U);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_callable"), std::string::npos);
}

TEST(EscapeAnalysisTest, BorrowedCallbacksAcceptManagedFunctionArgumentsWithoutMaterializing) {
  const auto prepared = Prepare(R"(
export func sum(readers: (() => int)[]): int {
  return readers.map(reader => reader()).reduce((total, value) => total + value, 0);
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto compiled = aot::Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
  const auto& metrics = compiled->function_metrics[FunctionIndex(compiled->program, "sum")];
  EXPECT_EQ(metrics.eliminated_allocations, 2U);
  EXPECT_EQ(metrics.stack_records, 2U);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_callable"), std::string::npos);
}

TEST(EscapeAnalysisTest, BorrowedReferenceArgumentsMaterializeVirtualAliasesBeforeTheCall) {
  const auto prepared = Prepare(R"(
export class Box { value: int; }
func add(box: Box, other: Box): int { return box.value + other.value; }
export func externalArgument(other: Box): int {
  const box = Box(value: 20);
  return add(box, other);
}
export func aliasArgument(): int {
  const box = Box(value: 21);
  return add(box, box);
}
export func privateArgument(): int {
  return add(Box(value: 20), Box(value: 22));
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto compiled = aot::Compile(
      prepared.program,
      {.exports = {"externalArgument", "aliasArgument", "privateArgument"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
  const auto& program = compiled->program;
  const auto& metrics = compiled->function_metrics;
  EXPECT_EQ(metrics[FunctionIndex(program, "externalArgument")].stack_records, 1U);
  EXPECT_EQ(metrics[FunctionIndex(program, "aliasArgument")].stack_records, 0U);
  EXPECT_EQ(metrics[FunctionIndex(program, "privateArgument")].stack_records, 0U);
}

TEST(EscapeAnalysisTest, PublishedClosuresMaterializeTheirEnvironmentAndProgramOwnership) {
  const auto prepared = Prepare(R"(
export func create(initial: int): (int) => int {
  return value => initial + value;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto compiled =
      aot::Compile(prepared.program, {.exports = {"create"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
  EXPECT_NE(compiled->llvm_ir.find("@vela_native_v10_new_callable"), std::string::npos);
  const auto& metrics = compiled->function_metrics[FunctionIndex(compiled->program, "create")];
  EXPECT_EQ(metrics.eliminated_allocations, 0U);
}

TEST(EscapeAnalysisTest, PrivateMutableCapturesBorrowTheirPayloadLocations) {
  const auto prepared = Prepare(R"(
export func sum(values: int[]): int {
  let total = 0;
  values.forEach(value => { total += value; });
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto compiled = aot::Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
  const auto& metrics = compiled->function_metrics[FunctionIndex(compiled->program, "sum")];
  EXPECT_EQ(metrics.eliminated_allocations, 2U);
  EXPECT_EQ(metrics.stack_records, 1U);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_object"), std::string::npos);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_callable"), std::string::npos);
}

TEST(EscapeAnalysisTest, OverBudgetRecordsSelectHeapCallsBeforeBodyEmission) {
  std::string source = "class Wide { ";
  constexpr std::size_t kFields = 300;
  for (std::size_t field = 0; field < kFields; ++field) {
    source += "value" + std::to_string(field) + ": int; ";
  }
  source +=
      "} func read(box: Wide): int { return box.value0; } "
      "export func run(): int { const box = Wide(";
  for (std::size_t field = 0; field < kFields; ++field) {
    source += (field == 0 ? "" : ", ") + std::string("value") + std::to_string(field) + ": 0";
  }
  source += "); return read(box); }";
  const auto program = Prepare(source);
  ASSERT_TRUE(program.Succeeded()) << program.diagnostics.front().message;
  const auto compiled = aot::Compile(program.program, {.exports = {"run"}});
  ASSERT_TRUE(compiled) << compiled.error().front().message;
  const auto& metrics = compiled->function_metrics.at(FunctionIndex(compiled->program, "run"));
  EXPECT_EQ(metrics.stack_records, 0U);
  EXPECT_EQ(metrics.sunk_allocations, 1U);
}

TEST(EscapeAnalysisTest, SynchronousUpdatesBorrowPrivateClosuresAndMutableCaptures) {
  const auto prepared = Prepare(R"(
export func sum(value: int): int {
  let total = 0;
  Reactive.update(() => { total += value; });
  return total;
}
)");
  ASSERT_TRUE(prepared.Succeeded()) << frontend::DiagnosticsText(prepared.diagnostics);
  const auto compiled = aot::Compile(prepared.program, {.exports = {"sum"}, .preserve_ir = true});
  ASSERT_TRUE(compiled) << frontend::DiagnosticsText(compiled.error());
  const auto& metrics = compiled->function_metrics[FunctionIndex(compiled->program, "sum")];
  EXPECT_GE(metrics.eliminated_allocations, 2U);
  EXPECT_EQ(metrics.stack_records, 1U);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_object"), std::string::npos);
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v10_new_callable"), std::string::npos);
#ifdef NDEBUG
  // Release 运行时资源允许 helper 内联，Debug 资源保留 optnone 属性。
  EXPECT_EQ(compiled->llvm_ir.find("@vela_native_v1_update_borrowed"), std::string::npos);
#endif
}

}  // namespace
}  // namespace vela::compiler::native
