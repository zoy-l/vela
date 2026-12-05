#include <array>
#include <string_view>

#include "base/execution_status.h"
#include "gtest/gtest.h"

#include "compiler/frontend/modules/source_loader.h"
#include "compiler/test_support/execution_expectations.h"
#include "compiler/test_support/program_test_support.h"
#include "runtime/heap/heap.h"
#include "runtime/isolate/isolate.h"

namespace vela::compiler {
namespace {

TEST(GlobalTest, ImportsShareMutableStateAndConstantsKeepStrictTypes) {
  const auto sources = std::to_array<frontend::SourceInput>({
      {
          .path = "main.vela",
          .text = R"(
import "state.vela" as state;
import "reader.vela" as reader;
func main(): int {
  state.current = state.current + 1;
  return reader.read() + state.step;
}
)",
      },
      {
          .path = "state.vela",
          .text = R"(
export let current: int = 40;
export const step = 1;
)",
      },
      {
          .path = "reader.vela",
          .text = R"(
import "state.vela";
export func read(): int { return current; }
)",
      },
  });
  runtime::Isolate isolate(1);
  const auto compiled = test::CompileCleanModules(sources, "main.vela", isolate);
  ASSERT_TRUE(compiled) << compiled.error();
  const auto result = test::ExecuteInteger(**compiled);
  ASSERT_TRUE(result) << result.error();
  EXPECT_EQ(*result, 42);
}

TEST(GlobalTest, ModuleReactiveBindingsShareLazyStateAndDependenciesAcrossImports) {
  const auto sources = std::to_array<frontend::SourceInput>({
      {
          .path = "main.vela",
          .text = R"(
import 'state.vela' as state;
import 'reader.vela' as reader;
computed result = reader.result;
func main(): int {
  if (state.initializations() != 0 || reader.evaluationCount() != 0) { return -1; }
  if (result != 40 || reader.result != 40 || reader.evaluationCount() != 1) { return -2; }
  try { state.current = 40; return -3; }
  catch (error: Error) {
    if (error.code != 'ReactiveWriteOutsideUpdate') { return -4; }
  }
  Reactive.update(() => { state.current++; state.current += 1; });
  if (reader.evaluationCount() != 1 || result != 42 || reader.evaluationCount() != 2 ||
      state.initializations() != 1) { return -5; }
  return result;
}
)",
      },
      {
          .path = "state.vela",
          .text = R"(
let reads = 0;
export signal current: int = seed();
func seed(): int { reads++; return 39; }
export func initializations(): int { return reads; }
)",
      },
      {
          .path = "reader.vela",
          .text = R"(
import 'state.vela';
let evaluations = 0;
export computed result: int { evaluations++; return current + 1; }
export func evaluationCount(): int { return evaluations; }
)",
      },
  });
  runtime::Isolate isolate(1);
  const auto compiled = test::CompileCleanModules(sources, "main.vela", isolate);
  ASSERT_TRUE(compiled) << compiled.error();
  test::ExpectAnswer(**compiled);
}

TEST(GlobalTest, ModuleSignalStructWritesUseTheReactiveRootAndInferLists) {
  test::ExpectRunAnswer(R"(
struct Point {
  x: int;
  advance(): void { this.x++; }
}
signal position = Point(x: 39);
signal values = [1];
func main(): int {
  computed total: int = position.x + values.length;
  if (total != 40) { return -1; }
  try { position.advance(); return -2; }
  catch (error: Error) {
    if (error.code != 'ReactiveWriteOutsideUpdate') { return -3; }
  }
  Reactive.update(() => { position.advance(); values.push(1); });
  return total;
}
)");
}

TEST(GlobalTest, GlobalClosuresAndTheirCellsStayRootedAcrossExecutionsAndCollection) {
  runtime::Isolate isolate(1);
  const auto compiled = test::CompileSource(R"(
const counter = makeCounter();
func makeCounter(): () => int {
  let value: int = 40;
  return (): int => { value = value + 1; return value; };
}
func main(): int { return counter(); }
)",
                                            isolate);
  ASSERT_TRUE(compiled.Succeeded());
  const auto results = test::ExecuteRepeated(*compiled.instance);
  ASSERT_TRUE(results) << results.error();
  EXPECT_EQ(results->front(), 41);
  EXPECT_EQ(results->back(), 42);
}

TEST(GlobalTest, ExplicitTypesPermitForwardReferencesAndReportInitializationCycles) {
  runtime::Isolate isolate;
  const auto entry = test::CompileCleanSource(R"(
const first: int = second;
const second: int = first;
func main(): int { return first; }
)",
                                              isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  EXPECT_EQ(result.status, ExecutionStatus::CyclicInitialization);
}

TEST(GlobalTest, ModuleComputedReportsReactiveCyclesAfterLazyInitialization) {
  runtime::Isolate isolate;
  const auto entry = test::CompileCleanSource(R"(
computed first: int = second;
computed second: int = first;
func main(): int { return first; }
)",
                                              isolate);
  ASSERT_TRUE(entry) << entry.error();
  const auto result = test::Execute(**entry);
  EXPECT_EQ(result.status, ExecutionStatus::ReactiveCycle);
}

TEST(GlobalTest, InferredInitializersFollowDependenciesAndLocalsShadowGlobals) {
  runtime::Isolate isolate;
  test::ExpectRunAnswer(R"(
const first = second + 1;
const second = 40;
func add(first: int): int { return first + 1; }
func main(): int { return add(first); }
)",
                        isolate);
}

TEST(GlobalTest, FailedInitializationRetriesAndReadyReadsObserveLaterWrites) {
  runtime::Isolate isolate(1);
  test::ExpectRunAnswer(R"(
let attempts = 0;
let value = initialize();
func initialize(): int {
  attempts += 1;
  if (attempts == 1) { throw Error(message: 'retry'); }
  return 40;
}
func update(): void { value += 1; }
func main(): int {
  let caught = 0;
  try { if (value != 40) { return -1; } }
  catch (error: Error) { caught += 1; }
  if (value != 40) { return -2; }
  for (let index = 0; index < 2; index++) { update(); }
  return attempts == 2 && caught == 1 ? value : -3;
}
)",
                        isolate);
}

class GlobalErrorTest : public testing::TestWithParam<std::string_view> {};

TEST_P(GlobalErrorTest, RejectsInvalidBindingsAndInitializerContexts) {
  test::ExpectRejectedSource(GetParam());
}

INSTANTIATE_TEST_SUITE_P(
    StrictGlobals,
    GlobalErrorTest,
    testing::Values("const value = 1; func main(): void { value = 2; }",
                    "computed value = 1; func main(): void { value = 2; }",
                    "const value: double = 1; func main(): void {}",
                    "const first = second; const second = first; func main(): void {}",
                    "computed first = second; computed second = first; func main(): void {}",
                    "const operation: (int) => int = (x: int): int => later; const later = x;",
                    "func main(): void {} const value = main();",
                    "const f = (x: int): int => x; func main(): int { return f(x: 1); }",
                    "const value = 1; class value {}"));

}  // namespace
}  // namespace vela::compiler
